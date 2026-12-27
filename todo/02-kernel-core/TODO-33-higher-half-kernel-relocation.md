---
schema_version: 1
id: higher-half-kernel-relocation
domain: 02-kernel-core
status: draft
title: "TODO-33 -- Higher-Half Kernel Relocation"
---

# TODO-33 -- Higher-Half Kernel Relocation

> **Validated:** 2026-07-15 | validate-todo-file clean (structure / IO table / XREF / test wiring)

> **Gap-audited:** 2026-07-15 | gap-audit + codex-gap-audit; 9 findings filed (6 Codex verified at file:line, 1 rejected as already-owned, 2 parity/edge)

> **Goal:** Move the kernel image out of low memory into the upper canonical half of the 64-bit virtual address space (the Windows/Linux model), and give user space the entire private lower half via per-process page tables. This permanently eliminates the kernel-BSS-vs-`USER_BASE` collision class, retires the hardcoded `0x800000` user ceiling, and is the foundation that unblocks KASLR, a clean SMEP/SMAP split, and KPTI.

> [!IMPORTANT]
> **Current state (2026-12-09):** §3 shipped: the kernel links at `MM_KERNEL_VIRT_BASE` plus its load address, loads at `0x2000000` and runs high from `kernel_main`; the user ceiling at `0x800000` is §7's. The history below predates it. Before §3 the kernel linked and loaded **low** -- `readelf -l build/kernel.exe` shows the first `LOAD` at virtual `0x100000` (1 MiB), and the image grows upward. User-mode ELF is **pinned at `0x800000`** (8 MiB) by `include/kernel/mm/user_range.h` (single source of truth; included by `vmm.c`, `pmm.c`, `task.c`), with a guard page at `0x900000` and a manual `user/user.ld` mirror. Because kernel and user share one low layout, kernel static growth (`.bss`) presses up against `0x800000`; `scripts/build.sh` has a hard guard (`✗ BSS COLLISION` when BSS end >= `USER_BASE`). **HISTORICAL as of 2026-07-17 -- the ceiling is no longer reached.** It WAS: on 2026-07-15 the kernel `.bss` ended at `0x7fee58` and `__kernel_end` page-aligned to `0x7ff000`, the LAST page before `USER_BASE` -- zero pages of headroom. §10 then moved the large static pools to frame-backed storage and the BSS end fell to **`0x6c2000`, ~1272 KiB of headroom**. The layout below is still accurate and §3 still owns the permanent fix; only the zero-headroom emergency is over. Measured during TODO-22 s22: adding ~600 bytes of `.text` pushed `.rodata`/`.data`/`.bss` each up one page (they are page-aligned and chain), landing `__kernel_end` exactly on `0x800000` and tripping the guard; that section only shipped by consolidating redundant tests to claw back 609 bytes of `.text`. The next section that adds code WILL fail the guard. This is no longer a medium-term cleanup -- it blocks kernel growth now. **CONFIRMED 2026-07-15: the prediction landed.** TODO-22 §23 (live-environment adoption, ~4 KiB of new `.text` in `env.c`) tripped the guard on its first build -- BSS end exactly `0x800000` -- and is now deferred `[/]` on this TODO; a clean HEAD build immediately before it passed, so the section's own code was the entire delta. §23 is the first section this TODO has actually stalled, and every kernel section behind it is in the same position: this TODO is now the critical path for the kernel queue, not a parallel track. Per-process page tables already exist (`01-boot-platform/TODO-10 §8`: each task has its own PML4, CR3 switches on context switch), but the kernel itself is still mapped low and shared into every address space, so per-process isolation does not relieve the low-memory contention. SMEP/SMAP are blocked because the boot PML4 carries the User bit on all kernel 2 MiB pages.

> [!WARNING]
> **Foundational -- riskiest paging change in the system.** It touches the linker, the early bring-up path (site pinned by §1; there is no `entry.asm` today), boot page-table construction, descriptor tables, the bootloader handoff ABI, the PMM's physical bounds, and the per-process memory model. §1 MUST pass `codex-design-review` before §2 starts. Sequence the sections strictly; each must be independently bootable on KVM/TCG before the next begins, or it is not done.

> [!IMPORTANT]
> **Runner autonomy + bare-metal sign-off policy (applies to EVERY section below).** The overnight runner DOES implement this TODO autonomously. For each section: implement it, then **verify on QEMU KVM + TCG** (`scripts/test-smoke.sh` boots to `C:\>` + the relevant unit tests pass). That KVM/TCG-green result IS the runner's "Verified" -- mark the section `[x]` with the Verified (KVM/TCG) + Quality-reviewed stamps and advance. **Bare-metal verification is a DEFERRED human sign-off, NOT an implementation prerequisite.** Wherever a section's Test checkpoint says "bare metal", that is the deferred sign-off: file it as a one-line item in [`overnight-todo.md`](../../overnight-todo.md) under "Waiting on a human answer" (e.g. "TODO-33 §3 higher-half bring-up: bare-metal SB-chain + early-paging sign-off") and continue -- do not block, defer, or stop the section on the absence of bare metal. **Risk accepted by the operator (2026-06-21):** a real-hardware-only paging bug may pass KVM/TCG and ship as green until the deferred bare-metal pass; the per-section sign-off items are the backstop. If a section cannot reach KVM/TCG-green (not merely bare-metal-unverified), THAT is a real blocker -- defer it `[/]` + Deferred + XREF as usual.

## Inputs

- [`include/kernel/mm/user_range.h`](../../include/kernel/mm/user_range.h) -- the `0x800000`/`0x900000` constants this TODO retires (§7)
- [`user/user.ld`](../../user/user.ld) -- user ELF base, manually mirrored from `user_range.h`
- [`scripts/build.sh`](../../scripts/build.sh) -- BSS-collision guard (`USER_BASE` check) + EIF base
- [`scripts/build-eif.py`](../../scripts/build-eif.py) -- `USER_ELF_BASE = 0x800000`
- [`src/boot/uefi/bootx64.c`](../../src/boot/uefi/bootx64.c) -- bootloader: loads kernel ELF, sets up identity map, hands off `boot_info`
- [`include/kernel/boot_info.h`](../../include/kernel/boot_info.h) -- handoff ABI (pointers translated across the high-half switch; `BOOT_INFO_VERSION`)
- [`src/boot/linker.ld`](../../src/boot/linker.ld) -- the kernel linker script (`ENTRY(kernel_main)`); §3 linked it at `MM_KERNEL_IMAGE_BASE` with its LMA at `MM_KERNEL_PHYS_BASE`
- **There is no `entry.asm`** -- the kernel has no assembly entry stub. `bootx64.c` resolves `kernel_main` from the ELF symbol table (`load_kernel()`, `:8520`) and `jump_to_kernel()` (`:10658`) calls it directly as a C function already in Long Mode; the kernel then reads its PML4 back from CR3 (`vmm.c:116`). The bootloader owns the only early page-table build (4 GiB identity map), so §1 must pin WHERE the high-half switch runs before §3 can name a file.
- -> XREF: `01-boot-platform/TODO-10-bare-metal-hardening.md §8` -- per-process page tables (the base §6 builds on; STRUCTURAL dependency)
- -> XREF: `01-boot-platform/TODO-01-boot-protocol-abi-handoff.md §8` -- boot protocol schema changelog (records the high-half handoff ABI change)

## Outcome

- Kernel text/data/bss live in the upper canonical half (Windows-style `0xFFFF800000000000` region / Linux-style `0xffffffff80000000`), mapped shared into every process.
- User space owns the entire private lower half; the `0x800000` ceiling, the `user_range.h` constants, the `0x900000` guard, and the `scripts/build.sh` BSS-collision guard are retired.
- A direct/physical map lets the kernel reach physical memory at a fixed high offset (HHDM-style) without identity-mapping low memory.
- KASLR, SMEP/SMAP, KPTI, and PCID are unblocked; this TODO is their prerequisite. The LIVE owner is `02-kernel-core/TODO-10-kernel-security-hardening` (§2 SMEP/SMAP, §4-§6 KPTI, §7 PCID, §14 KASLR -- all `[/]` + Deferred-stamped on this TODO); `03-memory-concurrency/TODO-02` marks its own copies superseded.

## Implementation Order

| ⭐  | Order | Deliverable                                                                                                        | Depends On          | Status |
| --- | :---: | ------------------------------------------------------------------------------------------------------------------ | ------------------- | :----: |
| 🔥  |  10   | Tactical BSS headroom: large static pools -> dynamic                                                               | --                  |  [x]   |
| 🔥  |  11   | Unpark the ceiling-stalled kernel queue (status sweep)                                                             | §10                 |  [ ]   |
| 🔥  |  12   | Second tactical BSS pass: reclaim a large static again                                                             | --                  |  [x]   |
| 🔥  |  13   | Third tactical reclamation pass: buy a page of headroom                                                            | --                  |  [x]   |
| 🔥  |  14   | Fourth tactical reclamation pass: reclaim test-only statics                                                        | --                  |  [x]   |
| 🔥  |  15   | Fifth tactical reclamation pass: convert the `pipes` pool                                                          | --                  |  [x]   |
| 🔥  |  16   | Test-side residue of the fourth pass: scratch fixtures                                                             | §14                 |  [x]   |
| 🔥  |  17   | Sixth tactical pass: the shared test boot_info off .bss                                                            | --                  |  [x]   |
| 🔥  |  18   | Seventh tactical pass: the test suite table off the image                                                          | --                  |  [x]   |
| 💎  |   1   | Memory-map design + canonical layout decision                                                                      | --                  |  [x]   |
| 💎  |   2   | Direct map construction (install HHDM; kernel still low)                                                           | §1                  |  [x]   |
| 💎  |   9   | VMM walker conversion -- derefs onto the HHDM helper                                                               | §2                  |  [/]   |
| 💎  |  19   | Page-table entries and CR3 as distinct types (cast refused)                                                        | §9                  |  [ ]   |
| 💎  |   3   | Linker VMA/LMA split + higher-half jump (one unit)                                                                 | §1, §2, §9          |  [x]   |
| 💎  |   4   | Descriptor tables + per-CPU at high addresses + AP path                                                            | §3                  |  [x]   |
| 💎  |  23   | Private process memory and its NT calls (split from §5)                                                            | §4                  |  [x]   |
| 💎  |   5   | `boot_info` / framebuffer handoff + identity teardown                                                              | §3, §23, D01 T01 §8 |  [x]   |
| 💎  |   6   | Per-process PML4: kernel high shared, user low private                                                             | §3, D01 T10 §8      |  [x]   |
| 💎  |  26   | A section grows while another thread maps it                                                                       | D03 T06 §15         |  [ ]   |
| 💎  |  25   | Review follow-up: Per-Process PML4: Kernel High Shared, User Low Private -- 3 left when its review chain stopped   | §6                  |  [x]   |
| 💎  |   7   | Retire `0x800000` USER_BASE ceiling + BSS guard                                                                    | §6                  |  [ ]   |
| ⭐  |   8   | 5-level paging (LA57) support -- exceeds Win11                                                                     | §1, §3              |  [/]   |
| 💎  |  20   | Review follow-up: Linker VMA/LMA Split + Higher-Half Jump -- 1 left when its review chain stopped                  | §3, T12 §6          |  [ ]   |
| 💎  |  21   | Review follow-up: Descriptor Tables + Per-CPU at High Addresses + AP Path -- 4 left when its review chain stopped  | §4                  |  [x]   |
| 💎  |  22   | Review follow-up: Bootloader / `boot_info` / Framebuffer High Handoff -- 4 left when its review chain stopped      | §5                  |  [/]   |
| 💎  |  24   | Review follow-up 2: Bootloader / `boot_info` / Framebuffer High Handoff -- 3 left when its review chain stopped    | §22                 |  [/]   |
| 💎  |  27   | Review follow-up 2: Per-Process PML4: Kernel High Shared, User Low Private -- 2 left when its review chain stopped | §25                 |  [x]   |

> 💎 = parity work -- matches the Windows 11 and Linux memory model.
> ⭐ = exclusive work -- LA57 5-level paging is supported by Linux but **not** Windows; Impossible OS can surpass Win11 here.
> 🔥 = unblocks the stalled kernel queue; depends on nothing and ships FIRST (see §10, then the §11 sweep that collects on it).
> **Ship order note:** the row order above IS the ship order; the number column is the section-heading id. Original §2 (direct map + walker conversion) was SPLIT 2026-07-16 on the design review's SPLIT-CONFIRMED verdict (2+ worker contexts) into §2 (HHDM construction, additive, kernel still walks identity) and a new §9 (walker conversion) appended at file end to keep the §5/§6/§7 external XREF anchors stable. §9 ships between §2 and §3; §3 and §5 both depend on it.

---

## 1. Memory-Map Design + Canonical Layout Decision

Pin the target virtual layout BEFORE touching code. This section produces a design doc + constants, not runtime behavior; it is `codex-design-review` gated.

- [x] `KERNEL_VIRT_BASE` = `0xffffffff80000000` (`MM_KERNEL_VIRT_BASE`) -- FORCED by the `-mcmodel=kernel` already in `Makefile:25`, whose `R_X86_64_32S` relocs resolve only in the top 2 GiB; the Windows-style base fails to link
- [x] Bring-up SITE = (a) bootloader: `setup_page_tables()` also installs the high mapping, so the EXISTING call at `bootx64.c:10675` IS the low->high transition -- no far jump / `lretq`. §5 co-designs with §3
- [x] ELF handoff pinned: `load_kernel()` ALREADY copies by `p_paddr` so NO loader change is needed; `linker.ld` gains the `AT()` split, and `jump_to_kernel()` calls a high `st_value` that site (a) maps
- [x] Canonical map defined in `include/kernel/mm/memmap.h`: user / HHDM / MMIO / per-CPU / image windows, each base + extent pinned by `_Static_assert` (canonicality, non-overlap, LA57 invariance, 2 MiB LMA)
- [x] Physical->virtual scheme = fixed-offset HHDM. TWO DISTINCT relations (HHDM vs kernel-image) as separate range-checked APIs; `mm_hhdm_to_phys()` REJECTS an image address instead of returning a wrong one
- [x] Direct-map ALIAS policy: sparse RAM-only from validated UEFI types; NX + writable, never User; MMIO excluded; no writable kernel-image alias (it would defeat `wx.c`)
- [x] Transition plan: the bring-up identity map is TRANSIENT -- shrink to the AP envelope, clear User, retire after all APs ack. Permanent 4 GiB retention REJECTED (writable+User+exec alias of kernel text)
- [x] `docs/infrastructure/kernel-address-space.md` written; `codex-design-review` returned 4 High, all verified at file:line and adopted; follow-ups filed as concrete items in §2/§3/§4
- [x] Commit: `"docs: kernel address-space design -- higher-half layout + direct map"`

**Test checkpoint:** Design doc exists and passed `codex-design-review` with no unresolved High findings (all 4 adopted). `MM_KERNEL_VIRT_BASE` and the HHDM base are canonical -- verified by mutating each layout constant and confirming its `_Static_assert` trips. No runtime change: `__kernel_end` stays byte-identical to baseline at `0x7ff000`. Test on: N/A (design section).

> **Test runner:** `bash tools/memmap-check/check.sh` (host gate, also wired into `scripts/test-tooling.sh`) | 52 checks, 0 failures

> **Notes:**
>
> - Shipped `include/kernel/mm/memmap.h` (5 windows, 22 `_Static_assert`s, HHDM + image translation helpers) and `docs/infrastructure/kernel-address-space.md` (7 pinned decisions with measured evidence).
> - Zero image cost: `vmm.c` includes `memmap.h` so the assert gate compiles every build, but only asserts + unused inlines are emitted -- `__kernel_end` unchanged at `0x7ff000`, which is why §1 ships despite the BSS ceiling.
> - Behavioral gate `tools/memmap-check/check.sh` (52 host checks, wired into `test-tooling.sh`): asserts cannot evaluate a static-inline call, and clang-19 does NOT diagnose the top-of-space wraparound even under `-Weverything` -- host gcc does.
> - The SSOT claim is ENFORCED, not aspirational: `user_range.h` and `smp.h` now include `memmap.h` and assert their sub-ranges sit inside the canonical windows; both assert sets are mutation-tested.
> - Canonical doc: [`docs/infrastructure/kernel-address-space.md`](../../docs/infrastructure/kernel-address-space.md); CLAUDE.md Safety Gates carries the two binding rules (the relations are not interchangeable; never an exclusive image-window bound).
> - Scope boundary: §1 owns the layout decision + constants; §2 the direct map + walker conversion + the `PT_PML4` binding (all while the kernel still links low), §3 the linker split + high-half jump as one atomic unit, §4 AP-envelope retirement, §7 the `USER_BASE` retirement that unblocks `test_highhalf.c`.
> - §2/§3 were resequenced 2026-07-16: the original §2 (linker split) could not ship alone -- it links high with nothing mapped there, so it does not boot, and the runner ships+pushes per section. The additive direct-map work was pulled ahead of the flip instead, which `vmm.c:1417-1419` already anticipated ("moves to `mm_phys_to_hhdm()` when the direct map lands"). Each section is now independently bootable, per this TODO's own sequencing rule.

> **Verified:** 2026-07-15 | commit `99d70510` | 8/8 items | build OK | smoke PASS (KVM 3.23s) | tests 21408/21408 PASS | host gate 52/52
> **Deferred:** [M] the in-kernel `test_highhalf.c` suite cannot ship -- it tripped the BSS guard with zero headroom (reason: the ceiling this TODO exists to retire) -> XREF: 02-kernel-core/TODO-33-higher-half-kernel-relocation.md §7 (item: "`test_highhalf.c` (shipped in §3, `TEST_CAT_MM`) gains the retired-ceiling case"); the suite itself shipped with §3
> **Quality reviewed:** 2026-07-15 | Codex 7x (design, adversarial, consistency, perf, re-adversarial) | 5H+8M+2L fixed, 0 open | scope: kernel-code-quality

---

## 2. Direct Map Construction (kernel still low)

Build the HHDM direct map and install it in an unused PML4 slot while the kernel still links and boots LOW and still WALKS page tables via the identity map. Purely ADDITIVE: it changes no address the kernel executes from and touches no existing walker, so it is independently bootable. The walker conversion that moves every deref onto this map is split out to §9 (design review SPLIT-CONFIRMED, 2026-07-16, 2+ worker contexts); together §2 + §9 shrink §3 to the flip itself.

> [!IMPORTANT]
> **Why this precedes the linker split.** §1's own bring-up comment pins the order: `vmm.c:1417-1419` says the raw-physical CR3 takeover "moves to `mm_phys_to_hhdm()` when the direct map lands". The HHDM is a NEW window in an unused PML4 slot, so installing it does not move any address the kernel executes from. The kernel-IMAGE mapping is deliberately NOT here: pre-split the image's physical base is still `0x100000`, not `MM_KERNEL_PHYS_BASE` (`0x200000`), so mapping the image window belongs with the split that moves it (§3).

> [!WARNING]
> **HIGH RISK -- the riskiest paging change in the system. Codex design review (2026-07-16, `[review-kind: design]`) returned NO-SHIP on the original 2 MiB-only / fixed-pre-EBS-arena plan; the 3 HIGH findings + Q1-Q4 are adopted into the items below.** (1) [RESOLVED by §9, commit `49883c1f`] the kernel root WAS physical-as-pointer and `vmm_get_kernel_cr3()` returned it raw for CR3, so a blanket HHDM conversion would have triple-faulted at the next kernel-task switch; §9 shipped the split -- `kernel_pml4` is the HHDM WALK pointer and the physical CR3 root is derived via `mm_hhdm_to_phys(kernel_pml4)`, so a walk pointer never reaches CR3. (2) NX HHDM leaves are walked before `cpu_enable_nx()` (`boot_hw.c:493` vs `:612`; `bootx64.c` never touches EFER); with NXE=0 bit 63 is RESERVED, so the first HHDM walk faults on the BSP AND every AP. (3) [H1] 2 MiB-only leaves cannot express the sparse RAM-only map: UEFI usable ranges are 4 KiB-aligned (`bootx64.c:9120`), so a partial 2 MiB bucket at any edge/hole either aliases reserved/MMIO WB (forbidden) or leaves a PMM frame with no leaf -- `mm_phys_to_hhdm()` only range-checks (nonzero, <64 TiB), so the miss is a silent phys-page-0 write (`memmap.h:298-304`), not a fault. (4) [H3] a WRITABLE HHDM alias of the kernel image (loaded into EfiConventionalMemory) defeats `kernel_wx_protect()` (`boot_interrupts.c:195-211`) -- §1 Decision 6 / `kernel-address-space.md:143-145` forbid it.

- [x] INSTALL-SITE = (a) bootloader: `bl_hhdm_reserve_arena()` sizes+allocates the arena PRE-EBS; `setup_page_tables()` installs leaves POST-EBS (memory writes only); it owns PML4 slot 0, 273-400 free
- [x] [F2] `bl_hhdm_collect_usable`: page-aligned, coalesced usable-RAM intervals (the types `pmm_init` frees), clamped to the 64 TiB window; adds the retained fixed PT frames `0x70000-0x75fff`; kernel-image envelope excluded at emit
- [x] [Q1/F2] `bl_hhdm_worstcase_pages()`: occupancy-based PDPT/PD (holes cost nothing) + envelope-aware PT budget; `AllocatePages(AllocateMaxAddress, <4 GiB)`; every arena frame bounds-checked (fail-closed)
- [x] [F1] `bl_hhdm_retag_arena_reserved()`: POST-EBS splits the mmap and tags every live arena frame `UEFI_MMAP_RESERVED` (capacity-checked; used-prefix/fallback below) so `pmm_init` keeps them used; arena in §9 plan
- [x] [Q1/H1/F3] `bl_hhdm_install_leaves()`: PML4 slots 273+(phys>>39) (273-400, bound-checked); 2 MiB whole-bucket PS=1 PDEs + 4 KiB partial PTs; leaves NX+Writable+supervisor, tables P|RW, never User
- [x] [Q2/Q3] `bl_enable_nxe()`: CPUID.NX-gated EFER.NXE RMW + read-back + FATAL, before any NX leaf is WALKED; NXE persists BSP->kernel, APs enable it in the trampoline
- [x] [H3] kernel-image PT_LOAD envelope `[g_kernel_img_lo,g_kernel_img_hi)` excluded from the writable HHDM alias AND from the arena location (disjointness assert) so the HHDM cannot defeat W^X -- §1 Decision 6
- [x] Bind `PT_PML4` to `MM_PML4_PHYS_LIMIT` via mirrored literal + local `_Static_assert(PT_PML4 < 4 GiB)` in `bootx64.c`. Closes §1 Deferred (AP 32-bit CR3 truncation)
- [x] `POST16` 0xB061-0xB065 around the HHDM steps (PLAN/ARENA_OK pre-EBS, NXE/INSTALL/OK post-EBS), classified in `tools/post16-manifest`; smoke-verified in order
- [x] Reclaim the unused worst-case arena tail: retag only the `s_hhdm_arena_next` used frames RESERVED (retag after `bl_hhdm_install_leaves`), leaving the ~4-5 MiB over-allocation for pmm to free (review defer; efficiency, not correctness)
  - Built on `lane/lane-1`, integrated on main 2026-12-08 (build, suite, 42-leg boot matrix): extracted pure two-phase `boot_hhdm_retag_range()`, `boot_hhdm_count_pmm_freeable_pages()`, and `boot_hhdm_retag_arena_with_fallback()` into `include/boot/boot_hhdm_retag.h`; moved `bl_hhdm_retag_arena_reserved()` in `src/boot/uefi/bootx64.c` to run AFTER both `bl_hhdm_install_leaves()` and `bl_hhdm_install_fw_aliases()` so `s_hhdm_arena_next` covers the probe frame plus every live HHDM and firmware-alias page-table frame; added whole-arena fallback on full-map prefix-split overflow and `map_freeable` tail accounting (counting tail pages covered by freeable descriptors in the handed-off map prior to `pmm_init()`'s fixed reservations); added host unit tests in `tools/memmap-check/test-memmap-layout.c`.
- [x] Commit: `"boot: HHDM direct map construction (kernel still walks identity)"`

→ XREF: `00-infrastructure/TODO-08-automation-hardening.md` §72 (item: "`jump_to_kernel()` compares a word the HHDM walk does not modify") -- this section's readback check halted a machine with 1 GiB of RAM or less until 2026-11-24.

**Test checkpoint:** `=== BUILD OK ===`; `scripts/test-smoke.sh` boots to `C:\>`; full `scripts/test.sh` green. The kernel still runs LOW from the identity map AND still walks page tables physically -- this section only INSTALLS the HHDM in unused PML4 slots, so behavior is unchanged and the section is independently bootable. The readback proof runs in the BOOTLOADER (`jump_to_kernel`, after CR3 loads the HHDM): a frame read through its HHDM alias must equal the identity read (aliasing) and the walk of an NX leaf proves EFER.NXE landed -- an in-kernel test is BSS-blocked until §7 (same ceiling as `test_highhalf.c`). The walker conversion and its identity-map-disabled test are §9. Test on: QEMU KVM + TCG.

> [!NOTE]
> **Regression risk: MEDIUM (construction only; the HIGH-risk walker conversion is §9).** This section adds a mapping in unused slots and touches no address the kernel executes from or walks through, so its failure modes are contained to the install itself: the design review found a sparse-map hole leaves a PMM frame with no leaf (silent phys-page-0 write on any later HHDM read) and a writable kernel-image alias defeats W^X. Both are construction-time invariants tested here. Rollback: revert the HHDM install (no existing PTE or pointer changes). The repo-wide 13-site deref conversion, the root phys-vs-walk split, and the identity-map-disabled test all live in §9.

> **Test runner:** `bash tools/memmap-check/check.sh` (host, PML4-slot math) + `scripts/test-smoke.sh` (bootloader readback "HHDM: direct map verified" + boot to `C:\>`) | 0 failures. In-kernel suite BSS-blocked -> §7.

> **Notes:**
>
> - Shipped the HHDM constructor `bl_hhdm_*` in `src/boot/uefi/bootx64.c`: pre-EBS arena sizing + `AllocateMaxAddress`, post-EBS `UEFI_MMAP_RESERVED` retag + multi-slot leaf install (2 MiB PS=1 + 4 KiB partial, NX/RW) into PML4 273-400, plus EFER.NXE.
> - Additive only: installs into unused PML4 slots, enables NXE on the BSP, touches no address the kernel executes from; smoke boot unchanged (`C:\>`, POST16 0xB061-0xB065 + `jump_to_kernel` identity-vs-alias readback verified).
> - Root cause fixed: the bootloader does NOT zero `.bss` (firmware poisons it 0xAF), so `g_kernel_img_hi`/`g_hhdm_arena_*` are reset at RUNTIME; without it the disjointness check false-fataled on poison.
> - Added `mm_hhdm_pml4_slot()` + `MM_HHDM_PML4_SLOT`(273)/`_LAST`(400) to `memmap.h` (host-tested in `tools/memmap-check`); §9 reuses them. Codex design + adversarial adoptions in the commit message.
> - Canonical doc: [`docs/infrastructure/kernel-address-space.md`](../../docs/infrastructure/kernel-address-space.md).
> - Scope boundary: §2 owns HHDM CONSTRUCTION only; §9 owns walker conversion + root phys-vs-walk split + identity-map-disabled test; §7 retires the BSS ceiling blocking the in-kernel suite.

> **Verified:** 2026-12-08 | commit `2e182b8a3` | 13/13 items | build OK | suite 40482+17 PASS | smoke matrix 42/42 | host gate PASS (first verified 2026-07-17 at `e9c73f8f`)
> **Quality reviewed:** 2026-12-08 | Astra plan, round, performance, completion, reconciliation on the tail reclamation (last: none; 1 P1 + 1 P2 + 1 P3 fixed) | 2026-07-17: Codex 5x (design, adversarial, consistency, perf, re-adversarial) | 3H+1M fixed, 1M deferred, 1M rejected | scope: boot-code-quality
> **Design reviewed:** 2026-07-16 | TWO Codex `[review-kind: design]` rounds. Round 1 NO-SHIP -> SPLIT into §2 (HHDM construction) + §9 (walker conversion). Round 2 (post-split, install-site (a) plan) NO-SHIP -> 3 HIGH adopted into the items above and VERIFIED at file:line: F1 the PMM reclaims an EfiLoaderData arena (pmm.c:203-219 frees Loader/BootServices, reserves only 1 MiB+image) -> retag the arena interval `UEFI_MMAP_RESERVED` in the normalized mmap; F2 sizing must consume the FINAL post-carve plan (W^X carve makes a whole bucket partial) + use the loaded ELF `p_paddr` envelope, not kernel symbols; F3 HHDM spans PML4 slots 273-400 (64 TiB), not one slot -> multi-slot install loop. Q3 NXE safe if CPUID-gated RMW + read-back + FATAL; Q4 no TLB hazard (inactive root, slot 0 untouched). **Design DONE + adopted; §2 items are the implementation-ready spec -- a fresh context implements DIRECTLY (skip re-review, cite this stamp).** Install-site RESOLVED to (a) bootloader.

- [x] Reclaiming the tail can halt a previously bootable machine
  - P1, plan pass at `7ce304048`, `src/boot/uefi/bootx64.c:14699-14705`
  - Resolved via `boot_hhdm_retag_arena_with_fallback()` in `include/boot/boot_hhdm_retag.h`: two-phase capacity pre-check leaves the map unchanged on prefix-split overflow and retries whole-arena reservation, reporting `map_freeable=0` and `whole-arena fallback`; covered by the 512-entry full-map test in `tools/memmap-check/test-memmap-layout.c`.
- [x] The diagnostic can report reclaimed pages that PMM never receives
  - P2, plan pass at `7ce304048`, `src/boot/uefi/bootx64.c:12642-12650`
  - Resolved via `boot_hhdm_count_pmm_freeable_pages()` in `include/boot/boot_hhdm_retag.h`: logs `used/total`, `unused`, and `map_freeable` counted strictly from PMM-freeable descriptors in the final handed-off map (prior to `pmm_init()`'s own fixed reservations such as KUSD and the user-PT window); covered by the truncated-map and partial-coverage tests in `tools/memmap-check/test-memmap-layout.c`.

- [x] The checked F1 item still requires reserving the entire arena
  - P3, completion pass at `5c4678b6d`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:124`
  - Resolved: updated F1 (line 124) to state that every live arena frame stays reserved and to point to the reclamation item for the used-prefix and whole-arena fallback rules, preserving the historical verification stamp.

---

## 3. Linker VMA/LMA Split + Higher-Half Jump

Relink the kernel at the high virtual base, map the image there, and make the existing bootloader call the low->high transition. **This section is the atomic unit: the linker split and the jump CANNOT be separated** -- after the split the kernel links high, and nothing maps it there until the jump lands. §2 has already built the direct map and §9 has moved the walkers onto it, so what remains here is the flip itself. (Depends on §9: the flip keeps the identity map live, but the walkers must resolve through the HHDM before §5 retires that map.)

> [!IMPORTANT]
> **Site (a) is pinned by §1: the bootloader.** There is no `entry.asm` in the tree -- `bootx64.c` builds the only early page tables and calls `kernel_main` via ELF-symbol lookup, so `setup_page_tables()` installs the high mapping and the EXISTING call at `bootx64.c:10675` becomes the transition. No far jump, no `lretq`, no CS reload. Consequently §5's `boot_info`/framebuffer translation is CO-DESIGNED with this section rather than following it: `kernel_main` executes high from its first instruction, so there is no "boots low, reinterprets `boot_info` later" phase to defer into.

- [x] `memmap.h`: `MM_KERNEL_PHYS_BASE` becomes `0x2000000` (Q3 (b), above the OVMF MEMFD per Q125) with its alignment assert; `MM_KERNEL_IMAGE_BASE` follows
  - The at-or-above-`USER_PT_WINDOW_END` assert goes in `user_range.h`, beside its containment asserts, where both constants are visible
- [x] `src/boot/linker.ld`: VMA at `MM_KERNEL_IMAGE_BASE` (not `MM_KERNEL_VIRT_BASE`: `kernel_main` must fall inside the image leaves), LMA at `MM_KERNEL_PHYS_BASE` through `AT()`; `-mcmodel=kernel` stays
  - Exports `__kernel_phys_start`/`__kernel_phys_end` from the LMA; `readelf -l build/kernel.exe` shows VirtAddr high and PhysAddr at the LMA
  - `PHDRS` emits one page-aligned PT_LOAD per permission: text RX, rodata R, data and bss RW
- [x] Every PHYSICAL consumer of the image bounds asks `kimage.h`: `pmm.c` (kernel end, the 1 MiB reservation, a bitmap disjoint from the image), `boot_payload.c` overlap, `boot_stack.c` overlap
  - `kimage_phys_start()`/`kimage_phys_end()` translate the virtual linker bounds with `mm_image_virt_to_phys()`; the map fallback in `bss-headroom.py` reads the exported `__kernel_phys_*`
- [x] `bss-headroom.py` (the `build.sh` gate and the advisory `section-manifest.py` reads) checks each physical PT_LOAD interval for overlap with the reserved intervals (user window, firmware floor), not an image end against `USER_BASE`
  - The map fallback uses physical bounds or answers unknown; tests: an image wholly above `USER_PT_WINDOW_END` passes both interfaces, one that straddles the window is refused
- [x] `load_kernel()` requires every PT_LOAD to keep `p_vaddr - p_paddr == MM_KERNEL_IMAGE_BASE - MM_KERNEL_PHYS_BASE` over its whole extent, and `kernel_main` in the executable segment at its copied byte; it still copies by `p_paddr`
  - Before the handoff the loader walks its new root: `kernel_main` translates to that byte with execute allowed; a refusal test covers a valid low LMA with a stale low VMA and symbol
- [x] The loader keeps its verified pre-copy segment claims (disk and UKI boots) and adds no second claim of the image
- [x] The common verified PT_LOAD loop (disk and UKI) keeps each segment's VA extent, physical base and flags in loader-owned storage; `setup_page_tables()` maps the image at `MM_KERNEL_IMAGE_BASE` from those records with 4 KiB pages
  - Its tables (and the identity splits below) come from the arena before the final used-prefix retag, so every table frame is in the direct map and reserved in the map PMM receives
  - The pre-handoff walk also checks one data page writable and NX
  - The existing call in `handoff.asm` is the transition (no far jump, no CS reload); POST16 (0xBxxx) inside the copied trampoline around its CR3 write and before its call, and the entry marker from the high kernel
- [x] No writable or executable low alias of the image survives: the identity leaves over `[__kernel_phys_start, __kernel_phys_end)` are split or dropped in the loader's root, the kernel's root and every user root (`kern_pd`)
- [x] `vmm.c` NX pass bounds the image by the image window, not `0x100000`; a test reads the effective permissions of one `.text` frame through its high VA and any low alias
- [x] The BSP starts on a high stack VA: `handoff.asm` loads RSP with the direct-map alias of the loader stack before its call, so no low frame exists to pivot; `boot_stack_init()` validates the physical stack through `mm_hhdm_to_phys()`
  - The loader puts the stack extent in the direct map whatever the capped memory map keeps (as it does the page tables and arena), and checks every stack page writable at its frame before the handoff
  - A BSP stack capture taken after Phase 0 reaches `kernel_main`
- [x] `struct boot_stack_info` keeps the physical base and the VA base apart; every reader of the BSP stack takes the one it means
  - Physical: `pmm.c`'s overlap checks and its RSP sample (translated with `mm_hhdm_to_phys()` before a frame index is taken), `boot_stack.c`'s ownership checks
  - VA: the stack bounds the unwinder and the panic trace use, the guard; a sweep of every `%rsp` sample in `src/kernel` is in the commit message
  - Its permanent guard goes on the mapping in use: an installer that takes the active VA and its expected frame, verifies the translation and clears that VA (removable guards keep their identity checks)
- [x] One translator, `mm_virt_to_dma()` (image VA, direct-map VA or identity VA to physical; anything else refused), is the only way a CPU address reaches a device
  - Every descriptor builder translates a CPU pointer into a checked local before it writes the field: virtio-blk direct and indirect chains (the outer table pointer too), flush, discard and zoned commands, `virtq_add_buf()`, the tablet's event buffers, AHCI PRDs; NVMe PRPs already take PMM physical addresses
  - Lint Check 46 (`scripts/lint/check_dma_cast.py`) refuses a pointer cast, or an unchecked translation, stored into a device address field (virtqueue `addr`, TRB `parameter`, PRD `dba`/`dbau`, `ctba`/`ctbau`, `prp1`/`prp2`); data flow through a local is left to the proof boots
  - Proof after the jump: virtio-blk GET_ID returns the known serial, a read into a high-address buffer and a flush from the high stack pass (indirect on and off), a negotiated discard passes, a virtio-tablet event arrives and its buffer requeues, a USB mass-storage read passes
- [x] The AP envelope stays: trampoline (`0x8000`), `AP_DATA` (`0x8E00`) and the temporary stacks stay identity-mapped in every bring-up root until every AP has acknowledged (section 4 moves the rest)
- [x] Identity map otherwise unchanged here: early code still reads handoff pointers physically, and its teardown is section 5
- [x] Commit: `"boot: kernel linker VMA/LMA split + higher-half jump"`

**Test checkpoint:** The boot matrix passes, and each of KVM and TCG at 1 and 2 CPUs reports the expected online CPU count. Serial shows the high-half POST16 sequence in order; the kernel reaches its existing Phase-1 banner from a high virtual RIP (`llvm-addr2line` on a logged RIP resolves to a `MM_KERNEL_VIRT_BASE` address). `=== BUILD OK ===` and the smoke test boots to `C:\>`. Test on: QEMU KVM + TCG; **bare metal (deferred human sign-off per the policy above -- NOT an implementation prerequisite)**.

> **Test runner:** `bash scripts/test.sh SUITE=mm` (HigherHalf suites pass; the device proofs skip without their devices); `bash scripts/test-dma-proof.sh` boots virtio-blk (indirect on and off), USB mass storage and the tablet and must print `DMA proof: PASS`.

> **Verified:** 2026-12-09 | commit `3a884b678` | all section items [x] | build OK | suite 40715+17 PASS | smoke matrix 43/43 (every crash leg checks the handoff order and Phase 1 RIP on its first boot) | DMA proof PASS

> **Quality reviewed:** 2026-12-09 | Astra plan, round, performance, completion, reconciliation from base `f64d051c9` (last reconciliation at `b4783fe75`: one P3, fixed in `3a884b678`; nothing blocking) | scope: boot-code-quality, kernel-code-quality | open findings outside this section's range filed in section 20 (Spawned-by: section 3 review)

> **Check 7 floor (workaround):** this section took `load_kernel()` to 1,042 lines, past the resolver's 1,024-line body scan, so its seven stamped refs no longer resolve and the stub-lint floor is recorded at 545 (was 552). The resolver fix is built and ground-truthed but held: the strict identity gate has no clearing path for its gains. -> XREF: [the TODO metadata layer, section 61](../00-infrastructure/TODO-06-todo-metadata-layer.md#61-the-resolver-finds-a-bodys-closing-brace-however-long-the-function-is) (item: "Remove `_BODY_SCAN_LIMIT`").

> [!WARNING]
> **Regression risk: HIGHEST in the system.** A wrong transient identity map or a non-canonical base triple-faults at the CR3 load with NO serial output. The split and the jump ship as ONE commit -- an intermediate commit that links high without mapping high does not boot, so it must never be pushed alone. Rollback: revert to the identity-mapped low kernel (this whole section as a unit); §2's direct map is independent and stays. Keep `scripts/test-smoke.sh` green at every step.

> **Notes:** Reopened 2026-11-11: Q3 is answered in `todo/answers.md`, so apply the answer and build this section. Was Deferred: [Critical] 2026-07-17 -- awaiting-operator design decision. `codex-design-review` returned **NO-SHIP** (2 Critical + 2 High, all verified at file:line); §3 cannot ship standalone. **BLOCKER (crit #2): physical collision.** The image is 6.99 MiB (`__kernel_start` 0x100000 .. `__kernel_end` 0x7fe000); at LMA `MM_KERNEL_PHYS_BASE` 0x200000 it ends at phys 0x8fe000, overlapping `USER_PT_WINDOW` [0x800000, 0xa00000]. User exec still writes the launcher ELF + stack to identity-mapped phys 0x800000, overwriting the kernel `.bss` tail + PMM bitmap; PMM reservation cannot stop a direct user write, and the smoke test reaches `cmd.exe` so gating userspace fails the ship checkpoint. A 6.99 MiB image does not fit 2 MiB-aligned below 0x800000 (only 6 MiB free), so the fix is a SEQUENCING decision the runner will not make unattended: (a) relocate user processes to private physical frames BEFORE §3 (pull §6 ahead of the jump), or (b) re-base `MM_KERNEL_PHYS_BASE` above `USER_PT_WINDOW` in `memmap.h` (pinned-SSOT/layout change). Circular dep (§3 <-> §6/§7) the plan did not resolve. Re-attempt corrections captured: crit #1 -- checklist item "Set the linker VMA to `MM_KERNEL_VIRT_BASE`" is WRONG; VMA must be `MM_KERNEL_IMAGE_BASE` (0xffffffff80200000) or `kernel_main`'s `st_value` falls outside the image leaves and triple-faults. high #3 -- `boot_payload.c:152-153` also reads `__kernel_start`/`__kernel_end` as PHYSICAL bounds; after the split they are high VMAs, silently disabling payload-vs-image overlap detection (repoint to `__kernel_phys_start/end`). high #4 -- the post-load reservation must claim the image PLUS the max PMM bitmap extent before ANY post-load Boot Services alloc. Confirmed OK: `AT()` + LMA-derived symbols is valid, and the existing 4 GiB identity map already covers the transition RIP/stack (no second transient map needed). -> XREF: `todo/answers.md` Q3 (higher-half vs user-frame relocation sequencing -- operator decision); implementation owner for option (a) is this file §6 (item: "User mappings go in the lower half only; remove the assumption that user pages live just above the kernel").

- [x] The build gate rejects every image linked at 10 MiB
  - P1, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:179`
  - Recommendation: Change the owning gate to check physical PT_LOAD intervals for overlap with reserved intervals. Cover an image wholly above USER_PT_WINDOW_END and one that straddles the window.
  - Answered in the plan (second revision): the gate checks physical intervals for overlap.
- [x] The post-load allocation double-claims the kernel image
  - P1, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:181`
  - Recommendation: Keep the verified pre-copy segment claims for disk and UKI boots. Remove the second claim and verify that the PMM-selected bitmap is disjoint from the relocated image.
  - Answered in the plan (second revision): the pre-copy claims stay and no second claim is made.
- [x] Installing the BSP guard at its direct-map VA halts boot
  - P1, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:186`
  - Recommendation: Add an installation path for the permanent BSP guard that accepts the active VA and expected backing frame, verifies the translation, and clears that VA. Preserve the identity and frame-reuse checks for removable guards.
  - Answered in the plan (second revision): a permanent-guard installer takes the active VA and its frame.
- [x] The virtio checklist misses the device-writable payload used during initialization
  - P2, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:187-188`
  - Recommendation: Include the data descriptor in the DMA conversion. Exercise GET_ID with a known device serial and verify a read into a high-address payload in both descriptor modes.
  - Answered in the plan (second revision): data buffers and GET_ID are in the DMA item.
- [x] The checkpoint can pass without demonstrating AP bring-up
  - P3, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:193`
  - Recommendation: Run KVM and TCG each with SMOKE_SMP=1 and 2. Require the expected online CPU count alongside the high RIP and prompt in each run.
  - Answered in the plan (second revision): the checkpoint runs 1 and 2 CPUs and requires the online count.
- [x] The transition markers point to the wrong execution site
  - P3, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:182-183`
  - Recommendation: Place the CR3 and pre-call markers inside the copied trampoline using position-independent code. Emit the successful-entry marker from the high kernel.
  - Answered in the plan (second revision): the markers sit in the copied trampoline and the high kernel.

- [x] The proposed layout assertion cannot compile in memmap.h
  - P1, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:176`
  - Recommendation: Keep the physical base and alignment assertion in memmap.h. Put the cross-header assertion beside the existing containment assertions in user_range.h, where both constants are visible.
  - Answered in the plan (third revision): the cross-header assert goes in `user_range.h`.
- [x] A valid loader stack can be absent from the direct map
  - P1, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:188-189`
  - Recommendation: Include the loader-owned stack extent in HHDM sizing and construction independently of the capped map. Verify that every usable stack page resolves writable to its expected frame before switching RSP. Cover a capped map that omits the stack descriptor.
  - Answered in the plan (third revision): the loader maps the stack extent itself and every page is checked before RSP moves.
- [x] The QEMU tablet posts kernel-image addresses for device writes
  - P2, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:190-191`
  - Recommendation: Include the shared virtqueue submission path in the DMA conversion. Exercise a tablet event and its requeued buffer with virtio-tablet-pci after relocation.
  - Answered in the plan (third revision): one translator at every descriptor builder, `virtq_add_buf()` included; a tablet event is in the proof.
- [x] USB mass-storage commands publish high BSP stack addresses
  - P2, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:188-191`
  - Recommendation: Cover xHCI bulk transfers explicitly. Use DMA-backed buffers or translate contiguous physical spans before constructing each TRB, then verify USB mass-storage enumeration and a sector read after the stack switch.
  - Answered in the plan (third revision): xHCI TRB construction uses the translator; a USB mass-storage read is in the proof.

- [x] The entry check can accept an address outside the installed high mapping
  - P1, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:183-187`
  - Recommendation: Require every loaded segment to obey the fixed VMA-to-LMA offset across its full extent. Before handoff, verify that the new root translates kernel_main to the expected physical byte with execute permission. Add a refusal case with a valid low LMA and a stale low VMA and symbol.
  - Answered in the plan (fourth revision): every segment keeps the fixed VMA-LMA offset and the loader walks its root for `kernel_main` before the handoff.
- [x] Direct virtio-blk chains bypass both named translation sites
  - P2, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:192-194`
  - Recommendation: Route every CPU-buffer descriptor assignment in those four files through a shared descriptor builder, including the outer pointer to an indirect table. Verify a high-stack flush and a negotiated discard or zoned command as well as ordinary I/O.
  - Answered in the plan (fourth revision): the translator sits inside the descriptor-write primitive, with a lint check on raw stores.
- [x] Moving only RSP breaks the live BSP frame chain
  - P2, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:189-191`
  - Recommendation: Specify a stack pivot at an assembly continuation with no live low C frames, or explicitly rebase the live frame chain. Check that a BSP stack capture after the pivot reaches the expected boot caller.
  - Answered in the plan (fourth revision): the loader hands the kernel a high RSP, so there is no pivot.
- [x] The headroom advisory still reports a collision for every relocated build
  - P2, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:181-182`
  - Recommendation: Use the physical interval calculation for both gate and advisory results. Make the map fallback use physical bounds or return unknown when it lacks them. Run the above-window fixture through both interfaces.
  - Answered in the plan (fourth revision): gate, advisory and map fallback share the physical interval check.

- [x] Reserve the new page tables before the loader releases the arena tail
  - P1, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:186-188`
  - Recommendation: Include the image and identity-split tables in the pre-EBS arena budget. Allocate and install them before the final used-prefix retag, then verify that every new table frame is HHDM-accessible and reserved in the map handed to PMM.
  - Answered in the plan (fifth revision): the image and split tables come from the arena before the retag and are checked reserved.
- [x] Preserve verified segment permissions across load_kernel() and setup_page_tables()
  - P1, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:183-186`
  - Answered in the plan (fifth revision): the verified loop keeps each segment's extent and flags; the mapper reads those on both paths.

- [x] PMM treats the high BSP stack pointer as a physical address
  - P1, plan pass at `f64d051c9`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:193-195`
  - Recommendation: Add pmm_init() to the high-stack checklist. Translate the sampled RSP and RSP minus eight bytes with mm_hhdm_to_phys() before deriving their frame indices. Keep the independent check that both physical frames are reserved.
  - Answered in the plan (sixth revision): the stack record splits physical and VA bases, and every reader (pmm_init's RSP sample included) takes the one it means.

> **Note:** The AHCI review findings that predate `f64d051c9` and are not relocation work moved to their owners rather than this section (watcher steer, 2026-12-09): -> XREF: `05-storage-filesystems/TODO-01-block-storage-hardening.md` section 4 (items: "Hot removal fails the non-queued command in flight", "Host-side DMA quiescence after a failed stop", and the FLUSH/TRIM residue under "Per-port submission ownership"); the kernel mutex lost wakeup is already filed -> XREF: `02-kernel-core/TODO-05-object-manager.md` (item: "Lock the event/mutex/semaphore waiter queues" at line 285). Two concurrent legacy submitters on one port are that roadmap's per-port submission ownership item, so this section adds no port lock; it keeps the TFES record (sampled by the ISR and cleared by `ahci_slot_arm`, both under `ahci_tag_lock`), the slot reclaim and the retired-port refusal.

- [x] [plan-delivery] The boot protocol gives the entry RSP as the direct-map top `MM_HHDM_BASE + kstack_base + kstack_size`; the fields stay physical
- [x] [plan-delivery] The trampoline reports B068 and B069 around its CR3 load; every smoke leg checks B066, B068, B069, B067 in order
- [x] [plan-delivery] A BSP frame-chain walk after Phase 0 ends at the frame `kernel_main` opened at the stack top (`test_highhalf.c`)
- [x] [record] The physical-bounds item names `kimage.h` and the map fallback's `__kernel_phys_*`
- [x] [record] The hardware sign-off queue holds a dated open item for this section (`overnight-todo.md`)

- [x] [plan-delivery] Both production walkers bound a BSP boot-stack walk by its validated run (`boot_stack_run_of()`), tested past the 64 KiB span and at the top
- [x] [plan-delivery] The loader's per-PT_LOAD link check is shared (`include/boot/kernel_segment.h`) and refuses a stale low VMA over the valid 32 MiB LMA in `test_uefi_boot.c`
- [x] [plan-delivery] Phase 1 logs its RIP; every smoke leg whose kernel runs (healthy and crash legs) resolves it to `boot_phase1` at a high address in that build's `kernel.debug`
- [x] [record] The DMA item states the per-builder translation and what Check 46 judges

- [x] [plan-delivery] Crash legs run the handoff and Phase 1 checks on the crashed boot's own lines (`first-boot`), never the recovery boot's

---

## 4. Descriptor Tables + Per-CPU at High Addresses + AP Path

Move the GDT, IDT, TSS, and per-CPU/`GS_BASE` state to high virtual addresses, and route SMP AP startup through the high-half transition.

> **Plan (2026-12-09, from the code at `9aab1667f`):** the tables and `cpu_data[]` are image statics, so section 3 already made them high; what is still low is every stack on these paths (the BSP entry stack, the IST stacks, each AP's kernel stack, and task and uthread kernel stacks), all used at their physical address through the identity map that section 5 removes. One allocator gives every kernel stack a direct-map address with a guard at that address, and the AP envelope gets its own mapping, mapped for a bring-up and removed after it.

- [x] Every CPU proves its tables high: BSP and each AP read back GDTR, IDTR and the TSS base (`sgdt`/`sidt`, TR descriptor) and halt naming the CPU if any is below `MM_KERNEL_IMAGE_BASE`; the `gdt.h` SYSRET asserts still hold
- [x] `GS_BASE` is `&cpu_data[n]` (image VA) on every CPU before its first interrupt, checked by readback; the item no longer claims `KERNEL_GS_BASE`, which holds the user TEB; stale "allocated from PMM" comments corrected
- [x] One kernel stack allocator (`kstack_alloc`/`kstack_free`): physical pages + guard below, used at the HHDM address; every producer that builds or publishes an RSP takes its stack from it
  - Inventory by RSP publication: BSP entry, BSP and AP IST (DF/NMI/MCE), each AP's kernel stack, `task_create` (its initial interrupt frame and saved RSP), `task_create_user` and `task_fork` kernel stacks, `thread_create` (its variable size), uthread and pending exec stacks, each with its rollback and free path
  - TSS `rsp0`/IST slots, `cpu_data[].rsp0` and the trampoline record hold high addresses; `bsp_entry_stack_*` and `idt_df_guard_reason()` compare high addresses and name an IST guard exactly
- [x] The guard is the HHDM leaf only, split in the shared upper-half tables every root uses; an acknowledged TLB shootdown runs before the stack is handed out
  - The identity alias is left alone: no stack is used through it, and section 5 retires it everywhere
- [x] Guard release restores the HHDM leaf, retires the registration, then frees to PMM; one slot per stack
  - One `_Static_assert` covers CPU stacks, task, thread, uthread and exec stacks and the fixed guards against `VMM_MAX_GUARD_PAGES`, replacing the task-only one
- [x] One bootstrap root for the boot, built in `smp_init`, kept once an AP can have loaded it, below 4 GiB: upper half shared with the kernel root, envelope pages identity-mapped; every AP and CPU online loads it
  - Once bringup can use the envelope, the kernel root holds no low leaf for it; a refused one keeps its leaf, since the page may be the firmware's (Q128)
  - Turning bringup off for the whole machine (`smp_disable_aps`) frees the root if it was built; a CPU that cannot be prepared is skipped and the root stays
  - The AP claims its record by live APIC ID (as today), switches to the kernel root in `ap_entry` and acks from high code
  - Timeout, revoke won: the AP never claimed, so its stack, TSS and IST are freed and a late claim parks it. Revoke lost (claimed): they stay allocated and the existing READY/ABANDONED arbitration decides: ABANDONED parks it, READY first publishes it online
- [x] The loader claims the envelope frames with `AllocateAddress` and retains them in the HHDM; the kernel reaches them only there, after `smp_init` checks the claim flag and the leaves, single-CPU path included
  - Claim refused (firmware owns a frame): the kernel never touches the envelope, logs why and boots on the BSP alone
- [x] AP path markers: each AP writes port-0x80 codes (`0xD2A1` up in `boot_init.h`) at trampoline long mode, high RSP loaded and `ap_entry`; the test kernel logs each AP's high RSP, GS_BASE and IST base
- [x] Tests: tables, GS_BASE and every stack high on each online CPU; a guard at a high stack VA labelled and refused from a CPU that warmed the translation first; release restores the aliases
  - `test_ap_bringup.c` checks the claim flag before its first envelope load, reads it through the HHDM, and walks the kernel root: no envelope leaf when bringup uses it; when refused or setup failed the leaf may stay (Q128), no frame is read and only the BSP is online; a kernel task from `task_create` runs on a high stack
  - Late AP before its claim, and AP stalled right after its claim, each past the timeout: both park unpublished, the second keeps its stack; READY landing between the last poll and arbitration publishes; an occupied-envelope boot runs on the BSP alone
  - Smoke legs check every AP line is high
- [x] Commit: `"boot: descriptor tables + per-CPU + AP startup in the higher half"`

**Test checkpoint:** All CPUs reach the scheduler from high-virtual RIPs; an intentional #DF still shows the guard-page label. The test kernel's serial shows per-AP high-half POST16. Test on: QEMU WHPX (2 CPUs) + TCG; **bare metal**.

> **Test runner:** `bash scripts/test.sh QUIET=1` (40,937 kernel + 17 user-mode, 0 failed) and `bash scripts/test-smoke-matrix.sh` (47 legs, including `envelope-taken`, `abandon-ap` and the `stack-guard` crash). The run on bare metal and WHPX is still owed.

> **Notes:** Reopened 2026-11-11: §3 is open work again (Q3 is answered), and the Depends On cell already orders this section after it. Was Deferred: [Critical] 2026-07-17 -- cascade-blocked on §3. This section builds on the higher-half kernel that §3's low->high jump establishes (Depends-On §3), so it cannot start until §3 lands. §3 is itself deferred awaiting an operator sequencing decision (the physical image / user-window collision). -> XREF: this file §3 (item: "Commit: `"boot: kernel linker VMA/LMA split + higher-half jump"`") + `todo/answers.md` Q3.

> **Verified:** 2026-12-10 | commit `66e334782` | all section items [x] | build OK | suite 40937+17 PASS | smoke matrix 47/47 (TCG and KVM; bare metal and WHPX owed) | static analysis clean, release flavor included
>
> **Quality reviewed:** 2026-12-10 | Astra from base `ad8c38de8`: plan, rounds until the spiral stop (its findings are section 21, all fixed), performance at `9a29acf7a` (none), completion at `50959429e` (1 P2 and 1 P3, fixed), reconciliation at `66e334782` (one P3, a wording fix) | scope: boot-code-quality, kernel-code-quality

- [x] A timed-out AP can still be executing the page scheduled for removal
  - P1, plan pass at `ea3843b60`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:328-329`
  - Recommendation: Define the event that proves a target can no longer fetch low instructions. Keep an outstanding attempt's low mapping in a private bootstrap root until the AP acknowledges from high code or is verifiably quiescent. Specify when its record and root can be reused on a later online attempt. Test a delay across CR0.PG and the BSP timeout.
  - Answered in the plan (second revision): the envelope lives in a per-attempt bootstrap root freed only by the high-code ack; a timed-out slot is quarantined. Superseded in the third revision: one bootstrap root per boot, never freed.
- [x] Converting the existing guard sites leaves heap-backed kernel stacks low
  - P1, plan pass at `ea3843b60`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:325-327`
  - Recommendation: Inventory stack producers by where they construct or publish RSP. Include all three heap-backed allocations, their rollback and free paths, and kthread_create's variable stack size. Exercise a kernel thread and a newly created user task through scheduling and teardown with their low aliases absent.
  - Answered in the plan (second revision): the allocator item inventories producers by RSP publication, the three `kmalloc` stacks included.
- [x] Guard installation can leave a writable translation on another CPU
  - P1, plan pass at `ea3843b60`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:322-325`
  - Recommendation: Require acknowledged invalidation of the affected aliases, including a previously cached huge-page translation, before publishing the stack to another CPU. Test by warming the translation on one CPU, installing the guard on another, and probing from the first.
  - Answered in the plan (second revision): guard install runs an acknowledged shootdown before the stack is published. Third revision: the guard is the HHDM leaf only, so a stack costs one slot and release restores one leaf.
- [x] Restoring only the direct-map leaf can return an unusable frame to PMM
  - P1, plan pass at `ea3843b60`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:322-323`
  - Recommendation: Record which aliases installation actually removed. Before PMM reuse, restore and verify every alias still required by the active mapping policy and retire its guard registration. Test reuse both before and after identity teardown so release cannot recreate a retired low mapping.
  - Answered in the plan (second revision): release restores exactly the recorded aliases, verifies them, then frees. Third revision: the guard is the HHDM leaf only, so a stack costs one slot and release restores one leaf.
- [x] Existing post-bring-up tests dereference the removed envelope
  - P1, plan pass at `ea3843b60`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:328-331`
  - Recommendation: Move these assertions to the reserved pages' HHDM addresses or capture the terminal records before teardown. Keep a separate page-table assertion that proves the low leaves are absent. Run the existing AP bring-up suite on both single-CPU and SMP boots.
  - Answered in the plan (second revision): the tests read the envelope through the HHDM and assert the kernel root has no envelope leaves.
- [x] The guard budget omits the second slot for task and thread stacks
  - P2, plan pass at `ea3843b60`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:324`
  - Recommendation: Use one capacity assertion covering CPU stacks, task and thread stacks, pending exec stacks, alias multiplicity, and the remaining fixed guards. Size the table to that bound or represent both aliases in one registration. Exercise the bound with identity mappings still present.
  - Answered in the plan (second revision): one entry holds both aliases and one assertion covers every stack and fixed guard. Third revision: the guard is the HHDM leaf only, so a stack costs one slot and release restores one leaf.

- [x] A late AP can load a successor’s bootstrap root
  - P1, plan pass at `6a3809a86`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:328-330`
  - Recommendation: Specify how the AP selects its immutable root by live APIC ID before loading CR3. Keep that binding and root valid on timeout. Test with two APs by stalling A before the CR3 read and resuming it after B acknowledges and releases its root.
  - Answered in the plan (third revision): one bootstrap root for the boot, never freed; a late AP loads a valid root and its revoked record parks it.
- [x] The BSP has no guaranteed mapping for the envelope
  - P1, plan pass at `6a3809a86`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:328-333`
  - Recommendation: Specify BSP access for initialization, launch, timeout and tests. Establish and verify a writable high alias for the owned envelope frames before the first record clear. Exercise a boot where those frames lack an ordinary usable-RAM HHDM leaf, including the single-CPU path.
  - Answered in the plan (third revision): the loader retains the envelope frames in the HHDM and `smp_init` verifies them before the first access.
- [x] A shootdown can refill a writable guard alias from a process root
  - P2, plan pass at `6a3809a86`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:325`
  - Recommendation: Specify how guard installation updates existing private identity mappings and serializes with process-root creation before invalidation. Verify both aliases under a process CR3 created before the huge-page split.
  - Answered in the plan (third revision): the guard is the HHDM leaf only; the identity alias is not a guard and section 5 retires it.
- [x] Freeing a stack can recreate a retired identity mapping
  - P2, plan pass at `6a3809a86`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:325-326`
  - Recommendation: Serialize release with teardown and restore only recorded aliases still required by the active mapping policy. Test a stack held across teardown, then free and reuse its guard frame. Verify that its HHDM alias works and its low alias stays absent.
  - Answered in the plan (third revision): release restores only the HHDM leaf; nothing restores an identity alias.

- [x] Claim the physical envelope before mapping or clearing it
  - P1, plan pass at `bd753e3ab`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:331`
  - Recommendation: Require the loader to claim both envelope pages before retaining their HHDM mappings. Specify a refusal path that performs no envelope access, and exercise it with an occupied frame.
  - Answered in the plan (fourth revision): the loader claims the frames with `AllocateAddress`; refused means no envelope access and a BSP-only boot.
- [x] Preserve a claimed AP's stack and TSS across timeout
  - P1, plan pass at `bd753e3ab`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:329-330`
  - Recommendation: Specify both revoke outcomes. On TAKEN, preserve the stack, TSS and IST allocations and use the existing READY/ABANDONED arbitration. Test a pause immediately after the successful claim, resume after timeout, and verify that the AP parks without publishing online. Mark the per-attempt root lifetime at line 345 as superseded.
  - Answered in the plan (fourth revision): both revoke outcomes specified; a lost revoke keeps the stack, TSS and IST and parks the AP through READY/ABANDONED.
- [x] Include task_create in the RSP producer inventory
  - P1, plan pass at `bd753e3ab`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:322-324`
  - Recommendation: Add task_create explicitly, including its initial interrupt frame, saved RSP, allocation rollback and teardown. Exercise a kernel task created through this entry point with its low stack alias absent.
  - Answered in the plan (fourth revision): `task_create` is in the inventory with its frame, saved RSP, rollback and teardown.

- [x] Check envelope ownership before the live tests read it
  - P1, plan pass at `8dc046001`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:332-337`
  - Recommendation: Gate both tests on verified envelope ownership before their first volatile load. On refusal, verify BSP-only membership and the kernel page-table state without dereferencing the envelope. Run both live tests with the claim refused and the HHDM leaf absent.
  - Answered in the plan (fifth revision): the live tests check the claim flag before any envelope load and check BSP-only membership on refusal.
- [x] A lost revoke still permits READY to win
  - P2, plan pass at `8dc046001`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:330-331`
  - Recommendation: Separate resource lifetime from publication. TAKEN always retains the stack, TSS and IST. A successful STARTING-to-ABANDONED transition parks the AP. If READY wins first, follow the existing online publication path. Exercise READY arriving between the final poll and arbitration alongside the already planned stalled-AP case.
  - Answered in the plan (fifth revision): resource lifetime is separate from publication: a lost revoke keeps the resources, and the arbitration publishes or parks.

- [x] The refusal test can pass with a low envelope mapping still present
  - P3, plan pass at `ad8c38de8`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:336-337`
  - Recommendation: Run the kernel-root page-table check on both claim outcomes. On refusal, verify BSP-only membership and walk the page tables for both low envelope addresses without reading either frame. Exercise that branch with the envelope HHDM leaves absent.
  - Answered in the plan (fifth revision, approved): the kernel-root walk runs on both claim outcomes and reads no frame.

- [x] [plan-delivery] The BSP reports an AP parked before the AP observes abandonment
  - P2, completion pass at `b16a3868c`, `src/kernel/smp/smp.c:1290-1293`
  - Recommendation: Have the AP publish a distinct marker inside the terminal abandonment branch immediately before halting. Require that marker for the parked diagnostic and the abandon-ap smoke verdict.
  - Answered: The AP publishes `0xD2A5` in its own park branch; the diagnostic and the leg require it.
- [x] [record] The checked refusal test promises the opposite mapping from the adopted policy
  - P2, completion pass at `b16a3868c`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:335-336`
  - Recommendation: Align the bootstrap-root item, refusal test description and review closure with Q128. State separately what happens to the low leaf on claim success and refusal, and retain the no-frame-access and BSP-only assertions.
  - Answered: The bootstrap-root and test items now state both outcomes as Q128 does.
- [x] [plan-delivery] The remote CPU never probes the installed guard
  - P3, completion pass at `b16a3868c`, `src/kernel/test/test_vmm.c:982-990`
  - Recommendation: Warm the future guard VA on a named remote CPU, install the guard through the production path, then use a recoverable access on that CPU to verify refusal. After uninstall, verify access succeeds at the same VA.
  - Answered: A remote recoverable read is refused at the guard inside the install's own round; red when the round names another page.
- [x] [plan-delivery] No smoke leg observes the promised double-fault guard label
  - P3, completion pass at `b16a3868c`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:341-343`
  - Recommendation: Wire an opt-in disposable guest boot that reaches the real double-fault handler through a guarded stack and requires the vector and expected guard label together in its panic output. Keep this checkpoint open until observed.
  - Answered: `crash_test=9` and the `stack-guard` leg: DOUBLE_FAULT with the guard's label.
- [x] [plan-delivery] Healthy AP serial output omits the promised POST16 evidence
  - P3, completion pass at `b16a3868c`, `src/kernel/smp/smp.c:1251-1256`
  - Recommendation: Include the AP's recorded POST16 stage in its BSP-emitted serial line. Check the expected stage and the RSP, GS_BASE and IST address ranges for each expected AP in smoke.
  - Answered: The line carries the stage; smoke checks it and every address range per AP.

- [x] [plan-delivery] A read-only envelope passes the BSP's pre-write check
  - P1, completion pass at `acd5ee2c7`, `src/kernel/smp/smp.c:118-122`
  - Recommendation: Check effective write permission through every paging level before publishing the envelope pointer or touching the frame. Cover a claimed, correctly translated, read-only envelope and verify that boot continues on the BSP with the records untouched.
  - Answered: The view is published only when a store through it would succeed, at every paging level; otherwise the BSP runs alone.
- [x] [plan-delivery] The per-CPU test accepts low IST2 and IST3 stacks
  - P3, completion pass at `acd5ee2c7`, `src/kernel/test/test_ap_bringup.c:193-198`
  - Recommendation: Assert that the last usable byte below every online CPU's IST1, IST2 and IST3 top lies in the HHDM. Check each published ring-0 entry stack against the same requirement.
  - Answered: Every IST stack and each CPU's ring-0 entry stack is checked against the direct map.
- [x] [record] The bootstrap-root and envelope lifetime claims omit setup failure
  - P3, completion pass at `acd5ee2c7`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:330-332`
  - Recommendation: State that the bootstrap root is retained once an AP can have loaded it. Distinguish successful preparation, failure to remove the low leaf, and loader refusal in both the mapping item and its test description.
  - Answered: The items say when the root is kept and what a failed setup does.
- [x] [record] The follow-up still describes a fixed boot hang as shipped
  - P3, completion pass at `acd5ee2c7`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:1288-1295`
  - Recommendation: Keep the original four findings as review history and update the current user-impact sentence to describe the two open timing items.
  - Answered: Section 21's impact line names the two open timing items.

- [x] The writable-page test can dereference a missing page directory after allocation failure
  - P1, reconciliation pass at `54bca45c2`, `src/kernel/test/test_vmm.c:1075-1089`
  - Recommendation: Branch on each map result before walking, release the data frame on setup failure, and validate each parent entry and HHDM pointer before dereferencing it. Exercise the failure path with page-table allocation refused.
  - Answered: A failed map frees the frame and skips; a page that mapped has every table the walk reads.
- [x] The ring-0 stack assertion can pass with a low live TSS.rsp0
  - P3, reconciliation pass at `54bca45c2`, `src/kernel/test/test_ap_bringup.c:213-214`
  - Recommendation: Read each online CPU's published TSS.rsp0 in a stable CPU-local snapshot and check that its last usable byte is in the HHDM. Retain the bootstrap-stack assertion if both guarantees are intended.
  - Answered: The test also reads each online CPU's live TSS rsp0 (`gdt_get_cpu_rsp0`).
- [x] The lifetime record still conflates a loader claim with successful preparation
  - P3, reconciliation pass at `54bca45c2`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:330-332`
  - Recommendation: Condition low-leaf removal on successful preparation. State that failure before root allocation leaves no root to release, and that later disablement before the first SIPI releases an allocated root.
  - Answered: The item now separates a usable envelope, a refused one and a failed setup.

- [x] The lifetime record still promises cleanup when no AP can be prepared
  - P3, reconciliation pass at `213413b0b`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:332`
  - Recommendation: Tie the cleanup statement to the global disable path at src/kernel/smp/smp.c:750-757. Record separately that per-AP preparation failures skip individual slots and can leave the root retained even when no SIPI was sent.
  - Answered: The item ties the cleanup to `smp_disable_aps` and says a skipped CPU keeps the root.

- [x] [plan-delivery] The remote TLB test can fail on a valid stack placement
  - P2, completion pass at `50959429e`, `src/kernel/test/test_vmm.c:859-866`
  - Recommendation: Split the mapping containing `va` before capturing its leaf flags and warming the remote translation. Handle setup failure before installing the probe, and verify the test with the guard and usable page on opposite sides of a 2 MiB boundary.
  - Answered: the test splits the page's own mapping first; on a page that starts a huge mapping it failed without the split and passes with it.
- [x] [record] Section 4 lacks its per-section hardware sign-off item
  - P3, completion pass at `50959429e`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:344-346`
  - Recommendation: Add a section 4 checkbox to the existing bare-metal queue naming the per-AP POST16 and high-address evidence to capture. Keep the hardware run deferred under the roadmap policy.
  - Answered: `overnight-todo.md` carries the section 4 check with the codes and lines to look for.

- [x] The hardware checklist asks for POST stages a serial console cannot show
  - P3, reconciliation pass at `66e334782`, `overnight-todo.md:61`
  - Recommendation: Require one `AP N high: POST16 0xd2a4` serial line per expected AP, the BSP and AP high addresses, and the matching online count. If direct observation of the earlier stages is required, specify port-0x80 capture and the byte values A1, A2 and A3.
  - Answered: the check in `overnight-todo.md` names the serial line each AP prints (stage 0xd2a4) and the online count.

---

## 5. Bootloader / `boot_info` / Framebuffer High Handoff

The kernel runs high but still reads memory, the framebuffer and firmware tables through the loader's low identity map. This section moves every reader off that map and then removes it.

> **Design (2026-12-10):**
>
> - `boot_info` keeps its fields PHYSICAL and its layout unchanged, so there is no version bump: the handoff pointer is read once in Phase 0, before the teardown, and the copy lives in `.bss`. A consumer translates at the point of use.
> - Kernel RAM buffers: every cast of a PMM address to a pointer becomes `mm_phys_to_hhdm()`, every free converts back, the heap and its guard live at the direct-map address (`vmm_install_stack_guard()` form), and devices keep getting addresses from `mm_virt_to_dma()` or the physical base.
> - MMIO: the bump window moves from 9-10 GiB in slot 0 to `MM_MMIO_BASE`, its top-level entry is created at `vmm_init()` so every later process root shares it, and VirtIO BARs and the MSI-X table use it. The framebuffer is mapped write-combining there once, in Phase 0 before the teardown, and every writer (post display, VPD, splash, halt and panic screens, `fb_init`) takes that one address.
> - Firmware tables: `firmware_phys_view()` uses the direct-map alias whenever one exists, at any address; a range the firmware map proves but the direct map lacks gets a read-only, no-execute mapping in the MMIO window. The identity route exists only before the teardown.
> - UEFI runtime calls run on their own root: the kernel's upper half plus the `rt_mmap` regions at the addresses SetVirtualAddressMap was given. The calling thread records the attached root, so a context switch inside a call restores it. The runtime table's function pointers are copied into kernel memory at init, so no kernel code reads firmware memory outside a call.
> - Teardown: `vmm_retire_identity_map()` runs on the boot processor at the end of Phase 0 memory bring-up. It clears every identity leaf below 4 GiB except the 2 MiB user image window, which section 6 replaces together with `vmm_create_user_pml4()`, leaves the page tables a split allocated unlinked (the loader owns some and nothing records which), and reloads CR3. POST16 codes mark entry and exit. The AP envelope left the kernel root in section 4, so nothing is kept for it.
> - Two users of "physical is virtual" become real mappings: `NtAllocateVirtualMemory` with no base gets a low user range, and the KUSD page is mapped on demand. `vmm_promote_to_1g()` has nothing left to promote and is removed.

- [x] Audit every `boot_info` pointer (memory map, ACPI tables, framebuffer base, command line, seed, event log, UKI sections): each reader translates it, none casts it.
- [x] The framebuffer is mapped write-combining in the high MMIO window before the teardown, and every pixel writer uses that mapping.
- [x] The MMIO window moves to `MM_MMIO_BASE`; VirtIO BARs and MSI-X tables use it.
- [x] The kernel heap is used at its direct-map address, with its guard there; DMA users go through `mm_virt_to_dma()`.
- [x] Every remaining raw physical pointer in `src/kernel` and `src/desktop` uses the direct map, starting with `src/kernel/env.c:309`.
  - -> XREF: this file §16 (item: "Decided: it DID block the charter, and is routed through the HHDM")
- [x] UEFI runtime calls run on their own page table, so they need no low identity map.
  - -> XREF: `D01 T03 §26` (item: "Runtime calls switch to a dedicated page table"), which keeps the above-4 GiB and uncapped-map work
- [x] `vmm_retire_identity_map()` removes the low identity map, with `POST16` entry and exit codes.
- [x] Tests after the teardown: no leaf below 4 GiB outside its named owners, none with User set but theirs, `kmalloc` in the direct map, MMIO in its window, a runtime call still answers.
- [x] Record the high-half handoff in the boot protocol schema changelog (`D01 T01 §8`).
- [x] Commit: `"boot: boot_info + framebuffer handoff translated for higher-half kernel"`

**Test checkpoint:** the desktop renders through the high MMIO window, ACPI tables parse, NVRAM still answers and the clock reads the CMOS, the identity map is gone except the user image window, and the `boot-info-manifest` gate passes. Test on: QEMU KVM + TCG, the boot matrix; **bare metal** (real GOP framebuffer, deferred human sign-off).

> **Test runner:** `bash scripts/test.sh SUITE=mm` (`HigherHalf: identity map gone`, `HigherHalf: firmware root survives a switch`), `bash scripts/test-dma-proof.sh`, `bash scripts/test-smoke-matrix.sh`

- [x] The first read after Phase 0 still uses physical address 0x80000
  - P1, plan pass at `3523b2fcc`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:501-506`
  - Recommendation: Establish a writable high view of the claimed evidence page before teardown and use it for restore, publish, revoke and consume. Honor the loader's failed-claim path. Translate the validated seed span before canary_init reads it. Exercise a cold boot, a two-boot crash recovery and the seed fallback.
  - Fixed: the evidence page is mapped high before the teardown, and the seed is read through the direct map; the matrix crash legs recover a record across two boots.
- [x] Early runtime calls have neither a scheduled thread nor an allocated runtime root
  - P1, plan pass at `3523b2fcc`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:505-506`
  - Recommendation: Keep early calls on the bootstrap map until the firmware root is ready. Provide a BSP save/switch/restore path until threads exist. For scheduled calls, synchronize attachment and CR3 changes and use the same effective-root selection in both switch paths. Preserve the existing thread-independent panic_machine_reset() at panic.c:511, which uses port reset and triple fault. Exercise early POST persistence and a forced switch inside a runtime-call fixture.
  - Fixed: calls stay on the loader map until the firmware root exists; then the thread records that root and both switch paths load it (`test_hh_firmware_root_survives_a_switch`, whose control fails without the record).
- [x] Runtime table validation writes through a view the design makes read-only
  - P1, plan pass at `3523b2fcc`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:504-505`
  - Recommendation: Verify the CRC over the validated header extent with the CRC field logically zero, or zero it in a bounded kernel copy. Keep the firmware page read-only and snapshot callable targets after the existing post-SetVirtualAddressMap validation.
  - Fixed: the CRC runs over a copy with the field zeroed, and the callable table is a kernel copy.
- [x] Phase 1 applies firmware memory protections to the retired root
  - P1, plan pass at `3523b2fcc`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:504-506`
  - Recommendation: Make the firmware root the explicit target of MAT enforcement before AP startup. Preserve the existing range-ownership checks and verify effective code, data and runtime-MMIO attributes by walking that root.
  - Fixed: `uefi_runtime_enforce_wx()` restricts the firmware root.
- [x] xHCI recreates low mappings after teardown
  - P2, plan pass at `3523b2fcc`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:502-503`
  - Recommendation: Remove the xHCI identity-mapping helpers for DMA RAM. Use the RAM alias for CPU access, physical addresses in controller descriptors and the UC MMIO window for registers. Repeat the low-leaf inspection after controller initialization and USB device enumeration.
  - Fixed: the helpers are gone; `scripts/test-dma-proof.sh` runs `test_hh_identity_map_gone` after a USB disk is enumerated.
- [x] Early display users run before the proposed framebuffer mapping can exist
  - P2, plan pass at `3523b2fcc`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:503`
  - Recommendation: Specify who supplies the display view before VMM and PAT are ready. Preserve the validated early display path until a successful handover, or establish the high mapping in the loader. Switch readers and writers together, including the refusal digest, and verify an early halt as well as desktop rendering.
  - Fixed: `fb_vram_view()` serves the loader's map until `fb_vram_map()` maps the surface high, readers and writers alike.
- [x] NT allocations were shared by every process
  - P1, round and performance passes at `2f29b427d`
  - Fixed: private pages in the caller's own root (`src/kernel/mm/user_vm.c`), reserve and commit kept apart, all or nothing; `test_user_vm.c`. The fixed-base, race, prefix and reserve-only findings close with it.
- [x] Crash evidence was written to a page the loader had not claimed
  - P1, round and performance passes at `2f29b427d`
  - Fixed: `BOOT_CAP_PANIC_PAGE` gates it; without it no record is read or kept.
- [x] VPD kept the retired framebuffer address
  - P1, round and performance passes at `2f29b427d`
  - Fixed: after `fb_vram_map()` the view is the mapping or nothing, and VPD starts late on a surface above 4 GiB.
- [x] VirtIO trusted the BAR layout and capability list
  - P1, round and performance passes at `2f29b427d`
  - Fixed: both are bounded and checked against the sized BAR; `test_virtio_untrusted_layout`.
- [x] Runtime read-only and guard pages stayed writable
  - P1, round and performance passes at `2f29b427d`
  - Fixed: `uefi_mat_leaf_change()` enforces data and code; guard pages are filed in the UEFI memory attributes section.
- [x] Firmware tables above 4 GiB lost their fallback
  - P2, round and performance passes at `2f29b427d`
  - Fixed: a proven extent is mapped on demand (`FW_VIEW_MAPPED`).
- [x] The physical-view table was full at 64
  - P2, round and performance passes at `2f29b427d`
  - Fixed: it grows by frames and takes its slot before it maps.
- [x] Phase 0 mapped a second framebuffer page
  - P2, round and performance passes at `2f29b427d`
  - Fixed: one surface is mapped; page flipping is removed and belongs to the Bochs display module section.
- [x] Teardown test, KUSD frame leak, event-log lookups
  - P3, round and performance passes at `2f29b427d`
  - Fixed: fixed.
- [x] A copy for ring 3 could reach kernel-only low pages
  - P1, round and performance passes at `d0c78b8fa`
  - Fixed: `vmm_user_range_ok()` gates `ProbeForRead` and `copy_*_user`, and a process root maps nothing past the image; `test_hh_user_copies_need_a_user_page`.
- [x] A reserve with commit was visible half done
  - P1, round and performance passes at `d0c78b8fa`
  - Fixed: one hold of the process's lock finds, checks and publishes; `test_uvm_placement`.
- [x] Exec went on after a release no CPU confirmed
  - P1, round and performance passes at `d0c78b8fa`
  - Fixed: `user_vm_release_all()` reports it, exec ends the process, and the frames are never freed.
- [x] The memory attributes table could guard a runtime service
  - P1, round and performance passes at `d0c78b8fa`
  - Fixed: guard entries are not enforced (as before this section).
- [x] Page flipping trusted another adapter's memory size
  - P1, round and performance passes at `d0c78b8fa`
  - Fixed: page flipping is removed.
- [x] Block shutdown freed rings a device could still write
  - P1, round and performance passes at `d0c78b8fa`
  - Fixed: shutdown holds the gate, flushes first, stops the DMA and frees the rings only once it is off (`virtio_pci_stop()`).
- [x] VirtIO notify blocks, 4 GiB BARs and 4-byte notifies
  - P2, round and performance passes at `d0c78b8fa`
  - Fixed: the block is mapped a page at a time, sizes follow the BAR width, and the width is checked before a queue is enabled. `test_storage.c`.
- [x] Physical views ran out of slots and changed address
  - P2, round and performance passes at `d0c78b8fa`
  - Fixed: a hash of views that never move; `test_hh_phys_views_are_kept`.
- [x] `MEM_TOP_DOWN`, `ZeroBits` and `AllocationProtect`
  - P2, round and performance passes at `d0c78b8fa`
  - Fixed: filed in the NT virtual memory sections (`03-memory-concurrency/TODO-01`); the calls take the two as hints.
- [x] One lock, a scan from the base and a per-page query
  - P2, round and performance passes at `d0c78b8fa`
  - Fixed: one lock and one sorted list of allocations per process; MSI-X is read from the capability snapshot.
- [x] The identity-map test skipped the image window
  - P3, round and performance passes at `d0c78b8fa`
  - Fixed: each leaf there must be kernel-only at its own frame, with a negative control.

- [x] A VM waiter can sleep forever after the owner unlocks
  - Fixed in `src/kernel/sched/mutex.c`: the mutex's guard makes finding it taken, queueing and blocking one step (03-memory-concurrency TODO-06 section 15 keeps the other primitives).
  - P1, plan pass at `50e19c920`, `src/kernel/sched/mutex.c:73-104`
  - Recommendation: Serialize the lock predicate, waiter registration and transition to BLOCKED with the unlock and wake path. Add a deterministic regression that forces the owner to release during waiter registration and verifies both VM operations finish.
- [x] A failed physical view permanently consumes its MMIO extent
  - Rejected: the window is 512 GiB (`MMIO_VA_LIMIT`) and one view at most 256 MiB, so it takes over 2,000 failures to fill it.
  - P2, plan pass at `50e19c920`, `src/kernel/mm/vmm.c:2796-2807`
  - Recommendation: Return unpublished extents to the MMIO allocator after rollback is safe, including extents discarded by duplicate physical views. Use the existing mapping fault injector to verify a failed map followed by a retry consumes only one extent.

- [x] A terminated waiter can consume the only wake for a live fork
  - Fixed: `mutex_unlock` drops a queued thread that is not blocked and wakes the next.
  - P1, plan pass at `5599f33a8`, `src/kernel/sched/mutex.c:153-186`
  - Recommendation: Make wake selection continue until one blocked waiter actually transitions to READY or the queue is empty. Add a deterministic test with two queued waiters that terminates the selected waiter before unlock and verifies the survivor acquires without a third caller.
- [x] A failed commit keeps newly allocated page tables until root destruction
  - Fixed: `vm_commit_held` takes every frame, the page tables' too, before anything changes.
  - P2, plan pass at `5599f33a8`, `src/kernel/mm/user_vm.c:347-364`
  - Recommendation: Stage the newly required table frames and backing frames before publishing either. Extend the allocation-failure test across a page-directory boundary and verify that the PMM frame count recovers before destroying the root.
- [x] An overlapping MMIO allocation makes rollback lose the earlier extent
  - Rejected: the window is 512 GiB (`MMIO_VA_LIMIT`) and one view at most 256 MiB, so it takes over 2,000 failed mappings to fill it.
  - P2, plan pass at `5599f33a8`, `src/kernel/mm/vmm.c:2759-2768`
  - Recommendation: Return acknowledged, unpublished extents to a reusable free-range allocator even when a newer reservation exists. Test rollback of A while B remains mapped, then verify that a subsequent allocation reuses A and preserves B.

- [x] Failed allocation copyout can free a replacement allocation
  - Fixed: the rollback is gone; as on Windows the memory stays when the result cannot be written back.
  - P1, plan pass at `79c49eaeb`, `src/kernel/nt/nt_memory.c:174-183`
  - Recommendation: Keep reservation, result copyout, and any rollback under one VM hold using helpers that operate with the mutex already held. Verify that a copyout failure cannot expose the temporary reservation to fork or release a replacement at the same base.
- [x] Terminating the selected waiter can still strand a fork
  - Fixed: `mutex_unlock` wakes every queued waiter and empties the queue.
  - P1, plan pass at `79c49eaeb`, `src/kernel/sched/mutex.c:173-186`
  - Recommendation: Wake all queued waiters under the guard and let them retry acquisition, or make termination transfer the wake to another waiter. Cover termination after selection and before reacquisition, with no third caller needed for progress.
- [x] The rollback regression queries a different address from the failed reservation
  - Fixed: the test asks for the failed range itself.
  - P3, plan pass at `c759468c6`, `src/kernel/test/test_user_vm.c:183-191`
  - Recommendation: After the injected failure, reserve the same 24 pages at big again and require success. That checks the full failed extent for a leftover reservation.

- [x] [plan-delivery, record] The previous v26 loader now fails capability negotiation
  - Fixed: `PANIC_PAGE` may be unclassified, and the kernel then leaves the page alone (`test_boot_caps.c`).
  - P1, completion pass at `74bca44da`, `include/kernel/boot_info.h:1200-1201`
  - Recommendation: Make an absent PANIC_PAGE classification mean that the kernel leaves the page alone while preserving existing mandatory classifications. Verify negotiation with the previous loader’s actual masks and document the optional capability.
- [x] [plan-delivery] Seed and authorization payloads can be wiped through a read-only alias
  - Fixed: the reservation pass declines a payload in firmware runtime memory, so no consumer is given one (`test_boot_reserved.c`).
  - P1, completion pass at `74bca44da`, `src/kernel/mm/vmm.c:2974-2980`
  - Recommendation: Require writable, payload-owned backing across the whole span before admitting a payload that must be wiped. Keep read-only consumers on a read-only contract and test both wipe paths with a read-only firmware descriptor.
- [x] [plan-delivery] MMIO accepts physical addresses wider than the running CPU supports
  - Fixed: `mmio_map_range()` checks the width for every caller (`test_vmm_map_mmio_reject`).
  - P1, completion pass at `74bca44da`, `src/kernel/mm/vmm.c:2773-2780`
  - Recommendation: Apply the CPU physical-width check to the entire rounded extent in the common MMIO mapper, before reserving virtual space. Cover narrower physical widths in the existing MMIO rejection tests.
- [x] [plan-delivery] The TPM event-log fallback maps an unproven physical range
  - Fixed: the fallback is removed. The loader copies the log into its own memory, so one outside the direct map is refused.
  - P2, completion pass at `74bca44da`, `src/kernel/tpm.c:426-435`
  - Recommendation: Validate the complete log against eligible handoff memory before reserving or mapping it. Use the same validated extent for parsing, replay and export, and cover a range that crosses from valid backing into a hole.
- [x] A TPM log the loader calls degraded was looked up page by page
  - Fixed: it is not read, as it was not reserved (`test_tpm_evlog_bytes`).
  - P2, performance pass at `772026d56`, `src/kernel/tpm.c`
- [x] [plan-delivery, record] Teardown omits the promised reclamation of split page tables
  - Decided: they stay. The loader owns some and nothing records which; at most a few pages once per boot. The design above says so.
  - P3, completion pass at `74bca44da`, `src/kernel/mm/vmm.c:2988-2993`
  - Recommendation: Track kernel-owned low split tables and reclaim them after unlink and flush, or record an explicit scope decision retaining them and correct the section’s design claim.
- [x] [plan-delivery, record] The checked test item promises stronger assertions than the suite makes
  - Fixed: the heap, the device window, each low page owner and a firmware call are asserted.
  - P3, completion pass at `74bca44da`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:520-526`
  - Recommendation: Assert both returned address ranges, check low leaves against the actual owner addresses and cover the PEB-to-KUSD gap. Verify a firmware clock response in the bounded QEMU test, keeping production boot’s CMOS policy intact.

- [x] A seed descriptor can still wipe ACPI NVS
  - Fixed: a payload in any memory the firmware owns is declined, ACPI included.
  - P1, reconciliation pass at `9c322b30f`, `src/kernel/mm/boot_reserved.c:258-265`
  - Recommendation: Give wipeable payloads a backing check tied to their producer's allocation contract. Reject ACPI-owned spans before pinning and test that both seed and authorization consumers leave such spans untouched.
- [x] An unavailable CPU width disables the MMIO limit
  - Fixed: 36 bits when the CPU does not say (`vmm_phys_limit`).
  - P1, reconciliation pass at `9c322b30f`, `src/kernel/mm/vmm.c:2779-2784`
  - Recommendation: Resolve an effective physical width when the leaf is unavailable, using the architectural fallback or a conservative supported limit. Apply it unconditionally and test the missing-leaf case.
- [x] Phase 0 still accepts an unproven low TPM log address
  - Fixed: every reader checks the log against the boot memory map first.
  - P2, reconciliation pass at `9c322b30f`, `src/kernel/tpm.c:429-434`
  - Recommendation: Validate the complete log span against eligible loader-copy backing before the first parse. Share that decision with reservation and later readers. Exercise a boundary-crossing span while the identity map is live.
- [x] A valid native TPM log above 4 GiB loses its boot measurements
  - Fixed: the loader places its copy below 4 GiB.
  - P2, reconciliation pass at `9c322b30f`, `src/boot/uefi/bootx64.c:13040-13043`
  - Recommendation: Allocate the copy below the early reader's ceiling, as the loader already does for other early payloads, or move parsing to a phase with a validated high mapping.
- [x] The loader treats a device descriptor as readable TPM log backing
  - Not changed by section 5: filed in `01-boot-platform/TODO-13` §36 (item: "The loader's read of the firmware's log stops at memory that is not RAM").
  - P2, reconciliation pass at `9c322b30f`, `src/boot/uefi/bootx64.c:12886-12891`
  - Recommendation: Require readable firmware RAM for the source span before parsing any record, and degrade the capability when the source names MMIO or unusable memory.
- [x] Negotiation accepts a required but absent PANIC_PAGE
  - Fixed: only an optional one may be unclassified.
  - P2, reconciliation pass at `9c322b30f`, `src/kernel/main/boot_caps.c:151-153`
  - Recommendation: Allow PANIC_PAGE to be unclassified only when it is optional. Test the previous loader's mask and a required-only PANIC_PAGE handoff as separate cases.
- [x] The firmware-response test skips runtime-call failures
  - Fixed: a failure fails, and the answer is compared with what the loader read.
  - P3, reconciliation pass at `9c322b30f`, `src/kernel/test/test_highhalf.c:493-504`
  - Recommendation: On the bounded firmware fixture with known BootCurrent and GetVariable support, require the runtime root, successful status, and the expected option value. Reserve skips for independently established absence.
- [x] The low-leaf assertion explicitly accepts an unowned page
  - Fixed: the bound is the last thread TEB, with a control below it.
  - P3, reconciliation pass at `9c322b30f`, `src/kernel/test/test_highhalf.c:316-320`
  - Recommendation: Derive the lower bound from the allocator's TEB base and THREAD_MAX. Use tid 15 for the positive control and the immediately lower page for a rejection control.

- [x] The TPM parser can read reserved or overlapping device memory before handoff
  - The type check this section added is removed; filed in `01-boot-platform/TODO-13` §36.
  - P1, reconciliation pass at `2b2c5bf5f`, `src/boot/uefi/bootx64.c:12886-12894`
- [x] The firmware-response test skips a failure to build the runtime root
  - Filed in section 22.
  - P3, reconciliation pass at `2b2c5bf5f`, `src/kernel/test/test_highhalf.c:494-505`
  - Recommendation: Establish expected runtime-variable support from the fixture independently of kernel runtime initialization. For that fixture, require availability, a root, a successful call, and the expected BootCurrent value.
- [x] The TPM reader test still passes if the Phase 0 backing check is removed
  - Filed in section 22.
  - P3, reconciliation pass at `2b2c5bf5f`, `src/kernel/test/test_tpm_event_log.c:216-231`
  - Recommendation: Exercise the reader while identity translation is live with a low span that begins in loader RAM and ends outside eligible backing. Assert rejection before any parse or dereference.

> **Verified:** 2026-12-10 | commit `3932028b9` | all items [x] | build OK | smoke PASS (TCG and KVM boot matrix, 50/50 legs, 737 s); suite 41180 kernel + 17 user-mode PASS
> **Quality reviewed:** 2026-12-10 | Astra: rounds to `a56ea7fdb`, where the spiral stop filed the rest in [§22](#22-review-follow-up-bootloader--boot_info--framebuffer-high-handoff); at `3932028b9` performance none, reconciliation complete | every P1 and P2 of this section fixed, or declined with its reason in the items above | limits: the TPM log paths ran only in unit tests (no `swtpm` on the host), and bare metal is the deferred sign-off

---

## 6. Per-Process PML4: Kernel High Shared, User Low Private

Layer the high-half kernel onto the existing per-process page tables: every process PML4 shares the kernel's upper-half entries and owns a private lower half.

- [x] On PML4 creation (`TODO-10 §8` path), copy/alias the kernel's upper-half PML4 entries into every new process PML4 (shared, supervisor-only).
  - `vmm_create_user_pml4()` makes one frame: lower half empty, upper half copied from the kernel's root without the User bit.
- [x] Prepopulate + permanently own the kernel upper-half hierarchy so a later kernel mapping never needs a NEW top-level entry propagated into live PML4s; otherwise implement synchronized propagation to every process PML4
  - The kernel's windows come with the loader's root and `vmm_init()` adds the device window's entry; `vmm_map_page()` refuses a kernel address whose entry is missing.
- [x] Pin shared-frame ownership: process PML4 teardown must never free kernel upper-half tables; require a cross-CPU TLB-shootdown test for a kernel mapping added after processes exist
  - `vmm_destroy_user_pml4()` walks the lower half alone. The shootdown proof is the stack guard tests, primed on another CPU; `test_highhalf.c` sees a later kernel mapping and guard through an existing root.
- [x] User mappings go in the lower half only; remove the assumption that user pages live just above the kernel.
  - `vmm_map_user_leaf()` refuses `MM_USER_END` and above. The kernel root holds no process's page, the shared-data page included; what stays is its supervisor alias of the image window, until section 7.
- [x] Ensure kernel upper-half entries are marked supervisor (no User bit) -- this is the clean split that unblocks SMEP/SMAP and KPTI.
- [x] Verify TLB/CR3 switch semantics: switching to a user process keeps the kernel mapped (high half) while swapping the lower half.
- [x] `test_highhalf.c` (shipped in §3): a fresh process PML4 shares the kernel upper-half entries and has an empty lower half
- [x] Fork works from any thread: `task_fork` copies the calling thread's stack at its own address (refused from a secondary thread since §4)
  - The child is a copy of every page the parent owns, so the calling thread's stack and TEB stay where they were; a new thread takes the first free addresses. No ring-3 call makes a second thread yet, so a program cannot drive it until `02-kernel-core/TODO-12-native-api-ssdt.md` section 7.

- [x] Commit: `"mm: per-process PML4 -- kernel high-half shared, user low-half private"`

> **Test runner:** `scripts/debug/kernel/run-mm-tests.bat` (HigherHalf and VMM suites), `run-ob-tests.bat`, `run-exec-tests.bat`; `test_loader_pe.exe` in the user-mode run.

**Test checkpoint:** `cmd.exe` and a second user process run in separate PML4s, each with a private lower half and the shared kernel high half; a user pointer in process A is not valid in process B. Test on: QEMU WHPX + TCG; **bare metal**.

> [!NOTE]
> **Unblocks:** with the kernel high (supervisor-only) and user low (user-only), the whole Meltdown/ret2user isolation stack becomes implementable. This section is its structural prerequisite.
> → XREF: `02-kernel-core/TODO-10-kernel-security-hardening.md` -- the LIVE owner, whose sections are Deferred-stamped on this TODO: §2 (item: "Commit: `kernel/security: CR4 SMEP/SMAP live, IDT clac/SMAP entry path`"), §6 (item: "Commit: `\"kernel/security: KPTI dual page tables, user_cr3 allocation, Meltdown isolation active\"`"), §7 (item: "Commit: `\"kernel/security: PCID TLB tagging, NOFLUSH CR3 writes, INVPCID for targeted flush\"`"), §14 (item: "Commit: `\"kernel/security: KASLR: bootloader RDRAND slide, ELF relocation, kaslr_slide in boot_info\"`").
> → XREF: `03-memory-concurrency/TODO-02-memory-security.md §3/§4/§6` -- superseded: `02-kernel-core/TODO-10-kernel-security-hardening.md` is the sole owner of SMEP/SMAP, KPTI and KASLR (resolved 2026-07-16).

- [x] Check mapping failures before writing through a new user VA
  - P1, plan pass at `a444420b9`, `src/kernel/sched/task.c:3325-3339`
  - Recommendation: Check each installation, transfer frame ownership only on success, and free unattached frames on failure. Initialize through the HHDM or after every required mapping succeeds. Inject a page-table allocation failure after the data frames have been allocated and verify both the exec failure contract and the frame count.
  - Done: `exec` makes the new root and its image window before its commit point, and the PEB, TEB, TLS and stack maps are checked; a refused map gives its frame back.
- [x] A secondary-thread fork occupies the child's next thread slot addresses
  - P2, plan pass at `a444420b9`, `src/kernel/sched/task.c:5800-5818`
  - Recommendation: Track stack and TEB reservations independently of logical thread IDs. Preserve the caller's live addresses, omit or explicitly reserve other inherited thread ranges, and allocate each new thread a free range. Have a child forked from thread 1 create and run a same-sized thread while checking both stacks and TEBs.
  - Done: TEBs and user stacks take the first free range, clear of the TLS expansion pages.
- [x] Retire section-view records and pins when replacing a root
  - P2, plan pass at `a444420b9`, `src/kernel/ob/ob_section.c:564-600`
  - Recommendation: Associate each view with its owning address space and run down that space's records at exec and exit. Detach records under the section lock, release the lock before VMM work, and drop each view pin exactly once. Test exec with a live view, reuse its VA, and verify the new mapping and both objects' reference counts.
  - Done: `ObRundownSectionViews()` at exec and exit; `test_ob.c` maps, runs down and reuses the address. Views inherited by a fork: `03-memory-concurrency/TODO-05-advanced-virtual-memory.md` section 1.
- [x] Scope module registration and unwind lookup to the address space
  - P2, plan pass at `a444420b9`, `src/kernel/exec.c:491-521`
  - Recommendation: Carry the owning root through user-module registration, lookup and removal, including unwind consumers. Keep a shared namespace for kernel modules. Test two different PEs with the same base and different .pdata, then unload either one and repeat lookup in the survivor.
  - Done: modules, PE images and unwind lookup are keyed by root; `test_exec.c` loads two images at one base in two roots, and a fork of one.
- [x] Reset task TLS allocation state at exec commit
  - P2, plan pass at `a444420b9`, `src/kernel/sched/task.c:5468-5486`
  - Recommendation: Reset the task's TLS bitmaps, expansion flag and saved addresses under tls_lock when the new image commits. Preserve them on precommit failure. Exercise expansion-slot allocation and a value round trip before and after exec.
  - Done in `exec_switch_root()`, under `tls_lock`. No ring-3 call allocates a TLS slot yet (`12-user-platform-sdk/TODO-04-ntdll-user-runtime.md` section 6); `test_loader_pe.exe` proves an exec starts with fresh data and environment.
- [x] Exercise shootdown through the production mapping operation
  - P3, plan pass at `a444420b9`, `src/kernel/mm/vmm.c:450-462`
  - Recommendation: Specify which production operation owns invalidation and frame release for shared kernel mappings. Prime a translation on an AP, revoke or replace it through that operation, and verify the AP observes the change without a test-side flush. Exercise an acknowledgement timeout and verify the displaced frame stays reserved. Perform the shootdown outside contended spinlocks.
  - Done by the existing tests of `vmm_install_stack_guard()`: primed on another CPU, and a refused flush keeps the frame.
- [x] Review round 1 at `754b83442` (4 P1, 4 P2, 3 P3)
  - Fixed: a program's page fault ends that program, not the machine; `exec` copies its path from user memory; a read-only section maps read-only; a view is unmapped by address after its handle closes; a failed map gives back its addresses; views run down in the root they were mapped in.
  - rejected then, fixed after the completion pass: `exec` commits before loading the image.
  - rejected: a refused exec leaves the new environment, because the transactional commit is the open follow-up of `02-kernel-core/TODO-22-environment-variables.md` section 4.
  - rejected: fork copies with interrupts off, because copy-on-write fork owns it (`03-memory-concurrency/TODO-05-advanced-virtual-memory.md` section 1).
  - rejected: dynamic unwind tables have one namespace, because only kernel tests register any.
  - rejected: replacing a shared kernel mapping flushes one CPU, because nothing replaces one outside the stack guards, which flush every CPU.
- [x] Review round 2 at `32a189a94` (3 P1, 3 P2, 1 P3)
  - Fixed: a view has the whole protection of its section, and none for no access; `exec` takes a path anywhere in the program, a PE's own image included; any address in a view unmaps it.
  - rejected: raw user pointers in `NtMapViewOfSection`, `SYS_PIPE` and `SYS_SHMEM_CREATE`, because the audit of every handler owns them (`03-memory-concurrency/TODO-02-memory-security.md` section 4).
  - rejected: `NtAreMappedFilesTheSame` after the handle closes, because `03-memory-concurrency/TODO-05-advanced-virtual-memory.md` section 5 owns it.
  - rejected: the wild path test proves nothing, because without the copy's check the kernel itself faults and the machine halts.
- [x] Review round 3 at `118e78461` (2 P1, 2 P2, 1 P3)
  - Fixed: `NtCreateSection` refuses a protection no view can have (no access, execute-only, the two copy-on-write ones); an EIF's module name is read while its storage lives; the PE test's argument tables are in its image.
  - rejected: a failed fork or exec loses a stack whose guard cannot be put back, because that takes no memory and a processor that stops answering at once, and what it loses is one stack's frames, which nothing then reuses; section 25 owns it.
- [x] Performance pass at `d5ce956d2` (8 P2, 1 P3)
  - Fixed: a process that mapped no section walks no section list; a dead process's views are not unmapped page by page; a new page flushes nothing; `fork` skips the managed memory its own copier copies, and copies its records first.
  - rejected: a section maps its pages with interrupts off, and a process's views are found on the list of every section, because `03-memory-concurrency/TODO-05-advanced-virtual-memory.md` section 5 owns both.
  - rejected: a missing page table is made under the VMM's lock, because `03-memory-concurrency/TODO-05-advanced-virtual-memory.md` section 1 owns it.
  - rejected: a PE gets the whole image window, because its stack grows down it: with 4 pages a PE that uses more faults.
  - rejected: module records move one at a time, because the table holds 64.
- [x] A read-only section requested from ring 3 is created writable
  - P1, plan pass at `8ef00fc44`: ring 3's fifth argument never reaches the handler.
  - Filed in `02-kernel-core/TODO-12-native-api-ssdt.md` section 3 (item: "Extend INT 0x2E + SYSCALL entry to read stack arguments 5-6+"), for every call; `todo/focus-plan.md` has its place in the order.
- [x] Review round 4 at `4eb1a2dd8` (2 P1, 3 P3)
  - Fixed: a PE has its stack's room again; a test that runs out of memory ends; `fork` refuses a swapped page of managed memory.
  - rejected: the PE test does not read the argument it passes, because `test_process.exe` does.
- [x] Review round 5 at `3e612d70c` (3 P2)
  - Fixed: a PE's TEB gives the stack bounds it has; the two section tests survive running out of memory and another thread's allocation.
- [x] Review round 6 at `399fea453` (1 P1, 1 P2, 1 P3)
  - Fixed: a PE whose arguments fill the frame enters with its stack aligned; the section tests end where their memory does.
- [x] Review round 7 at `5fd9d5b0f` (1 P2, 2 P3)
  - Fixed, all three in tests: the rundown test counts live sections and asks nothing of the frame allocator; a view with no leaf fails; the PE's full frame is one attempt.

- [x] Performance pass at `c59ae4689` (3 P2)
  - Fixed: `exec` claims a PE's image record before it makes the new address space; a first section map that fails leaves the process with no view.
  - rejected: a late swapped page makes `fork` copy and discard, because nothing swaps a page out: `swap_out()` is called only to make room for a swapped page (`src/kernel/mm/swap.c:516`) and by tests.

- [x] Performance pass at `2ee1abda0` (1 P1, 2 P3)
  - Fixed: `exec` refuses a file no loader knows while its caller is whole; `fork` finds each page table of the child once.
  - rejected: a PE's layout is checked at its claim and again at its load, because the loader checks the bytes it loads, and that is one pass over at most 96 headers.

- [x] Performance pass at `0705f0094` (1 P2, 1 P3)
  - Fixed: `exec` copies a path or argument by the page, not by the byte; `fork` keeps the child's page table from one reservation to the next.

- [x] Performance pass at `e78d5055b` (1 P3)
  - Filed in section 25: a short argument is read twice.

- [x] EIF exec reads the module name after its storage lifetime ends
  - Fixed in `4b23a0398`: the metadata lives as long as the copy.
  - P2, round pass at `118e78461`, `src/kernel/sched/task.c:3564-3572`
  - Recommendation: Give emeta the same enclosing scope as the copy loop, or copy the name while emeta is live. Verify the registered name after executing a named EIF.

- [x] Check that the backing frame stays allocated while the section is live
  - Done: the test asks after each root's end.
  - P3, plan pass at `35027edf9`, `src/kernel/test/test_ob.c:1705-1723`
  - Recommendation: Assert `!pmm_frame_is_free(first)` immediately after explicit unmap, after teardown while the handle survives, and after destroying the final root while the view still holds the section. Keep the existing free-state assertion after final rundown.

- [x] A PE import error destroys the caller after exec admission
  - Fixed for every format: `exec` loads the image in the new address space while the old one stands, and gives the old one up only then. `test_process.exe` execs a PE with bad imports and runs on; `test_exec.c` does it for each format.
  - P1, completion pass at `b0a23f22c`, `src/kernel/pe.c:1602-1615`
  - Recommendation: Complete fallible import validation or loading in the candidate address space while the old root is recoverable. Exercise the existing malformed-import fixture through sys_exec and assert that it returns failure with the caller's data intact.
- [x] The later kernel mapping test can pass without installing a mapping
  - Fixed: a refused mapping fails the test.
  - P3, completion pass at `b0a23f22c`, `src/kernel/test/test_highhalf.c:821-828`
  - Recommendation: Handle fixture allocation failure explicitly, then assert that the production map succeeds before checking visibility and removal through the existing process root.
- [x] The checked section-view test does not prove exec rundown or backing-frame lifetime
  - Fixed: the test replaces the address space as `exec` does, reuses the address for another section, and checks that the last view's end frees both frames.
  - P3, completion pass at `b0a23f22c`, `src/kernel/test/test_ob.c:1718-1737`
  - Recommendation: Exercise exec with a live view and reuse its VA for a different section. Observe release of the fixture's own backing frames and verify each is released exactly once at final rundown.
- [x] Exec fault injection misses failure after data-frame allocation
  - rejected: that mapping takes no memory, so nothing can fail it. The PEB, its two pages and the shared-data page `exec` mapped before its commit point are in one 2 MiB span, whose table is already there.
  - P3, completion pass at `b0a23f22c`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:757-760`
  - Recommendation: Inject a mapping failure after the data frames exist, including after one successful install. Verify the exec failure outcome and release of both attached and unattached fixture frames.
- [x] Fresh image data does not exercise TLS allocation state across exec
  - Fixed: `test_exec.c` fills an expansion slot, sees a refused `exec` keep it, and finds none of it in the next program.
  - P3, completion pass at `b0a23f22c`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:773-776`
  - Recommendation: Use the kernel TLS API in a test fixture to allocate and populate an expansion slot, verify preservation on precommit refusal, and verify fresh allocation state after replacement.
- [x] A damaged ELF or EIF file costs a whole new address space before it is refused
  - Fixed: both formats have an `admit` that runs the loader's own checks; `test_exec.c` execs one of each.
  - P2, performance pass at `b1087849c`, `src/kernel/sched/task.c:3490-3491`

- [x] A compressed EIF is decoded twice, through one contiguous buffer
  - Fixed: each segment is decoded once, into its place in the new address space.
  - P2, performance pass at `b1087849c`, `src/kernel/eif.c:81-112`

- [x] ELF admission repeats the loader's warnings
  - Fixed: admission runs only the checks that accept a file and says nothing of one it accepts; the load warns of an executable stack once.
  - P2, performance pass at `87c80409a`, `src/kernel/exec.c:58-60`

- [x] An ELF is reported once for each header and note it repeats
  - Fixed: the load reports the stack, RELRO, CET flags and segments once each.
  - P2, performance pass at `3a804d2d4`, `src/kernel/elf_parse.c:418-422`

- [x] ELF exec derives the same auxiliary-vector metadata twice
  - rejected: the second look reads at most 64 headers already in memory, and the loaders' shared call returns an entry point alone.
  - P3, performance pass at `3a804d2d4`, `src/kernel/sched/task.c:3692-3696`

- [x] Fork finds the child's page table again for every page
  - Fixed: the copy finds it once for each page table of the parent's.
  - P2, performance pass at `08364fd5e`, `src/kernel/mm/vmm.c:1815-1816`

- [x] A PE's load invalidates the address of every page it adds
  - Fixed: both places that add one use `vmm_map_user_leaf()`, which adds a page where there is none.
  - P2, performance pass at `08364fd5e`, `src/kernel/pe.c:1132`

- [x] A PE refused late has its pages invalidated before its address space goes
  - rejected: it costs a refused `exec` about a tenth of a millisecond for a 4 MiB file, and `pe_unload()` is the one owner of the image's record, module and pages.
  - P2, performance pass at `d7de552f6`, `src/kernel/pe.c:1609-1616`

- [x] Every exec takes the page-table lock 256 times to fill one page table
  - Fixed: `vmm_fill_user_pages()` finds the table once.
  - P2, performance pass at `d7de552f6`, `src/kernel/sched/task.c:3210-3218`

- [x] Unmapping a section takes the page-table lock once a page
  - Fixed: `vmm_unmap_user_range()` takes it once for each 64 pages, also when a view that could not be mapped whole goes back.
  - P2, performance pass at `68ec7a052`, `src/kernel/ob/ob_section.c:565-566`

- [x] A range of pages is mapped, unmapped or filled a page at a time
  - Fixed as a class: `vmm_map_user_range()`, `vmm_unmap_user_range()` and `vmm_fill_user_pages()` find a page table once, or once for each 64 pages unmapped, and more than 32 pages of those are invalidated with one CR3 reload. A section's map, rollback and unmap, a thread's stack, the TLS expansion page pair, a PE's pages and its unload use them.
  - rejected: the PEB's three pages, a TEB, the shared system page and a first touch are one page each at unrelated addresses, as at `a444420b9`; `vmm_protect_range()` has no caller.
  - P2, performance passes at `d7de552f6`, `68ec7a052` and `e83feae8e`

- [x] A thread's stack and TEB are placed by walking the tables for each place tried
  - Fixed: `vmm_user_free_below()` finds the highest free range, each page table found once.
  - P2 and P3, performance pass on the commit after `e83feae8e`, `src/kernel/sched/task.c:5073-5075` and `3039-3044`

- [x] A section is searched for on the list of every section when it goes, fork and exit take the PE lock once a slot, and an argument over the budget is copied first
  - Fixed: a section holds its place on the list; one hold scans the PE slots; the copy's limit is what is left of the budget.
  - P2 and two P3, performance pass on the commit after `e83feae8e`, `src/kernel/ob/ob_section.c:42-49`

- [x] Fork reads the page tables of the section views, of which it copies nothing
  - Fixed: the part of the address space it passes over starts at the section views. A protection change with no User bit walks the tables once.
  - P2 and P3, performance pass at `19a075e85`, `src/kernel/sched/task.c:2317` and `src/kernel/mm/vmm.c:461-470`

- [x] An exec argument is read up to 255 bytes past its end
  - rejected: one bounded copy of 256 bytes costs less than the probe and the byte-by-byte read it replaced, and the reviewer measured no difference.
  - P3, performance pass at `19a075e85`, `src/kernel/sched/syscall.c:692-703`

- [x] Exec's path name has an allocation of its own
  - rejected: one small allocation beside an exec that reads a whole file; the argument strings use the same copy, and a second one for paths is more code to keep right.
  - P3, performance pass at `f034a94d2`, `src/kernel/sched/syscall.c:883-886`

- [x] A TEB needs two physical frames side by side
  - fixed: each of its pages has a frame of its own.
  - P2, performance pass at `8feacb5b2`, `src/kernel/sched/task.c:3047-3052`

- [x] A section cannot be mapped while memory to extend it is looked for
  - moved to [section 26](#26-a-section-grows-while-it-is-mapped): an extension is what it was before this section.
  - P2, performance pass at `92fef3f14`, `src/kernel/ob/ob_section.c:717-725`

- [x] A view gone before the copy starts makes an extension fail
  - moved to [section 26](#26-a-section-grows-while-it-is-mapped): an extension is what it was before this section.
  - P2 and its P3, performance pass at `1eed971c7`, `src/kernel/ob/ob_section.c:721-734`

- [x] Creating a section of a file looks at the file handle twice
  - rejected: one array lookup in a call that reads the whole file.
  - P3, performance pass at `1eed971c7`, `src/kernel/nt/nt_section.c:117-126`

- [x] A read-only view makes an extension fail
  - moved to [section 26](#26-a-section-grows-while-it-is-mapped): an extension is what it was before this section.
  - P2, performance pass at `1b4790e59`, `src/kernel/ob/ob_section.c:753-756`

- [x] The extension test unmaps its view before the allocation fails
  - rejected: an extension that finds no memory returns before it has touched the section.
  - P3, performance pass at `1b4790e59`, `src/kernel/test/test_ob.c:1834-1841`

- [x] A map and an extension of one section race, and a killed extender would keep the section's mutex
  - moved to [section 26](#26-a-section-grows-while-it-is-mapped): an extension is what it was before this section.
  - P1, P2 and P2, performance passes at `1d4ed9672` and `ac86794bf`, `src/kernel/ob/ob_section.c:740-753`

- [x] The security ownership cross-reference contradicts both owner records
  - Fixed.
  - P3, completion pass at `b0a23f22c`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:754-755`
  - Recommendation: Point both summaries to the recorded ownership resolution. Keep enforcement in the existing owner sections.
- [x] The PML4 initialization record overstates the populated range
  - Fixed.
  - P3, completion pass at `b0a23f22c`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:734-735`
  - Recommendation: Name the inherited windows and the MMIO slot created at initialization, and document that mappings outside the established slots are refused.
- [x] The recorded build order disagrees with the active plans
  - Fixed.
  - P3, completion pass at `b0a23f22c`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:802-804`
  - Recommendation: Retain the section 3 ownership link, correct its sequencing note, and align the local table with section 25 as the next build.
- [x] The section 25 impact note omits process termination
  - Fixed at its cause: a damaged ELF or EIF no longer ends its caller.
  - P3, completion pass at `b0a23f22c`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2051-2053`
  - Recommendation: Include the ELF/EIF caller-termination case in the follow-up impact note and distinguish it from the guarded-stack leak and bounded string reread.

- [x] A read-only section handle can produce a writable shared view
  - fixed: a view has the rights of the handle it is mapped by, as well as the section's protection; the `SECTION_*` rights now have the Windows values.
  - P1, reconciliation pass at `715234b3c`, `src/kernel/ob/ob_section.c:381-395`
- [x] The new VMM test can bugcheck the guest on fixture allocation failure
  - fixed: it skips with no memory, and stops at a page that is not there.
  - P1, reconciliation pass at `715234b3c`, `src/kernel/test/test_vmm.c:605-610`
- [x] Late exec refusal returns to a caller whose arguments and environment have changed
  - fixed: `SYS_EXEC` keeps the caller's own until the new image is in place; the bad-imports case of `test_process` gives a new environment and reads its own back.
  - P2, reconciliation pass at `715234b3c`, `src/kernel/sched/task.c:3495-3503`
- [x] The TLS fixture allocates a larger TEB than exec gives a program
  - fixed: a program's TEB is two pages, below the environment; `test_process` stores to a TLS slot and reads the environment.
  - P2, reconciliation pass at `715234b3c`, `src/kernel/sched/task.c:3035-3048`
- [x] Section rundown coverage still bypasses successful exec
  - rejected: a successful exec ends the thread that called it on its old stack, so a kernel test cannot return from one; one function frees the old address space, and the test runs it. The frames of a live view are not watched for an early release; that is accepted.
  - P3, reconciliation pass at `715234b3c`, `src/kernel/test/test_ob.c:1740-1766`
- [x] The late-refusal check permits a leak of 127 frames per exec
  - fixed: eight refused execs may lose fewer than eight frames between them.
  - P3, reconciliation pass at `715234b3c`, `src/kernel/test/test_exec.c:3382-3383`
- [x] The EIF guide gives opposite outcomes for the same refusal
  - fixed: the guide gives the order: validation of the bytes, load into a new address space, then the replacement.
  - P3, reconciliation pass at `715234b3c`, `docs/kernel/eif-executable-format.md:10-12`

- [x] A read-only section handle can still resize the shared object
  - fixed: extending and querying a section ask the handle for the right to. One test goes through every section service.
  - P1, reconciliation pass at `7d152903c`, `src/kernel/nt/nt_section.c:285-297`
- [x] Extending a section can discard a completed view write
  - moved to [section 26](#26-a-section-grows-while-it-is-mapped): an extension is what it was before this section.
  - P1, reconciliation pass at `7d152903c`, `src/kernel/ob/ob_section.c:704-720`
- [x] A section right accepted by mapping is lost on duplication
  - fixed: a section handle is given its specific rights when it is opened, and never a generic one.
  - P2, reconciliation pass at `7d152903c`, `src/kernel/ob/ob_section.c:370-375`
- [x] Mapping a valid query-only handle reports an invalid handle
  - fixed: it is refused as access denied.
  - P2, reconciliation pass at `7d152903c`, `src/kernel/ob/ob_section.c:407-410`
- [x] The new handle-rights test consumes undefined leaf outputs
  - fixed: a row with no page is recorded and passed over.
  - P3, reconciliation pass at `7d152903c`, `src/kernel/test/test_ob.c:1723-1729`
- [x] The VMM success case can skip a production regression
  - fixed: a refused range fails the test.
  - P3, reconciliation pass at `7d152903c`, `src/kernel/test/test_vmm.c:605-609`
- [x] The refusal test still measures system-wide frame traffic
  - rejected: the suite runs the tests one at a time, and a leak on this path happens at every refusal, which eight of them show; following each frame would test the tracker more than exec.
  - P3, reconciliation pass at `7d152903c`, `src/kernel/test/test_exec.c:3375-3381`
- [x] The TEB owner record marks an incompatible layout as delivered
  - fixed: the owner's items give the layout that shipped.
  - P3, reconciliation pass at `7d152903c`, `todo/02-kernel-core/TODO-11-peb-teb-user-abi.md:516-517`

- [x] Reopening a named section bypasses the restricted handle
  - rejected: at `a444420b9` a named open gave the rights it was asked for, as it does now for every named object; no object has an access policy to ask until the access-check engine, `02-kernel-core/TODO-15` section 5, which now has the section's items.
  - P1, reconciliation pass at `40803383a`, `src/kernel/ob/ob_section.c:358-361`
- [x] File-backed section creation bypasses a write-only file handle
  - fixed: a section of a file asks its handle for the right to read.
  - P1, reconciliation pass at `40803383a`, `src/kernel/ob/ob_section.c:257-258`
- [x] A generic-read duplicate loses the source's read access
  - fixed: a type says what the generic rights mean for it, and an open and a duplicate read it in one place.
  - P2, reconciliation pass at `40803383a`, `src/kernel/ob/ob_section.c:127-140`
- [x] A concurrent extension makes a valid map handle appear invalid
  - moved to [section 26](#26-a-section-grows-while-it-is-mapped): an extension is what it was before this section.
  - P2, reconciliation pass at `40803383a`, `src/kernel/ob/ob_section.c:425-428`
- [x] The extension test does not exercise the allocation window
  - moved to [section 26](#26-a-section-grows-while-it-is-mapped): an extension is what it was before this section.
  - P3, reconciliation pass at `40803383a`, `src/kernel/test/test_ob.c:1803-1811`
- [x] The TEB owner still marks fixed-stride placement as delivered
  - fixed: the owner's items give the extent and the placement that shipped.
  - P3, reconciliation pass at `40803383a`, `todo/02-kernel-core/TODO-11-peb-teb-user-abi.md:510-515`

- [x] Section creation checks the file object's open mode instead of the handle's grant
  - fixed: the handle and the file must both be open to read; the test asks with a duplicate that only writes.
  - P1, reconciliation pass at `72764a8bd`, `src/kernel/ob/ob_section.c:204-209`
  - Recommendation: Require VFS_O_READ in the handle entry's granted_access as well as the file object's mode. Propagate STATUS_ACCESS_DENIED through NtCreateSection. Test a read/write file object with a write-only duplicate through both entry points.
- [x] Process rundown leaves a removed view counted forever
  - fixed: an unmap and a rundown drop a view the same way; the test extends a section after its mapper is gone.
  - P2, reconciliation pass at `72764a8bd`, `src/kernel/ob/ob_section.c:664-668`
  - Recommendation: Share the locked count decrement and reference drop between explicit unmap and post-root-destruction rundown. Keep PTE removal specific to explicit unmap. Retain a second handle across rundown and verify that it can grow the section.
- [x] The extension regression writes directly to the backing instead of through the view
  - fixed: it writes through one view and reads through the next.
  - P3, reconciliation pass at `72764a8bd`, `src/kernel/test/test_ob.c:1807-1811`
  - Recommendation: Write through the successfully returned writable view, unmap it, exercise failed and successful extension, then remap and read the sentinel through the new view.
- [x] Section 26 requires an ordering its proposed mutex prevents
  - fixed: that section asks for both orders.
  - P3, reconciliation pass at `72764a8bd`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2296-2300`
  - Recommendation: Specify both legal orderings. Verify that a write completed before extension survives the copy. Separately, start a map while extension holds the mutex, allow extension to finish, and verify the waiting mapper receives the published backing.

- [x] The rundown of a process takes a section's lock twice for each view
  - rejected: one free lock for each view of an exiting process, and one way to drop a view.
  - P3, performance pass at `dbd017820`, `src/kernel/ob/ob_section.c:680-681`
- [x] The reduced-grant regression can pass without testing a reduced grant
  - moved to section 25, so that the passes have read what is stamped.
  - P3, reconciliation pass at `dbd017820`, `src/kernel/test/test_ob.c:1949-1950`
  - Recommendation: Assert that the read/write open succeeded before the existing guard. Keep the guard so a setup failure is reported without passing an invalid source handle to the duplication call.

> **Verified:** 2026-12-11 | commit `dbd017820` | all items [x] | build OK | smoke PASS (TCG and KVM boot matrix, 50/50 legs, 711 s); suite 41405 kernel + 17 user-mode PASS
> **Quality reviewed:** 2026-12-11 | Astra: rounds until the spiral stop, which filed the rest in [§25](#25-review-follow-up-per-process-pml4-kernel-high-shared-user-low-private); at `dbd017820` performance P3 and reconciliation P3 | every P1 and P2 fixed, or declined or given to its owner with the reason in the items above | limits: a section's growth under a concurrent map is [§26](#26-a-section-grows-while-it-is-mapped); bare metal and WHPX not run

---

## 7. Retire the `0x800000` USER_BASE Ceiling + BSS Guard

**Release:** 1

With user space owning the lower half, drop the hardcoded ceiling and all the bookkeeping that defended it.

A draft of 2026-12-24, unreviewed and never on main, is kept on the build PC as `.claude/state/draft-2026-12-24-todo33-s7.patch` (on `7f1e2dcd7`; with section 19's on top, `draft-2026-12-24-todo33-s7-and-s19.patch`): read it before starting.

- [ ] Widen `KERNEL_UBSAN_CHECKS` with `bounds`, `alignment` and `null` once the guard is gone (root `Makefile`; `null` costs 36 KiB, `bounds` about 122 KiB) ← XREF: `00-infrastructure/TODO-01-developer-tooling-stack.md` §14
- [ ] `test_highhalf.c` (shipped in §3, `TEST_CAT_MM`) gains the retired-ceiling case: `user_range.h` no longer bounds the kernel image, and an image past `0x800000` builds
- [/] `test_highhalf.c` also covers the §9 identity-map-disabled walker exercise + absent-PML4/PDPT/PD `vmm_set_user_page`/`_remap` no-crash cases → XREF: §9
  - BLOCKED: part of the test above.
- [x] `scripts/lint.sh` Check 45 refuses a pointer cast whose own operand names a masked entry or CR3 (`scripts/lint/check_pt_cast.py`); values through locals or views are the runtime test's (Q103) → XREF: §9
- [ ] Choose the new conventional user load base (e.g. `0x400000`, or PIE/ASLR-randomized once `D03 T02 §2` lands) and update `user/user.ld` + `scripts/build-eif.py`.
  - Unblocked 2026-11-11 (the question is answered in `todo/answers.md`). Was blocked: §7 removes the ceiling only after §3 and §6, which wait on `todo/answers.md` Q3.
- [ ] Reduce `include/kernel/mm/user_range.h` to the new base (or remove it if ASLR makes it dynamic); update the three includers (`vmm.c`, `pmm.c`, `task.c`) and their static asserts.
  - Unblocked 2026-11-11 (the question is answered in `todo/answers.md`). Was blocked: §7 removes the ceiling only after §3 and §6, which wait on `todo/answers.md` Q3.
- [ ] Remove the `scripts/build.sh` BSS-collision guard (no longer meaningful) and the `0x900000` user-range guard page; replace with the relevant lower-half guard if still needed.
  - Unblocked 2026-11-11 (the question is answered in `todo/answers.md`). Was blocked: §7 removes the ceiling only after §3 and §6, which wait on `todo/answers.md` Q3. The guard is live at `scripts/build.sh:405`.
- [ ] Confirm the §10 static-pool conversions are no longer load-bearing for HEADROOM. KEEP them (freestanding rule: no large static); only the headroom justification retires -> XREF: this file §10 (item: "Convert `reg_value_pool`").
  - Unblocked 2026-11-11 (the question is answered in `todo/answers.md`). Was blocked: §7 removes the ceiling only after §3 and §6, which wait on `todo/answers.md` Q3.
- [x] Unblocks the kernel sections the ceiling stalled: re-run each deferred section once the guard is gone -> XREF `02-kernel-core/TODO-22` §23 (item: "Commit: `\"ntdll: live-environment adoption over an atomic env exchange\"`")
  - Answered 2026-11-07 by §11's sweep with the guard still in place; `02-kernel-core/TODO-22` s23 itself is row `[x]`, shipped.
- [x] Re-run `02-kernel-core/TODO-22` §24 once the guard is gone (item: "Commit: `\"ntdll: measured expansion budget + lookup cache for Rtl env\"`"); it also carries a latent non-atomic `env_buf_free` SMP fix
  - Reopened 2026-11-07 for its usercopy blocker, row `[ ]`; the ceiling no longer applies.
- [x] Re-run `02-kernel-core/TODO-22` §25 once the guard is gone (item: "Commit: `\"ntdll: counted (non-_U) Rtl env read forms over a SIZE_T-safe core\"`")
  - Row `[x]`, shipped; checked 2026-11-07.
- [x] Re-run `02-kernel-core/TODO-23` §1 once the guard is gone (item: "Commit: `\"kernel: add EXCEPTION_RECORD, CONTEXT, and EXCEPTION_POINTERS types\"`"); code COMPLETE, parked in `git stash` `todo23-s1-wip` -- apply, do not rewrite
  - Row `[x]`, shipped; checked 2026-11-07.
- [x] Re-run `01-boot-platform/TODO-14` §15 once the guard is gone (item: "Commit: `\"boot: durable record for the anti-rollback terminal give-up\"`")
  - Target unparked 2026-11-07 with the guard still in place: the `.text` budget is 153647 bytes, so it no longer waits on the guard's removal.
  - Code COMPLETE and design-reviewed, preserved at `.claude/state/deferred-todo14-s15.diff` -- apply, do not rewrite. Measured 2026-08-30: needs 4,208 bytes against 1,323 available.
- [x] Re-run `01-boot-platform/TODO-14` §12 once the guard is gone (item: "Granular per-driver `boot_load_record`"); parked purely on size, its three sibling items share the same blocker
  - Target unparked 2026-11-07 with the guard still in place: the `.text` budget is 153647 bytes, so it no longer waits on the guard's removal.
- [x] Re-run `01-boot-platform/TODO-14` §13 once the guard is gone (item: "Move `%d`/`%u`/`%x` to standard C width semantics in `vformat_buf`"); the `-Wformat` attribute and the hand-written width warning retire in the same commit
  - Target unparked 2026-11-07 with the guard still in place: the `.text` budget is 153647 bytes, so it no longer waits on the guard's removal.
- [x] Re-run `01-boot-platform/TODO-14` §17 once the guard is gone (item: "Capture and validate the evidence page at the very start of `kernel_main`, before `boot_phase0()` can panic, using a helper that neither logs nor allocates")
  - Target unparked 2026-11-07 with the guard still in place: the `.text` budget is 153647 bytes, so it no longer waits on the guard's removal.
  - Parked 2026-09-03 before any code was written, so the redo starts from the design and not from a patch. The section offers two mechanisms (move the restore ahead of Phase 0, or refuse an overwrite of a prior-boot record until the restore has run) and deliberately leaves the choice to whoever has the image budget.
  - The user impact is the one this whole page is about: a Phase-0 crash on the boot after a Phase-0 crash reports only the second one, so a boot loop is diagnosed from its symptom.
- [x] Re-run `01-boot-platform/TODO-14` §19 once the guard is gone (item: "Gate the kernel's access to the evidence page on the decoded state, so a boot whose pin failed does not write a page firmware may own")
  - Target unparked 2026-11-07 with the guard still in place: the `.text` budget is 153647 bytes, so it no longer waits on the guard's removal.
  - Parked 2026-09-03, unstarted. Its bootloader half costs the kernel image nothing and would land today; it is held back because a `boot_info` field with no consumer is a `BOOT_INFO_VERSION` bump spent on nothing.
  - Carries a `BOOT_INFO_VERSION` 24 -> 25 bump in BOTH headers plus the `dump-fields.inc` and ownership-matrix rows, so schedule it where a protocol bump is acceptable rather than squeezing it in beside another section.
- [x] Re-run `02-kernel-core/TODO-04` §14's runtime renderer test once the guard is gone (item: "Add the RUNTIME regression test driving the renderer at 7/8/9/10-digit `sec` values")
  - Target unparked 2026-11-07 with the guard still in place: the `.text` budget is 153647 bytes, so it no longer waits on the guard's removal.
  - The section's BOUND already shipped and is compile-time verified, so only the runtime test is outstanding here.
  - Code COMPLETE and adversarial-reviewed, preserved at `.claude/state/deferred-TODO-04-s14-renderer-test.patch` -- apply, do not rewrite. It extracts `klog_render_dec_u32()` from `klog_emit()` and adds a guard-byte test around it.
  - MEASURED 2026-09-03: the extraction ALONE moves the raw allocated end `0x7fead5` -> `0x7ffad5`, page-aligning `__kernel_end` from `0x7ff000` to `0x800000` = `USER_BASE`, and the guard refuses the link; with the test it overshoots further. Against a 15-byte `.text` budget, so this one cannot be trimmed to fit.
- [x] Re-run `02-kernel-core/TODO-23` §2-§16 once the guard is gone -- the whole exception/SEH file is ceiling-parked (each section adds kernel `.text`); un-defer and implement in Implementation-Order once §1's types link
  - Stale, checked 2026-11-07: s6, s10, s11 and s13 shipped, and no remaining stamp in that range names the ceiling as a live blocker.
- [x] Re-run `01-boot-platform/TODO-13` §28 once the guard is gone (item: "Commit: `\"tpm: crash-consistent record pairing and verified-read boot budget\"`"); design review is DONE and the diff is preserved, so the re-attempt is apply-then-re-verify
  - Row `[x]`, shipped; checked 2026-11-07.
  - Reverted 2026-08-18 with the tree left green. The code built clean on its own; the section's mandatory unit tests pushed `.rodata` over a 4 KiB page, which cascaded `.data` and `.bss` each up one page and landed `__kernel_end` exactly on `0x800000`.
  - The diff is at `.claude/state/deferred-todo13-s28.patch` (gitignored, survives a session rollover but NOT a fresh clone). If it is lost, the §28 Deferred stamp records every design outcome so the redo is mechanical rather than a re-design.
  - DONE as far as THIS section is concerned, 2026-08-18: §12 cleared the guard tactically without waiting for §7's permanent retirement, and `01-boot-platform/TODO-13` §28 is unparked and back in its own file's queue -> XREF: this file §12 (item: "Convert exactly ONE assessed pool to frame-backed storage").
- [x] Re-run `01-boot-platform/TODO-13` §33-§35 once the guard is gone (item: "Commit: `\"tpm: report PCR-layer contention as retryable\"`" and the two after it); §33's code is written and preserved, §34-§35 are parked unstarted
  - Target unparked 2026-11-07 with the guard still in place: the `.text` budget is 153647 bytes, so it no longer waits on the guard's removal.
  - §33's diff is at `.claude/state/deferred-todo13-s33.patch` and builds clean; the design outcome is recorded in its own Deferred stamp, so the redo is apply-then-re-verify.
  - MEASURED 2026-08-30 and it changes the picture for this whole TODO: §33's production change alone is +96 bytes of `.text` and that was enough to move `__kernel_end` from 0x7ff000 to exactly 0x800000. The image sections are page-aligned and chain, so the tree admits essentially NO new kernel code, not one page of it. `01-boot-platform/TODO-13` is now fully parked on this section.
- [x] Re-run `01-boot-platform/TODO-13` §32 once the guard is gone (item: "Commit: `\"tpm: authorized-record coverage residue on existing fixtures\"`"); the tests are authored, so the redo is apply-then-re-verify
  - Target unparked 2026-11-07 with the guard still in place: the `.text` budget is 153647 bytes, so it no longer waits on the guard's removal.
- [x] Re-run `01-boot-platform/TODO-14` §12 once the guard is gone (item: "Granular per-driver `boot_load_record`"); the code is written and design-reviewed, so the redo is apply-then-re-verify
  - Target unparked 2026-11-07 with the guard still in place: the `.text` budget is 153647 bytes, so it no longer waits on the guard's removal.
- [x] Re-run `01-boot-platform/TODO-14` §13 once the guard is gone (item: "Move `%d`/`%u`/`%x` to standard C width semantics"); nothing is written, the section is blocked at its FIRST line of work
  - Target unparked 2026-11-07 with the guard still in place: the `.text` budget is 153647 bytes, so it no longer waits on the guard's removal.
  - MEASURED 2026-08-30: the `vformat_buf` engine change alone is **+112 bytes of `.text`** against 79 available, so the whole section is unreachable, not merely expensive. The probe was reverted and the tree left green.
  - It is also the largest of the parked sections by far -- 2,731 `%u`, 709 `%x`, 291 `%d`, 249 `%X` conversions and 7,119 `(uint64_t)` casts across `src/kernel`, all of which must land in ONE commit with the engine change. Schedule it accordingly once the ceiling lifts.
  - Preserved at `.claude/state/deferred-todo14-s12.patch` (gitignored, survives a rollover but NOT a fresh clone). The §12 Deferred stamp records all four design-review outcomes, so the redo stays mechanical if the patch is lost.
  - MEASURED 2026-08-30, and it is the sharpest reading of this ceiling so far: the section costs **+1,904 bytes of `.text`** against **79 bytes** of headroom. `.text` ends at `0x427FB1` with its page boundary at `0x428000`, so the binding constraint is not the BSS slack at all -- it is 79 bytes of `.text`, after which `.rodata`, `.data` and `.bss` each move up a full 4 KiB page and `__kernel_end` lands on `0x800000`.
- [/] Re-run `01-boot-platform/TODO-29` §20 once the guard is gone (item: "C:\ fallback for `boot-trend.json`"); only the C: path construction is parked, the rest of that section shipped
  - BLOCKED: `01-boot-platform/TODO-29` s20 carries both review stamps, so it cannot be reopened in place; see §11's stamped-residue item. The ceiling itself has cleared.
  - `boot-trend.json` is the one Perf artifact with NO C: fallback: `boot-profile` and `boot-timeline` both build their path from `klog_using_blackbox ? "X:\\Perf\\" : klog_dir` (`src/kernel/main/boot_progress.c:387`). Matching them means three runtime-built paths across five call sites in `boot_trend.c`.
  - Not blocked on design: the pattern to copy is shipped and named above. §20 already landed the honest interim -- an explicit BlackBox-absent refusal before the two 16 KiB allocations -- so the parked half is the parity fix alone.
  - Its post-ship review parked two more on the same ceiling, both measured. `boot_trend_compute_growth_pct()` narrows a `uint64_t` quotient, so `prior_median=1` with `newest_median=1073741825` is exactly 25 * 2^32 percent and lands on 0, suppressing the regression alarm for the largest growth representable; two spellings of the clamp were tried and BOTH tripped the BSS guard against 15 bytes of `.text`. And the rebuilt ring is reparsed for six regression samples while the old tree is still live, ~1,461 extra kmalloc calls per boot.
- [x] Re-run `01-boot-platform/TODO-29` §19 once the guard is gone (item: "Gate the full `PERF`/timeline serial tables behind debug/test builds"); the code is written and design-reviewed, so the redo is apply-then-re-verify
  - Target unparked 2026-11-07 with the guard still in place: the `.text` budget is 153647 bytes, so it no longer waits on the guard's removal.
  - Preserved at `.claude/state/deferred-TODO-29-boot-perf-health-observability-s19.patch` (gitignored, survives a rollover but NOT a fresh clone). The §19 Deferred stamp records every design-review outcome, so the redo stays mechanical if the patch is lost.
  - MEASURED 2026-09-03 at `a0a78bde1`: **+2,448 bytes** of `.text` against the **47 bytes** of slack this page already records, landing `__kernel_end` on `0x800000`.
  - It is the second parked section that would REDUCE default serial output rather than add to it: two full per-step tables, 45 lines each, print on every production boot today. The ceiling is holding back a change that makes the boot log smaller.
- [x] Re-run `01-boot-platform/TODO-29` §21 once the guard is gone (item: "Per-DRIVER degraded state for storage"); nothing is written -- the section was design-reviewed and parked before its first line of code
  - Target unparked 2026-11-07 with the guard still in place: the `.text` budget is 153647 bytes, so it no longer waits on the guard's removal.
  - MEASURED 2026-09-03 at `3032a376e`: 15 bytes of `.text` slack, against a smallest-comparable shipped helper in the same consumer file (`boot_health_secureboot_name`) of 30 bytes. No probe patch exists because building one would only reconfirm a section-exact budget.
  - The §21 Deferred stamp carries the full design of record -- the rejected `SUBSYS_*` widening and why it is an ABI change, the accepted registry shape, the confirmed unsafe-versus-degraded contract defect at `src/kernel/main/boot_storage.c:531`, and the `docs/boot/boot-health-schema.md` row the redo owes -- so the redo is implement-then-verify rather than re-design.
- [x] Re-run `01-boot-platform/TODO-23` §7 once the guard is gone (item: "DEFERRED follow-up: direct Intel iTCO PCI fallback"); the code is written and design-reviewed, so the redo is apply-then-re-verify
  - Target unparked 2026-11-07 with the guard still in place: the `.text` budget is 153647 bytes, so it no longer waits on the guard's removal.
  - Preserved at `.claude/state/deferred-todo23-s7.patch` (gitignored, survives a rollover but NOT a fresh clone). The §7 Deferred stamp records the register-layout sources and every design-review outcome, so the redo stays mechanical if the patch is lost.
  - MEASURED 2026-09-03 at `c6b8af000`: `__kernel_end` is `0x7fead5` with **47 bytes** of `.text` slack, and the section costs ~11 KiB across the driver, the header and 10 new fixtures. The measured build landed `__kernel_end` on `0x803000`, three pages over.
  - Trimming does not rescue it and the production half cannot ship alone: the whole value of the change is refusing to arm a watchdog that cannot reset the board, and the refusal paths are exactly what the fixtures cover.
  - It also carries a fix to a LIVE defect in the shipped WDAT path (`gas_usable` ignores GAS `access_size` and `bit_offset` while `gas_read`/`gas_write` size the transaction from `bit_width`), so this parking keeps a real correctness fix out of the tree, not only a new capability.

- [x] Decide whether the guard's `>=` is off by one before removing it, and record the answer: `__kernel_end` is an EXCLUSIVE end marker, so `__kernel_end == USER_BASE` means the kernel ends where user space begins, adjacent and not overlapping
  - Decided 2026-12-01: yes, off by one. `scripts/build.sh` now refuses a BSS object at or past the base (`>=`) and `__kernel_end` only past it (`>`), for both the user base and the firmware floor; `bss-headroom.py` counts the last free page the same way. Reversal: one comparison each.
  - Proof: a build whose last `PT_LOAD` ends at `0x7ff044` (page end `0x800000`) links and boots the smoke test under OVMF, where ACPI NVS starts at `0x800000`.
  - `scripts/build.sh:402` takes the maximum `b`/`B` symbol in `build/kernel.map`, which is `__kernel_end` itself, and refuses on `>=`. For a real BSS OBJECT at `0x800000` that test is right; for the exclusive end marker it costs a full page that is not actually in conflict.
  - That page is worth naming because it is the difference between "79 bytes of headroom" and "4,175 bytes", which is the whole margin several parked sections are waiting on. This is the RECEIPT SURFACE (`scripts/build.sh`), so the unattended run files it rather than changing it.
  - The safe shape if the answer is yes: exclude `__kernel_end` from the max, keep `>=` for real objects, and compare `__kernel_end` with `>`. Do not simply relax the comparison for every symbol.
  - Preserved at `.claude/state/deferred-todo13-s32.patch` (gitignored, survives a rollover but NOT a fresh clone). If it is lost, the §32 Deferred stamp records the three settled design decisions so the redo is still mechanical.
  - Measured 2026-08-30: three of that section's five items cost +5,216 bytes of `.text` against ONE page of headroom, so it is blocked by size alone and not by any missing capability.
- [x] Re-add the two ceiling-parked warm-update selection tests once the guard is gone
  - `test_boot_reserved.c`: a refused sole candidate mutating empty -> over-contract reads as a mismatch; a dedicated range-wrap case; the table's unaligned-base row is back.
- [x] Re-run `01-boot-platform/TODO-01` §30's three code items once the guard is gone (item: "Apply the same addressability precondition to every payload type the reservation pass admits, not only `BOOT_PAYLOAD_WARM_UPDATE_STATE`")
  - Target unparked 2026-11-07 with the guard still in place: the `.text` budget is 153647 bytes, so it no longer waits on the guard's removal.
  - MEASURED 2026-08-30 at `1bb19e115`: HEAD links with `__kernel_end` at `0x7ff000`, **4096 bytes** below the guard. The section's implementation was written, built and measured before being reverted: `+8746` bytes of `.text`/`.rodata` in `src/kernel/test/test_boot_reserved.c` and `+2017` in `src/kernel/mm/boot_reserved.c`, **~10.8 KiB against 4 KiB of slack**, landing `__kernel_end` on `0x802000`.
  - Trimming does not rescue it. The production half alone is ~2.1 KiB and would fit, but shipping the predicate without its refusal tests is false completeness, and the five tests cost 8.7 KiB because each scenario stages a synthetic memory map. A consolidation pass would have to reclaim 20% of an existing 26 KiB test object.
  - The DESIGN is settled and recorded, so the redo is apply-then-verify rather than re-design: replace the `last_frame < pmm_get_total_frames()` ceiling test with full memory-map interval coverage (refuse `UEFI_MMAP_UNUSABLE`/`_MMIO`/`_MMIO_PORT` and type 15 unless the sealed warm extent), fall back to the ceiling test only when `mmap_count == 0` or `mmap_truncated`, and freeze a heap copy of the reservation table in `boot_tests_run()` so `boot_reserved_blackbox_dump()` cannot publish a fixture. The design-review verdict is at `.claude/overnight/reviews/20260830-063215-design.out`.
  - The two policy items the section owned (warm extents do not raise the tracking ceiling; a refused warm extent is held, not reclaimed) SHIPPED at zero image cost as recorded decisions in `src/kernel/mm/pmm.c` and `src/kernel/mm/boot_reserved.c`; only the code items are parked here.
  - -> XREF: `01-boot-platform/TODO-01 §30` (item: "Apply the same addressability precondition to every payload type the reservation pass admits, not only `BOOT_PAYLOAD_WARM_UPDATE_STATE`")
- [x] The §10 headroom is FULLY CONSUMED again, so the "tactical" reclamation is a recurring need rather than a one-off, and this section should say which it is before §3 lands.
  - Answered 2026-11-07: recurring. §10, §12, §13, §14 and §15 are five reclaim passes, each refilled, and only §7's ceiling removal ends that. Not currently consumed: `.text` budget 153647 bytes.
  - MEASURED 2026-08-18 at `d43b73d2b`: `.bss` runs `0x56d000..0x7feea5`, `__kernel_end` page-aligns to `0x7ff000`, leaving **347 bytes** before the guard fires. §11's Notes record `0x6c2000` and ~1272 KiB spare on 2026-07-17; roughly 1.27 MiB was reabsorbed in a month.
  - The failure is cascading rather than proportional, which makes it arrive without warning: shrinking `.rodata` by 859 bytes (or `.text` by 1183) moves every following page-aligned section down one page and clears the guard, so a section either fits with room to spare or fails by a whole page.
  - A second §10-shaped pass would need NEW targets: the three pools this file's conversion table nominated are already converted (`reg_value_pool`, `reg_key_pool` and `s_atoms` are now pointers, 24 bytes apart in `.bss`), so the table is spent and describes finished work.
  - The largest remaining `.bss` consumers, measured from `build/kernel.map`, are `klog_ring` 288000, `devices` 277504, `tasks` 203776, `ctrl_windows` 180736 and `s_recovered` 164000. The table already rules out the first two (pre-PMM, and hot-plug-ISR reachable); the last three are unassessed and are where a second pass would have to look.
  - ANSWERED 2026-08-18: it is recurring, and the tactical route now has its own unblocked owner rather than sitting as a note inside this deferred section -> XREF: this file §12 (item: "Assess the three unassessed candidates against the §10 bar").
- [x] Re-run `02-kernel-core/TODO-02` §12 once the guard is gone (item: "Privileged production write path for tunables"); nothing is written, the section was parked before its first line of code
  - Target unparked 2026-11-07 with the guard still in place: the `.text` budget is 153647 bytes, so it no longer waits on the guard's removal.
  - MEASURED 2026-09-03 at `abf4dc974`: 15 bytes of `.text` slack, against a new `NtSetSystemInformation` set class plus its privilege gate and name marshalling, which is hundreds of bytes. No probe patch exists because building one would only reconfirm a section-exact budget.
  - The user impact is the one that section exists to fix: every `quota.user.<type>` cap stays at its unlimited built-in because no production caller of `kernel_tunable_set` exists, so the quota plane accounts usage without ever refusing on a configured cap.
  - Its Deferred stamp carries the full design of record (set class shape, the `SeSystemProfilePrivilege` gate, and why neither the registry nor a boot-argument route is available), so the redo starts from a design rather than a blank page.
- [x] Cover the post-allocation extent-rejection cleanup in the HHDM page allocator
  - A refused extent releases the whole run (`hhdm_view_or_release`, tested on a fixture space; a one-frame release fails it).
- [ ] A kernel-window budget replaces the retired guard: every build prints image size against the window, warns at 75%, refuses at 100%
  - Operator, 2026-12-09: the old ceiling must never bite again; growth is seen years before it binds
  - The window is not a chosen cap: `-mcmodel=kernel` puts all kernel code in the top 2 GiB (`MM_KERNEL_IMAGE_SIZE`), the x86-64 ABI limit Linux and Windows share; the image is about 6 MiB, 0.3% of it, so 75% is roughly 250 times today's kernel
  - Refusing at 100% only turns an image that could not be mapped into a named build error instead of a boot failure; it never adds a limit of its own
  - The window size is one constant in `include/kernel/mm/memmap.h`; the budget reads it, never a copy, and CI records the image size per commit so the trend is visible
  - A test builds a fixture image over the budget and asserts the build refuses with the window named, and one under 75% passes silently
- [x] The three handoffs the ceiling parked on 2026-12-09 are dropped, not landed (operator, 2026-12-16, `todo/answers.md` Q160)
  - `01-boot-platform/TODO-27` §9, `10-platform-services/TODO-07` §5 and `09-desktop-shell/TODO-08` §1 are built fresh on main from their own text
- [/] Commit: `"mm: retire 0x800000 user-base ceiling -- user owns the lower half"`
  - BLOCKED: commit line for the items above.

**Test checkpoint:** User programs load + run at the new base; `bash scripts/build.sh clean` -> `=== BUILD OK ===` with the BSS guard removed; no `user_range.h` static-assert failures. Test on: QEMU WHPX + TCG; **bare metal**.

> [!NOTE]
> **Interim bridge NOT BUILT -- note corrected 2026-07-17.** This note previously asserted that the headroom risk "was mitigated tactically by converting large kernel static pools ... from static BSS to `pmm_alloc_contiguous`", and that "those conversions remain correct". **Both claims were false against tree**: the pools are still static arrays (`registry.c:61`/`:64`, `klog.c:78`, `blkdev.c:13`, `nt_misc.c:47`) and `git log -S` shows no conversion commit ever landed -- the prose was written aspirationally at this TODO's authoring commit (`26297a49`) and never implemented. The false claim was load-bearing: it made the tactical option look spent, so every ceiling-stalled kernel section was parked behind §3's operator-reserved decision instead. The conversion is now filed as a real, unblocked section -> §10. This section (§7) still owns the PERMANENT retirement; §10 only buys headroom.

> **Parked at item level:** cascade-blocked on §3. The open items build on the higher-half kernel that §3's low->high jump establishes (Depends-On §3), so they wait until §3 is built. §3 waits on nobody: the operator answered its sequencing question on 2026-11-07 (option b, re-base `MM_KERNEL_PHYS_BASE` at or above `USER_PT_WINDOW_END`) and its items were unblocked on 2026-11-11. -> XREF: this file §3 (item: "Commit: `"boot: kernel linker VMA/LMA split + higher-half jump"`") + `todo/answers.md` Q3.

---

## 8. 5-Level Paging (LA57) Support -- Exceeds Win11

**Release:** later

Optional competitive edge: support 57-bit virtual addresses on capable hardware. Linux made LA57 unconditional in 6.10; Windows does not support 5-level paging at all.

> [!TIP]
> Supporting LA57 lets Impossible OS address 128 PiB of virtual space and surpass Windows 11, which is stuck at 48-bit (256 TiB). Gate on `CPUID` leaf 7 subleaf 0 ECX bit 16, fall back to 4-level cleanly.

> [!WARNING]
> **`CR4.LA57` CANNOT be set from the running kernel.** x86 forbids modifying `CR4.LA57` while `CR0.PG=1`, and UEFI hands off with paging + Long Mode already enabled (`bootx64.c:8522`), so "detect LA57 then set `CR4.LA57`" implemented literally raises `#GP`, not a 5-level boot. Enablement must happen in a pre-paging window (the bootloader, which builds our page tables, drops to a PML5 root before enabling paging) or via a full architectural transition that exits paging, installs PML5, sets LA57, and re-enters Long Mode.
>
> **UNBLOCKED by §1:** enablement lives in the bootloader, which is the same site §1 already pinned for the high-half switch -- so LA57 rides the existing `setup_page_tables()` + `jump_to_kernel()` window rather than needing a new mechanism. `MM_KERNEL_VIRT_BASE` is canonical under BOTH 4- and 5-level paging (asserted in `memmap.h`), so the kernel image base does NOT move; only `MM_HHDM_BASE` must be re-based (Linux's 5-level base `0xff11000000000000` is not 4-level canonical, which is why consumers never hardcode a literal).

- [ ] Detect LA57 via `CPUID` leaf 7 subleaf 0 ECX bit 16 and (optionally) honor a `boot.conf` opt-in; default to 4-level if absent
  - Unblocked 2026-11-11 (the question is answered in `todo/answers.md`). Was blocked: re-bases the layout §3 establishes, which waits on `todo/answers.md` Q3.
- [ ] Place enablement in the bootloader's pre-paging window (pinned by §1 -- the same site as the high-half switch): the paging-mode choice must be made where `CR0.PG` can legally be cleared, not from `kernel_main`
  - Unblocked 2026-11-11 (the question is answered in `todo/answers.md`). Was blocked: re-bases the layout §3 establishes, which waits on `todo/answers.md` Q3.
- [ ] Negative tests: unsupported CPU falls back to 4-level cleanly; an already-LA57 firmware handoff is detected rather than re-enabled
  - Interim since 2026-12-03 (Q96): the loader refuses firmware that hands off with CR4.LA57 set, with a boot_fatal before ExitBootServices (`bl_handoff_reserve`); this section replaces the refusal with the mode change.
  - Unblocked 2026-11-11 (the question is answered in `todo/answers.md`). Was blocked: re-bases the layout §3 establishes, which waits on `todo/answers.md` Q3.
- [ ] Re-base `MM_HHDM_BASE` for 5-level (sign extension at bit 56 vs 47) and parameterize the page-table walk depth. `MM_KERNEL_VIRT_BASE` is mode-INVARIANT (asserted canonical under both) and must NOT move
  - Unblocked 2026-11-11 (the question is answered in `todo/answers.md`). Was blocked: re-bases the layout §3 establishes, which waits on `todo/answers.md` Q3.
- [ ] Boot identically on 4-level and 5-level hosts; log the active paging mode.
  - Unblocked 2026-11-11 (the question is answered in `todo/answers.md`). Was blocked: re-bases the layout §3 establishes, which waits on `todo/answers.md` Q3.
- [/] Commit: `"mm: optional 5-level paging (LA57) -- 57-bit address space on capable CPUs"`
  - BLOCKED: commit line for the items above.

**Test checkpoint:** On a 4-level host the kernel boots in 4-level mode; on an LA57-capable host (or QEMU `-cpu ...,la57=on`) it boots in 5-level mode. Serial logs the active mode. Test on: QEMU TCG (la57 toggled); **bare metal (Arrow Lake / Zen 5)**.

> **Notes:** Reopened 2026-11-11: §3 is open work again (Q3 is answered), and the Depends On cell already orders this section after it. Was Deferred: [Critical] 2026-07-17 -- cascade-blocked on §3. This section builds on the higher-half kernel that §3's low->high jump establishes (Depends-On §3), so it cannot start until §3 lands. §3 is itself deferred awaiting an operator sequencing decision (the physical image / user-window collision). -> XREF: this file §3 (item: "Commit: `"boot: kernel linker VMA/LMA split + higher-half jump"`") + `todo/answers.md` Q3.

---

## 9. VMM Walker Conversion -- Route Every Deref Through the HHDM Helper

Move every page-table walker off the identity map and onto the §2 HHDM, while the kernel still links and boots LOW. Additive-behavior: the identity map stays live as the fallback, so this section is independently bootable, but it is the prerequisite that lets §5 retire that map. **Split out of the original §2 on the 2026-07-16 design review's SPLIT-CONFIRMED verdict** (2+ worker contexts); §2 built and installed the HHDM, this section re-expresses the derefs through it. Ships between §2 and §3 in the Implementation Order.

> [!WARNING]
> **HIGH RISK -- the riskiest paging change in the system. SHIPPED in commit `49883c1f`.** Pre-conversion (historical) the kernel root was physical-as-pointer and `vmm_get_kernel_cr3()` returned it raw for CR3, so a blanket HHDM conversion would have triple-faulted at the next kernel-task switch. §9 shipped the split: `kernel_pml4` is now the HHDM WALK pointer and the physical CR3 root is derived on demand via `mm_hhdm_to_phys(kernel_pml4)` in `vmm_get_kernel_cr3()`, so a walk pointer never reaches CR3. The remaining live caution is for §5: an INCOMPLETE walker inventory is silent while the identity map is live and faults the instant §5 retires it -- `mm_phys_to_hhdm()` only range-checks (nonzero, <64 TiB), so a NULL/missed walk is a phys-page-0 read/write (`memmap.h`), not a fault.

- [x] Root split: `kernel_pml4` is now the HHDM WALK pointer; the physical root (for CR3) is derived on demand via `mm_hhdm_to_phys(kernel_pml4)` in `vmm_get_kernel_cr3()`. NO second global -- a static tripped the pre-§7 image ceiling
- [x] Added `pt_walk(phys)` (non-inline, `vmm.h`/`vmm.c`): `mm_phys_to_hhdm` + `KeBugCheckEx(BUGCHECK_CRITICAL_STRUCTURE_CORRUPTION)` on NULL (design review F2: runtime-safe fatal, not `boot_halt`). Non-inline keeps the image under the ceiling
- [x] [H2] Routed EVERY page-table deref through `pt_walk` REPO-WIDE -- 20 functions (18 in `vmm.c`, 2 in `swap.c`): `get_or_create_table`, `zero_page`, the `*_user_page` family, `vmm_promote_to_1g`/`_split_huge_page`/`_apply_nx_policy`
- [x] [H2] Kept `*_phys` for every PTE/CR3 store + `pmm_free_frame()` arg; `vmm_destroy_user_pml4` captures `pdpt_phys`/`pd_phys` separately, freeing physical never the HHDM walk pointer
- [x] `vmm_apply_nx_policy()` VA reconstruction routed through `mm_canonical_from_indices()` at both sites (2 MiB huge + 4 KiB); canonical for `pml4i >= 256`
- [x] Absent-entry safety: `VMM_FLAG_PRESENT` check before every lookup-path `pt_walk` (`vmm_set_user_page`, `vmm_remap_user_page`) -- pt_walk bugchecks on a zero frame (design-review F1)
- [x] Left the `kernel_base = 0x100000` NX bound (`vmm.c`) alone -- correct while the kernel links low; it moves to image-window bounds in §3
- [x] Converted the existing test-side walkers (`test_vmm.c`, `test_cpu_security.c`) to `mm_phys_to_hhdm` + `TEST_ASSERT` (design review F1; not `pt_walk` -- `KeBugCheckEx` banned in test code)
- [/] Dedicated identity-map-disabled runtime test + absent-entry no-crash cases: BSS-ceiling-gated in-kernel -> deferred to §7 → XREF: §7 (item: "`test_highhalf.c` also covers the §9 identity-map-disabled walker exercise")
- [x] Reclaimed a page for the ceiling: `swap_temp_buf` 4 KiB static -> `pmm_alloc_contiguous(1)` via HHDM (`swap.c`, freestanding no-large-static rule); §7 retires the ceiling that forces this
- [x] Added `POST16_HHDM_WALK`/`_OK` (0xDD10/0xDD11) around the `vmm_init` cutover
- [x] Hardened the converted swap.c walkers (adversarial review): reject huge leaves, encode the swap marker before freeing, and verify the leaf still maps the captured frame; swap is dormant, SMP serialization deferred to the pager TODO
- [x] Lint check rejecting raw phys-as-pointer page-table casts outside the bootloader/`pt_walk` (design review F1 hardening): Check 45 → XREF: §7
  - Shipped under §7 (item: "`scripts/lint.sh` Check 45 refuses a pointer cast whose own operand names a masked entry or CR3"); contract in todo/answers.md Q103.
- [x] Commit: `"boot: VMM walker conversion -- page-table derefs through the HHDM helper"`

**Test checkpoint:** `=== BUILD OK ===`; `scripts/test-smoke.sh` boots to `C:\>`; full `scripts/test.sh` green. The kernel still runs LOW; this section flips the WALK pointer to the HHDM while the identity map stays live as a fallback, so behavior is unchanged and the section is independently bootable. Exercise the converted walkers (remap/unmap/destroy/split/NX-traverse/swap) with the broad identity map disabled (design review requirement) -- either host-side or, if the BSS ceiling blocks the in-kernel suite, deferred to §7's `test_highhalf.c` with a reciprocal XREF. Test on: QEMU KVM + TCG.

> **Test runner:** `scripts\debug\kernel\run-mm-tests.bat` (SUITE=mm) + `run-security-tests.bat` | converted `test_vmm.c`/`test_cpu_security.c` walkers; full suite 21420 kernel + 16 user, 0 failures; smoke boots to `C:\>`.

> **Notes:**
> - **What shipped** -- `pt_walk()` (shared non-inline HHDM walk helper, `vmm.h`/`vmm.c`) + a 20-function repo-wide walker conversion; `kernel_pml4` is now the HHDM walk pointer, the CR3 root derived via `mm_hhdm_to_phys()`.
> - **How it runs** -- cutover in `vmm_init` (POST16 `0xDD10`/`0xDD11`); the identity map stays live as a fallback so the section is independently bootable; verified KVM+TCG smoke + full `test.sh`.
> - **Downstream effects** -- unblocks §3 (linker split) and §5 (identity teardown), both of which depend on §9; Codex design + 2 adversarial adoptions (F1 absent-entry PRESENT guards, F2 `KeBugCheckEx`) in the commit message.
> - **Canonical doc** -- [`docs/infrastructure/kernel-address-space.md`](../../docs/infrastructure/kernel-address-space.md) (HHDM window + phys-vs-walk relation).
> - **Scope boundary** -- §9 owns the WALKER conversion; the dedicated identity-map-disabled test + the raw-cast lint are §7 (BSS-gated); §5 owns identity teardown + data-buffer HHDM migration.

> **Verified:** 2026-07-17 | commit `49883c1f` | 11/13 items | build OK | smoke PASS (KVM 2.9s)
> **Deferred:** [H] `swap_out`/clock PTE transaction is a preemptible TOCTOU -- verify/mark/free/publish is unlocked (reason: not-functional-today -- swap is dormant, no `swap_init`/`swap_out` production caller) -> XREF: 03-memory-concurrency/TODO-04-pager-reclaim-working-set.md §1 (item: "Serialize the `swap_out` + clock PTE transaction" at line 68)
> **Quality reviewed:** 2026-07-17 | Codex 9x (design, adversarial, consistency, perf, re-adversarial) | 2H+2M+2L fixed, 1H deferred | scope: kernel-code-quality

> [!NOTE]
> **Regression risk: HIGH.** An incomplete deref inventory or a walk-vs-load (`*_phys`) mix-up is silent until §5 retires the identity map or the next kernel-task CR3 load. Rollback: revert to walking via the identity map (the §2 HHDM install is independent and stays). Keep `scripts/test-smoke.sh` green at every step. The repo-wide walker inventory (20 functions) MUST be complete before §5 (identity teardown).

---

## 10. Tactical BSS Headroom -- Large Static Pools to Dynamic Allocation

Buy kernel-image headroom NOW, without the higher-half move. **Depends on nothing**; ships FIRST in the Implementation Order. This is the section that unparks the kernel queue: §3 (the permanent fix) is deferred awaiting an operator sequencing decision, and every ceiling-stalled section behind it is waiting on ~8 KiB. The kernel carries **~3.6 MB of static BSS**, of which ~1.5 MB sits in pools that the freestanding-kernel rule already says should be dynamic (`CLAUDE.md`: `kmalloc()` for <= 4 KB only, `pmm_alloc_contiguous()` for everything larger). Converting the single largest pool buys ~98x the headroom the stalled sections need.

> [!IMPORTANT]
> **Filed 2026-07-17 after the §7 Note was found false.** That Note asserted these conversions had already shipped ("Those conversions remain correct"); they had not -- the pools are static in tree and `git log -S` finds no conversion commit. The stale claim made the tactical path look spent, so the kernel queue was parked behind §3's operator-reserved decision instead. **The proven pattern already exists in-tree** -- §9 converted `swap_temp_buf` (4 KiB static -> `pmm_alloc_contiguous(1)` via HHDM, `swap.c`) exactly this way.

Measured BSS consumers (`build/kernel.map`, 2026-07-17; BSS end `0x7fe000` vs `USER_BASE` `0x800000` = **8 KiB headroom**):

| Symbol           |    Size | Home            | Init phase                               | Safe to convert?      |
| ---------------- | ------: | --------------- | ---------------------------------------- | --------------------- |
| `reg_value_pool` | 784 KiB | `registry.c:64` | `registry_init` (late, `boot_storage.c`) | yes -- PMM is up      |
| `klog_ring`      | 281 KiB | `klog.c:78`     | **pre-PMM** (boot-phase aware)           | NO -- see below       |
| `devices`        | 271 KiB | `xhci_dev.c:31` | `xhci_init` (phase 2) + hot-plug ISR     | not here -- see below |
| `s_atoms`        | 268 KiB | `nt_misc.c:47`  | NT init (phase 3)                        | yes -- PMM is up      |
| `reg_key_pool`   | 228 KiB | `registry.c:61` | `registry_init` (late)                   | yes -- PMM is up      |
| `devices`        | 1.4 KiB | `blkdev.c:13`   | driver registration                      | not worth it          |

- [x] Convert `reg_value_pool` (784 KiB) + `reg_key_pool` (228 KiB) in `registry.c` to frame-backed pools via `pmm_alloc_pages_hhdm` at `registry_init`; pool-index allocator unchanged, fails closed on `BOOT_FATAL` -- cleared the ceiling alone
- [x] Convert `s_atoms` (268 KiB, `nt_misc.c`) to a frame-backed table behind its existing lookup helpers; allocated once at the new `nt_misc_atoms_init()` boundary before handler publication, never lazily and never under `s_atom_lock`
- [x] **Do NOT convert `klog_ring`** (281 KiB) blind -- klog logs BEFORE `pmm_init`. Left static; the early-ring migration is owned elsewhere -> XREF: `01-boot-platform/TODO-04 §1` (item: "Boot-Phase Aware klog Init")
- [x] Re-measure the `scripts/build.sh` BSS gate and record the new headroom in the Notes -- the gate output is the acceptance evidence for this section
- [x] Leave the 1.4 KiB `blkdev.c` `devices` static -- measured `0x580`, far below the large-static bar, so converting it would add a boot-path failure mode to buy nothing (Codex design review concurred)
- [x] Leave the test fixtures (`test_env_value_too_long.big` 32 KiB, `s_bls_fixture` 36 KiB) in the measured image -- at 1280 KiB headroom the 68 KiB is immaterial, and excluding them would measure an image nobody boots
- [x] Commit: `"kernel/mm: convert large static pools to dynamic -- tactical BSS headroom"`

> [!NOTE]
> **The `devices` row was FALSE and is corrected above (2026-07-17).** This section originally attributed the 271 KiB `devices` array to `blkdev.c` and directed the conversion there. Measured from `build/kernel.map` by address delta: `blkdev.c`'s `devices[BLKDEV_MAX=16]` is **1.4 KiB** (`0x580`), while the 271 KiB symbol is a **same-named static in `xhci_dev.c`** (`devices[XHCI_MAX_DEVICES=64]`, sited between `g_usb_ccs_count` and `xhci_hid_start_polling.registered`). Following the original text would have edited the wrong subsystem and reclaimed ~0 -- the same false-claim class as the §7 Note this section was filed to correct. The xHCI table is deliberately NOT converted here: `xhci_enumerate_device()` writes `devices[]` **unlocked from ISR context** on hot-plug (`xhci.c:720-733`, already flagged INTERIM HAZARD there), so making it a pointer adds an ISR-reachable NULL window to a known-hazardous path -> XREF: `04-drivers-hardware/TODO-10-usb-stack.md §1` (item: "Convert the 271 KiB `devices[XHCI_MAX_DEVICES]` static to a frame-backed table")

**Test checkpoint:** `bash scripts/build.sh` prints `✓ BSS check` with a materially lower BSS end (expect >= 700 KiB headroom after the registry pools alone, vs 8 KiB today). Full `scripts/test.sh` green -- registry suites especially, since the pool-index allocator semantics must not change. `scripts/test-smoke.sh` boots to `C:\>`: the registry is on the boot path, so an allocation-failure regression surfaces as a boot hang, not a test failure. Test on: QEMU KVM + TCG; **bare metal**.

> **Test runner:** `scripts\debug\kernel\run-mm-tests.bat` (SUITE=mm) | 196 kernel tests, 0 failures (atom fail-closed case: SUITE=abi)

> **Notes:**
>
> - Shipped `pmm_alloc_pages_hhdm()` + `pmm_free_contiguous()` (`pmm.c`) and `mm_phys_extent_in_hhdm()` (`memmap.h`), then moved `reg_value_pool`/`reg_key_pool`, and `s_atoms` off static BSS to frame-backed storage; 9 new MM tests.
> - Allocation happens only at `registry_init` and the new `nt_misc_atoms_init()` (before the atom handlers publish) -- never lazily, never under a spinlock; see the `pmm_alloc_pages_hhdm` caller contract for why that is safe.
> - **Acceptance evidence:** BSS end `0x7fe000` -> `0x6c0000`, headroom **8 KiB -> 1280 KiB** (160x); BUILD OK, 21460 kernel + 16 user tests, smoke boots to `C:\>` in 2.87s. Codex adoptions in the commit message.
> - Unparks the ceiling-stalled kernel queue (TODO-22/23/24); the sweep collecting on it is §11, the only remaining consumer of this headroom.
> - Canonical doc: [docs/infrastructure/kernel-address-space.md](../../docs/infrastructure/kernel-address-space.md).
> - **Scope boundary:** §10 removes large statics only, not address-space layout (§7 owns the `USER_BASE` retirement). `klog_ring` stays static (`01-boot-platform/TODO-04 §1`); the 271 KiB xHCI `devices` table is `04-drivers-hardware/TODO-10 §1`.
> - Adversarial review here found that `-DKERNEL_TESTS` is unconditional (`Makefile:29`), so every test seam ships; a proposed atom-table test seam was dropped and the repo-wide half filed -> `02-kernel-core/TODO-10 §26`.

> **Verified:** 2026-07-17 | commit `000e4745` | 6/6 items | build OK | smoke PASS (KVM 2.90s), 21460 kernel + 16 user tests, BSS `0x6c0000` (1280 KiB headroom, was 8 KiB)
> **Accepted:** [H] PMM bitmap mutates without synchronization; this section adds 2 allocation sites to 10+ existing late callers (reason: pre-existing, repo-wide) -> XREF: `03-memory-concurrency/TODO-03 §1` (item: "**PMM bitmap SMP locking**" at line 103)
> **Accepted:** [H] a timed-out `boot_async_group` worker keeps running and can race a later PMM allocation (reason: degraded-boot-only window; the unlocked bitmap owns it) -> XREF: `03-memory-concurrency/TODO-03 §1` (item: "Close the timed-out-async-worker window" at line 108)
> **Accepted:** [H] `-DKERNEL_TESTS` was unconditional, so every test seam shipped in the release kernel (reason: pre-existing, build-level); the flavor MECHANISM shipped in `TODO-10 §26` 2026-07-17, leaving the proof + the unguarded TUs -> XREF: `02-kernel-core/TODO-10 §27` (item: "Add `scripts/check-release-symbols.sh`" -- the proof the seams are gone) + `02-kernel-core/TODO-10 §28` (item: "Prune `src/kernel/fs/ntfs/ntfs_test.c`, `src/kernel/fs/ixfs/ixfs_test.c`, `src/kernel/main/test_threads.c` from `C_SRCS`")
> **Accepted:** [M] the real 271 KiB `devices` static is `xhci_dev.c`, not `blkdev.c`; converting it adds an ISR-reachable NULL window to a known hot-plug hazard (reason: scope) -> XREF: `04-drivers-hardware/TODO-10 §1` (item: "Convert the 271 KiB `devices[XHCI_MAX_DEVICES]` static" at line 83)
> **Quality reviewed:** 2026-07-17 | Codex 5x (design + adversarial + consistency + perf + re-adversarial) | 3H+7M+2L fixed, 3H+2M accepted-XREF | scope: kernel-code-quality

---

## 11. Unpark the Ceiling-Stalled Kernel Queue

**Release:** 1

§10 turned 8 KiB of headroom into 1280 KiB, retiring the blocker that four TODO files are parked behind. This section is the sweep that collects on it. **No kernel code ships here** -- it is a stamp/status sweep plus the re-apply of one already-reviewed stash; each unparked section then returns to its own TODO's normal pipeline.

**This is NOT a blanket un-defer.** Several parked sections carry a SECOND, independent blocker that §10's headroom does not touch; those stay `[/]` with their remaining blocker restated. Verify each stamp before flipping it.

- [x] `TODO-24 §7` (ALPC client token): SHIPPED -- stash re-applied, re-reviewed vs the moved HEAD (4H+4M fixed incl. a same-SID impersonation escalation), 60 IPC tests, stash dropped -> XREF: `02-kernel-core/TODO-24 §7`
- [x] `TODO-23 §1-§16` (exception/SEH): un-deferred -- file blocker cleared, 16 ceiling stamps swept, IO reset to `[ ]`; §1 stash `todo23-s1-wip` = apply-then-re-verify -> XREF: `02-kernel-core/TODO-23 §1`
- [x] `TODO-22 §23` + `§25`: un-deferred -- ceiling-only stamps removed, IO rows `[/]` -> `[ ]`; design settled in-place, so each re-attempt is implementation-only -> XREF: `02-kernel-core/TODO-22 §23`
- [x] `TODO-22 §24`: KEPT `[/]` -- stamp drops the cleared ceiling half; fault-recoverable usercopy remains, sufficient alone -> XREF: `02-kernel-core/TODO-23 §13` (item: "`src/kernel/probe.c` -- implementation; `safe_return_rip` slot")
- [x] `TODO-24 §8`: KEPT `[/]` -- ceiling half dropped; the 6-word `SSDT_HANDLER` transport still cannot carry the 8-11-arg ALPC ABI, and widening it stays operator-reserved -> XREF: `02-kernel-core/TODO-24 §8`
- [x] `TODO-24 §9-§12`: ceiling half dropped per section, residual blockers restated individually -- §9 keeps the SSDT cap + §6 ABI (§7-stash dependency now satisfied); §10/§11 stay cascade-blocked; §12 carries a re-measure caveat
- [x] Re-add `test_highhalf.c`: shipped with §3 (address space, image extent and permissions, DMA translator, guards, device proofs); the §6 and §7 cases are items there -> XREF: this file §7
- [x] Run the status sweep for the THIRD pass (§13) -- not yet run; §13 only named the sections that now fit -> XREF: this file §13 (item: "Unparked what the new headroom actually admits")
  - Done 2026-11-07. 22 sections reopened in `01-boot-platform/TODO-01`, `-13`, `-14`, `-23`, `-29` and `02-kernel-core/TODO-02`, `-04`, `-09`, `-10`, `-11`, `-12`. `TODO-26` s2 and s11 were not: their stamps name other blockers.
- [ ] Give the stamped ceiling residue a home: `01-boot-platform/TODO-01` s29, `TODO-29` s20 and `02-kernel-core/TODO-10` s32 cannot reopen in place
  - Each carries both review stamps, so a bare item there is invisible (Check 23). The work: the warm-update selection tests, the `boot-trend.json` C: fallback, the `HEAP_ZERO_ON_FREE` flip and six `TEST_CAT_FS` cases. All now fit.
  - Candidates: `TODO-04 §14`, `TODO-09 §20`, `TODO-10 §32`, `TODO-11 §28`, `TODO-12 §32`, `TODO-26 §2` (the last also needs its own split decision, independent of headroom)
- [/] Run the status sweep for the FOURTH pass -- blocked until §14 lands its reclaim and names what the new headroom admits -> XREF: this file §14 (item: "Name what the new headroom admits and what it does NOT")
  - The §13 sweep above is still unrun, so these will collect together. §14's own candidate list is the starting set: `02-kernel-core/TODO-26` had all 21 of its remaining sections ceiling-blocked when §14 was filed on 2026-09-05.
- [x] Commit: `"todo: unpark the ceiling-stalled kernel queue -- TODO-22/23/24"`

**Test checkpoint:** `bash scripts/build.sh` -> `=== BUILD OK ===` with the BSS gate still passing after the §7 stash re-applies (that section is what previously tripped it). Full `scripts/test.sh` green including the 9 restored ALPC IPC cases. Test on: QEMU KVM + TCG.

> **Test runner:** `scripts\debug\kernel\run-ipc-tests.bat` (SUITE=ipc) | 326 kernel tests, 0 failures -- the re-applied TODO-24 §7 diff is the only code this section landed

> **Notes:**
>
> - **What shipped** -- a status sweep, plus the one reviewed stash: `TODO-24 §7` re-applied and SHIPPED (`992e2846` + review `abbc46a8`); TODO-23 (16 sections) and TODO-22 §23/§25 un-deferred; TODO-22 §24 and TODO-24 §8-§12 kept `[/]` with their surviving blockers restated.
> - **How it integrates** -- each unparked file now returns to its own Implementation Order; the triage oracle re-picks them because the ceiling `Deferred` stamps are gone and the IO rows reset to `[ ]`.
> - **Downstream effects** -- proves §10's headroom is real: the §7 diff that once pushed BSS to `0x801000` now builds at `0x6c2000` with ~1272 KiB spare. Two stashes remain to apply-and-RE-VERIFY: `todo23-s1-wip` (TODO-23 §1) and `s23-wip-bss-check` (TODO-22 §23, env.c/h).
> - **Not a blanket un-defer** -- `test_highhalf.c` stays `[/]`: the ceiling was only one of its blockers, and 3 of its 5 assertions still need the higher-half kernel §3 never shipped.
> - **Canonical doc:** [docs/infrastructure/kernel-address-space.md](../../docs/infrastructure/kernel-address-space.md).
> - **Scope boundary** -- §11 only changes parked STATUS and re-applies one reviewed stash; implementing each unparked section stays with its owning TODO. It does not touch the address-space layout (§3/§7) and does not re-litigate a second blocker (SSDT transport width, usercopy) the headroom never addressed.

> **Verified:** 2026-07-17 | commit `c374071b` | 7/8 items | build OK | 21504 kernel + 16 user tests | smoke PASS (KVM 2.92s) | BSS end `0x6c2000` (was `0x7fe000`)
> **Accepted:** [H] `TODO-24 §9` is parked section-wide although `NtAlpcCancelMessage` (3 args) and `AlpcBasicInformation` SetInformation (4 args) fit the existing transport and now have headroom; the oracle reads the whole section as DONE (reason: item-level restructure, owner is §9) -> XREF: `02-kernel-core/TODO-24 §9` (item: "**Split the section-level park" at line 454)
> **Accepted:** [M] `TODO-22 §24` likewise parks independent, now-runnable work (measured budget, lookup cache, the documented CAS double-free hardening) behind the usercopy blocker that only three of its items need (reason: item-level restructure, owner is §24) -> XREF: `02-kernel-core/TODO-22 §24` (item: "**Split the section-level park.**" at line 882)
> **Quality reviewed:** 2026-07-17 | Codex 3x (adversarial, consistency, perf) | 5M fixed, 1H+1M accepted-XREF | scope: N/A (TODO-only status sweep, no code)

---

## 12. Second Tactical BSS Reclamation Pass

> **Spawned-by:** root

The `0x800000` ceiling is live again and it is stopping kernel work today. MEASURED 2026-08-18 at `9b9ab5fd6`: `.bss` runs `0x56d000..0x7feea5`, `__kernel_end` page-aligns to `0x7ff000`, and there are **347 bytes** of headroom before `scripts/build.sh` fails the build. §10 bought 1280 KiB on 2026-07-17 and roughly 1.27 MiB was reabsorbed in a month, so the reclamation is a RECURRING need rather than the one-off §10 was written as. §7 owns the permanent retirement and is cascade-blocked on §3, which is operator-deferred; this section is the tactical route that depends on nothing.

**What a user hits if this is not done:** nothing ships. The failure is cascading rather than proportional, so a section either fits with room to spare or fails by a whole page with no warning: 01-boot-platform/TODO-13 §28 was implemented, design-reviewed and building clean, and was reverted purely because its mandatory unit tests moved `.rodata` across a page boundary. Every remaining kernel section in the repo is one page of `.rodata` away from the same revert.

**Why this is not §10 again and not byte-golf.** §10's nomination table is SPENT: `reg_value_pool`, `reg_key_pool` and `s_atoms` are already pointers (24 bytes apart in `.bss`). The alternative route, shortening assertion messages to claw back the ~859 bytes, degrades diagnostics to buy one page and this file already records it as a route that failed on the very next section. A single large static converted to frame-backed storage buys ~500x what the stalled sections need, using the pattern §10 and §9 already proved in tree.

Measured largest remaining `.bss` consumers (`build/kernel.map`, 2026-08-18, by address delta):

| Symbol         |    Size | Home                       | Init phase                    | Assessed?        |
| -------------- | ------: | -------------------------- | ----------------------------- | ---------------- |
| `klog_ring`    | 288,000 | `klog.c:78`                | pre-PMM                       | ruled out by §10 |
| `devices`      | 277,504 | `xhci_dev.c:31`            | phase 2 + hot-plug ISR        | ruled out by §10 |
| `tasks`        | 203,776 | `sched/task.c:69`          | scheduler core                | NO               |
| `ctrl_windows` | 180,736 | `../desktop/controls.c:20` | desktop init, late            | NO               |
| `s_recovered`  | 164,000 | `klog.c:404`               | crash recovery, post-PMM read | NO               |

- [x] Assessed all three candidates against the §10 bar before converting anything; two are RULED OUT and the reasons are recorded here rather than rediscovered.
  - The bar: allocated once after `pmm_init`, never lazily, never under a spinlock, never written from ISR context.
  - `tasks` (`src/kernel/sched/task.c:69`, 203776) is DISQUALIFIED: `schedule()` writes it from the PIT IRQ handler (`task.c:1710`) and `nm_handler` writes `tasks[current_task].fpu_used`/`.xsave_area` from #NM exception context (`task.c:639`). Worse, `sti` happens in Phase 1 (`boot_interrupts.c:473-495`) while `task_init()` runs in Phase 3 (`boot_desktop.c:99-103`), so a pointer would be NULL across every intervening tick. It also relies on BSS-zero state for an APC lock (`task.c:616-618`) and `pmm_alloc_pages_hhdm` does not zero.
  - `ctrl_windows` (`src/desktop/controls.c:20`, 180736) is DISQUALIFIED for now: `ctrl_init()` is defined but has NO caller anywhere in the tree, and static BSS is exactly what makes that survivable. The live path `gallery_open()` (`boot_desktop.c:722-724`) reaches `ctrl_create_*` -> `get_or_create_ctrl_window()` (`controls.c:54-71`), which indexes the array directly, so converting it without first wiring a fallible `ctrl_init()` would fault during boot.
  - `s_recovered` (`src/kernel/klog.c:404`, 164000) is SAFE and was converted: `klog_crash_recover()` is the sole writer, called exactly once from `boot_hw.c:575`, after `pmm_init` (`:515`), `vmm_init` (`:525`) and `heap_init` (`:561`). All reads are bounded by `s_recovered_count`, which is set to 0 at entry, so nothing depended on the array being zero-initialized.
  - Symbol-use audit, mechanical: no `sizeof(s_recovered)`, no whole-array address-of, no static assert naming it, and no compile-time consumer of its address. Only `s_recovered[i].<field>` reads and one bound-checked write, so the pointer conversion has no silent `sizeof` collapse.
- [x] Converted `s_recovered` to frame-backed storage via `pmm_alloc_pages_hhdm`, with an EXPLICIT byte count, zeroed through a local and published last, following the `reg_value_pool` conversion in `registry.c:364-378` as the reference.
  - Failure policy is DEGRADED, not `BOOT_FATAL`, which is a correction the design review forced: crash-log recovery is a diagnostic, the entries still reach serial, and the crash REGION allocation in the same function already degrades this way (`klog.c:681-687`). Halting a bootable kernel over a 41-frame contiguous run would trade a working machine for a log file.
  - The allocation sits AFTER the previous boot's crash region is located and CRC-validated, NOT at function entry. Round 1 of the adversarial review caught the alternative: that region is named only by an NVRAM variable and is not reserved in this boot's PMM bitmap, so allocating and zeroing before reading it can erase the evidence recovery exists to read, most reliably on the first boot after an upgrade.
  - An explicit physical-overlap check sits between the allocation and the zeroing, because `pmm_alloc_contiguous` only sets bitmap bits and writes no memory: an overlapping run is handed back UNTOUCHED. A boot with no prior crash now allocates nothing at all.
  - That overlap is DETERMINISTIC, not a corner case, which the kernel auditor caught: `pmm_alloc_contiguous` is a first-fit scan from frame 0 with no cursor, and the previous boot allocated its own crash region from the same scan at the same boot stage, so a single request comes back with exactly that run on the ordinary crash-then-reboot path. A naive guard would have fired every time and silently retired `crash_recovery.log`. `klog_recovered_pool_acquire` therefore HOLDS the colliding run across a second request, so first-fit steps past it, and only then hands the first one back.
  - Sized by `KLOG_RECOVERED_MAX` (799 entries, 131036 bytes, 32 frames), not by `KLOG_RING_SIZE`. The ring holds 1000 entries in RAM but a 128 KiB crash region minus its header holds 799, so the ring constant over-allocated 9 frames nothing could ever fill; the persist side already clamped to the same arithmetic.
  - The acquire step is bracketed by its own POST16 code and its degrade reports through `klog` with the previous region's address rather than a bare `serial_write`: it is the kernel's first bulk HHDM data write and it runs while the IDT is still the firmware's, so a fault there would otherwise be a silent hang attributed to the header check.
  - THIS BOOT'S crash region outranks the previous boot's disk copy: the 41-frame pool is taken before the 32-frame crash region, so under fragmentation it could have left the machine with no crash logging armed, which the old static array could not do because it consumed no PMM run. If the region allocation fails, the pool is released and the allocation retried, and that free is safe because it runs in `boot_phase0` single-CPU. The recovered entries have already reached serial by then, so the cost is the log FILE, not the evidence.
  - The pool is RETAINED for the life of the boot rather than freed after the log is written, and that is a decision, not an oversight: releasing it was implemented and reverted because `klog_crash_write_to_disk` runs in Phase 2 after `smp_init` and `pmm_free_contiguous` mutates the bitmap unsynchronized, so it would race a timed-out async storage worker. The array was static BSS before, held on every boot unconditionally, so retaining it on the rare post-crash boot is strictly better than what it replaced -> XREF: `03-memory-concurrency/TODO-03 §1` (item: "**PMM bitmap SMP locking**").
- [x] Two pure public helpers make the degraded contract assertable without calling boot infrastructure: `klog_recovered_at()` and `klog_recovered_set_ok()`.
  - `klog_recovered_at()` refuses a NULL pool, a count past capacity, and an index at or past the count; `klog_recovered_set_ok()` answers whether a set may reach the writer at all.
  - `klog_crash_write_to_disk` now checks coherence BEFORE its truncating open, and treats an in-loop accessor refusal as invariant failure rather than end-of-loop. Without that, a fired guard would fall through to the success path, report every entry as written and clear the count, destroying the evidence at exactly the moment the guard fired.
- [x] Recorded the acceptance evidence, in the §10 shape. Measured from `build/kernel.map` by address delta, same build flavor (`-DKERNEL_TESTS` on, as always).
  - BEFORE, at `9b9ab5fd6`: `.bss` `0x56d000..0x7feea5`, `__kernel_end` `0x7ff000`, headroom **347 bytes**.
  - AFTER: `__kernel_end` `0x7d7000`, headroom **167936 bytes** (41 pages). Reclaimed `0x28000` = 163840 bytes, which is the expected 40 whole pages for a 164000-byte array, so the observed figure matches the prediction rather than merely being larger.
  - Guard output UNCHANGED and unweakened: `scripts/build.sh` still prints `BSS check: kernel BSS end 0x00000000007d7000 < user base 0x800000`. The check was not relaxed by so much as a byte.
- [x] A third pass IS expected, and this is what is left in reserve for it.
  - §10 was written as a one-off and its Notes read as solved, which is why the ceiling arrived again unannounced. Naming the reserve is what makes the next recurrence cheap.
  - Reserve, in the order a third pass should consider them: `ctrl_windows` 180736 (needs a fallible `ctrl_init()` wired before `gallery_open()` first), then `tasks` 203776 (needs allocation before Phase 1 unmasks the timer, plus explicit zeroing), then the two §10 already ruled out, `klog_ring` 288000 (pre-PMM) and the xHCI `devices` 277504 (hot-plug ISR writer).
  - **CORRECTION (§14, 2026-09-05): the `tasks` entry on this line is SUPERSEDED and must not be acted on.** It contradicts this section's own assessment 22 lines above, which DISQUALIFIED the symbol rather than gating it. Treat the disqualification as authoritative. -> XREF: this file §14 (item: "Re-assessed `tasks` against §12's disqualification")
  - Below those: `pipes` 73216, `cpu_data` 63872, `s_ureap_slot` 38208, `ports` 37632, `s_bls_fixture` 36992, `glyph_cache` 36480, `s_iocp_pool` 33152. None was assessed here.
  - Trigger the next pass on HEADROOM, not on a failed build. The failure is cascading rather than proportional, so a section either fits with a page to spare or fails by a whole page with no warning: treat headroom under one page (4096 bytes) as the signal, which is roughly where §28 of `01-boot-platform/TODO-13` was reverted from.
- [x] Unparks the ceiling-stalled work -> XREF: this file §7 (item: "Re-run `01-boot-platform/TODO-13` §28 once the guard is gone").
  - The §28 diff is preserved at `.claude/state/deferred-todo13-s28.patch` and its design review is complete, so that re-attempt is apply-then-re-verify rather than a rewrite -> XREF: `01-boot-platform/TODO-13 §28` (item: "Commit: `\"tpm: crash-consistent record pairing and verified-read boot budget\"`").
  - Re-running each unparked section stays with its owning TODO; this section only removes the constraint.
- [x] Commit: `"kernel/mm: second tactical BSS pass -- reclaim a large static"`

**Test checkpoint:** `bash scripts/build.sh` prints the `BSS check` line with `__kernel_end` at least one page below `0x7ff000`, and the reported headroom is recorded in the Notes as the acceptance evidence. Full `scripts/test.sh` green, with the converted pool's owning suite specifically green rather than only the aggregate. `scripts/test-smoke.sh` boots to `C:\>`, because an allocation-failure regression in a boot-path pool surfaces as a hang and not as a failing assertion. A control proves the guard still fires: the conversion must not be accompanied by any weakening of the `scripts/build.sh` check, which stays exactly as strict as it is today. Scope: this section owns ONE tactical conversion and the headroom measurement. The permanent ceiling retirement is §7, the address-space move is §3, `klog_ring` stays with `01-boot-platform/TODO-04 §1` and the xHCI `devices` table with `04-drivers-hardware/TODO-10 §1`. Platforms: QEMU KVM + TCG; **bare metal**.

> **Test runner:** `scripts\debug\kernel\run-boot-tests.bat` (SUITE=boot) | 4 new klog suites, 0 failures -- 31341 kernel + 17 user tests overall

> **Notes:**
>
> - **What shipped** -- `s_recovered` (164000 bytes of BSS) moved to a frame-backed pool sized by the crash region at 131036 bytes, plus two pure guards (`klog_recovered_at`, `klog_recovered_set_ok`) and a coherence precondition on the disk writer's truncating open.
> - **How it integrates** -- allocation happens inside `klog_crash_recover` AFTER the previous crash region is validated, never at entry, with a physical-overlap check between the allocation and the zeroing; failure and overlap both degrade to serial-only rather than halting.
> - **Downstream effects** -- `__kernel_end` `0x7ff000` -> `0x7d7000`, headroom 347 bytes -> 167936 (41 pages), which unparks the ceiling-stalled queue; a boot with no prior crash now allocates nothing where it previously spent 40 pages permanently.
> - **Reserve for the next pass** -- `ctrl_windows` 180736 then `tasks` 203776, both needing prerequisite work named in the items above; trigger on headroom under one page rather than on a failed build. **`tasks` is SUPERSEDED: see this section's DISQUALIFIED assessment and the §14 correction.**
> - **Canonical doc:** [docs/infrastructure/kernel-address-space.md](../../docs/infrastructure/kernel-address-space.md).
> - **Replaced 2026-11-25** by [the direct-map check section](../00-infrastructure/TODO-08-automation-hardening.md): the loader hands over a reserved copy of the log, so the pool and its allocation are gone and `s_recovered` points at the copy.
> - **Scope boundary** -- ONE conversion plus its headroom measurement. The permanent ceiling retirement is §7, the address-space move is §3, and the boot-level degraded-path coverage is filed with the klog owner -> XREF: `02-kernel-core/TODO-04 §15` (item: "Cover the crash-recovery DEGRADED path at boot level").

> **Verified:** 2026-08-18 | commit `ef09a0579` | 6/6 items | build OK | `__kernel_end` 0x7ff000 -> 0x7d7000 (headroom 347 -> 167936 bytes) | 31341 kernel + 17 user tests | smoke matrix 4/4 (kvm 1+2 cpu, tcg 1+2 cpu) | lint 0 errors
> **Accepted:** [M] the boot-level DEGRADED path has no executable coverage -- allocation failure, the overlap route and the crash-region priority fallback all live inside `klog_crash_recover`, which `src/kernel/test/test_*.c` may not call (reason: infra; the `pmm_alloc_fail_next()` injector exists, the reachable CALL SITE does not) -> XREF: `02-kernel-core/TODO-04 §15` (item: "Cover the crash-recovery DEGRADED path at boot level")
> **Accepted:** [M] `pmm_free_contiguous` mutates the frame bitmap and `used_frames` unsynchronized, which is why the pool is not released on the Phase-2 success path (reason: pre-existing, repo-wide) -> XREF: `03-memory-concurrency/TODO-03 §1` (item: "**PMM bitmap SMP locking**" at line 103)
> **Quality reviewed:** 2026-08-18 | Codex 15x (design, test-coverage, adversarial x3, re-adversarial x8, consistency, perf) + kernel-quality-auditor | 5H+14M+3L fixed, 2M accepted-XREF, 1L rejected | scope: kernel-code-quality
---

## 13. Third Tactical Reclamation Pass -- the Trigger Section 12 Named Has Fired

> **Spawned-by:** root

Section 12 wrote down the condition for its own successor and then had nowhere to put it: *"A third pass IS expected, and this is what is left in reserve for it"*, with the trigger stated as *"treat headroom under one page (4096 bytes) as the signal"*. That signal has fired and nothing picks it up, because §12 is stamped `[x]` and scoped to ONE conversion, §10's nomination table is spent, and §7 (the permanent retirement) is cascade-blocked on §3, which is operator-deferred pending `todo/answers.md` Q3. This section is the recurring tactical route, and like §10 and §12 it depends on nothing.

MEASURED 2026-09-03 at `56e11533e`: `__kernel_end` page-aligns to `0x7ff000`, one page below `USER_BASE`, and `scripts/overnight/bss-headroom.py` reports per-section budgets of `.text` **95**, `.rodata` 1826, `.data` 980, `.bss` 1323 bytes. `.text` is the tightest and the constraint is cascading, exactly as §12 described.

**What a user hits if this is not done:** nothing kernel-side ships. On 2026-09-03 alone the ceiling deferred `01-boot-platform/TODO-23` §7, `01-boot-platform/TODO-29` §21, `02-kernel-core/TODO-02` §12, and `02-kernel-core/TODO-04` §14's runtime test plus the whole of its §15, §16 and §17. Each was written or designed and then reverted or parked, so the cost is paid twice: once to build the thing and once to take it back out.

**Reclaiming `.bss` buys `.text` headroom, which is the non-obvious part.** A reader seeing `.text: 95` may conclude that converting a large `.bss` array cannot help. It does: the guard tests `__kernel_end`, and the per-section budgets are all distances to the SAME page boundary, so `.text` is tight only because `.rodata` sits 95 bytes above it and a push there cascades `.data` and `.bss` up a whole page onto `0x800000`. Move a large static out of `.bss` and `__kernel_end` drops a page or more, after which `.text` can grow by that page plus its current 95.

**Reserve, in the order §12 left it** (sizes from `build/kernel.map`, 2026-08-18):

| Symbol         |    Size | Home                       | What must land first                                               |
| -------------- | ------: | -------------------------- | ------------------------------------------------------------------ |
| `ctrl_windows` | 180,736 | `../desktop/controls.c:20` | a fallible `ctrl_init()` wired before `gallery_open()` reaches it  |
| `tasks`        | 203,776 | `sched/task.c:69`          | allocation before Phase 1 unmasks the timer, plus explicit zeroing |
| `klog_ring`    | 288,000 | `klog.c:78`                | it is written pre-PMM; ruled out by §10 on that ground             |
| `devices`      | 277,504 | `xhci_dev.c:31`            | a hot-plug ISR writes it; ruled out by §10 on that ground          |

Below those, none assessed: `pipes` 73216, `cpu_data` 63872, `s_ureap_slot` 38208, `ports` 37632, `s_bls_fixture` 36992, `glyph_cache` 36480, `s_iocp_pool` 33152.

> **Complexity verdict, recorded at filing time so it is not re-derived:** `section-manifest.py` returns `SPLIT-RECOMMENDED` (7 work items, 5 subsystems) with a waiver required. That is a signal, not a verdict on the shape: §12 shipped as ONE section with the same profile, because the items are a single conversion plus the assessment and acceptance evidence that make it reviewable, not five independent pieces of work. Re-run the check before implementing and make the call then; if it still recommends a split, the natural seam is assessment-and-measurement first, conversion second.

- [x] Re-measured the reserve against the CURRENT `build/kernel.map` at `56e11533e` before choosing, rather than acting on the 2026-08-18 sizes.
  - Sizes held: `ctrl_windows` was still 180,736 bytes at `src/desktop/controls.c:20` (`CTRL_MAX_WINDOWS * sizeof(struct ctrl_window)`), still top of the reserve table and still the only candidate whose stated prerequisite ("a fallible `ctrl_init()` wired before `gallery_open()` reaches it") was concretely actionable in one section.
- [x] Assessed `ctrl_windows` against the §10 bar and it PASSES, unlike its §12 disqualification (which was "no caller anywhere in the tree", not an SMP hazard).
  - `ctrl_init()` had a doc comment ("call once at boot") but genuinely zero callers -- confirmed dead code, so there was no pre-existing writer to race. It is now called exactly once, from `boot_desktop.c` Phase 3, after `desktop_init()` and before `gallery_open()`.
  - No ISR or ISR-adjacent writer touches `ctrl_windows`: mouse/keyboard input reaches controls only through `ctrl_handle_mouse()`/`ctrl_handle_key()`, called from the compositor's synchronous event loop, never from an interrupt handler.
  - `pmm_alloc_pages_hhdm` does not zero, so the conversion adds an explicit `memset(cw, 0, bytes)` plus a per-slot `focused_id = -1` init loop (the array's original static-BSS invariant was `focused_id` implicitly 0, but the struct's `int focused_id` field means "no control focused" is `-1`, not `0` -- the old code relied on an explicit reset in `get_or_create_ctrl_window()` rather than the zero value, so this is preserved exactly, not newly introduced).
  - Symbol-use audit, mechanical: no `sizeof(ctrl_windows)`, no whole-array address-of (`&ctrl_windows`), no static assert naming it, no compile-time consumer of its address. Only 6 usage sites, all `ctrl_windows[i].field` / `ctrl_windows[handle]` indexing, so the pointer conversion has no silent `sizeof` collapse.
  - Codex adversarial review (round 1) found `ctrl_init()` itself was NOT concurrency-safe against a hypothetical second caller (no ordering guarantee if two CPUs both raced the dead-code path before boot wiring existed) -- fixed with a 3-state atomic CAS machine (`CTRL_INIT_UNINIT` -> `CTRL_INIT_INITIALIZING` -> `CTRL_INIT_READY` via `atomic_cmpxchg`/`atomic_set`/`atomic_read`), so a second concurrent `ctrl_init()` call now no-ops instead of double-allocating or racing the readiness check.
  - Re-adversarial (round 2, both the re-adversarial and test-coverage dispatches independently converged on the same defect) found the OOM-recovery test's cleanup used `ctrl_destroy()`, which only tombstones a control's TYPE and leaves `cw->active`/`cw->count` set -- the test-created control on window_handle 0 would have survived into production boot with the slot "in use". Fixed: cleanup uses `ctrl_destroy_all(0)` instead, with an assertion that a post-cleanup control gets id 0 (proving the pristine reset). Test-coverage review also found the CAS guard itself had zero direct coverage (both existing tests only exercise UNINIT->degraded->UNINIT->READY, never a repeat call while READY) -- added `test_ctrl_init_idempotent_when_ready`, asserting a repeat `ctrl_init()` call stays READY, allocates no second pool (`pmm_get_used_frames()` unchanged), and leaves an existing control's text intact.
  - Post-ship review pipeline (round 3: adversarial + consistency + perf Codex, plus a `kernel-quality-auditor` pass) found `ctrl_test_reset_for_fault_injection()` freed the pool BEFORE un-publishing `ctrl_init_state` -- the inverse of `ctrl_init()`'s own publish-last order, so a reader between the free and the unpublish would see `READY` over already-freed frames. Fixed: un-publish (NULL the pointer, zero phys/pages, `atomic_set` to `UNINIT`) now runs first, and the free uses captured locals after. Also fixed a klog `%u` argument passed as `uint32_t` where the format consumer reads `va_arg(ap, uint64_t)` (repo convention is an explicit `(uint64_t)` cast, confirmed against `elf.c`'s identical pattern) and added `TEST-SIDE-EFFECT-ALLOWED` markers to the 3 tests that call `ctrl_init()` directly, since it is a desktop-only, idempotent-by-design, degrade-not-halt init outside the hook's enumerated boot-critical list -- a review-judgment call per the policy doc's opt-out, not a hook violation.
- [x] Converted `ctrl_windows` to frame-backed storage via `pmm_alloc_pages_hhdm`, following the `s_recovered` conversion in `klog.c` and the `reg_value_pool` one in `registry.c:364-378`.
  - Explicit byte count (`CTRL_MAX_WINDOWS * sizeof(struct ctrl_window)`), zeroed through the local `cw` before publishing the global pointer, publication word (`ctrl_windows`) stored LAST after `atomic_set(&ctrl_init_state, CTRL_INIT_READY)`'s predecessor state.
  - Failure policy is DEGRADED, not halt: `ctrl_init()` klogs `LOG_ERROR` and leaves `ctrl_init_state` at `CTRL_INIT_UNINIT` on OOM, matching the diagnostic-vs-load-bearing distinction §12 established. `ctrl_ready()` (new accessor) reports the outcome; `gallery_open()` now checks it up front instead of silently opening a non-functional dialog (Codex adversarial finding: the old code ignored every `ctrl_create_*()` -1 return and unconditionally logged "Control Gallery opened").
  - `get_ctrl_window()` and `get_or_create_ctrl_window()` both gate on `ctrl_ready()` first, so a degraded pool returns -1/NULL from every lookup path rather than dereferencing a NULL `ctrl_windows`.
- [x] Recorded the acceptance evidence, §10/§12 shape, from `build/kernel.map`, same build flavor (`-DKERNEL_TESTS` on).
  - BEFORE, at `56e11533e`: `.text` budget **95** bytes, `.rodata` 1826, `.data` 980, `.bss` 1323 (`__kernel_end` page-aligned to `0x7ff000`).
  - AFTER the `ctrl_windows` conversion: `__kernel_end` `0x7d4000`, per-section budgets `.text` 179023, `.rodata` 177458, `.data` 177108, `.bss` 177939 -- a reclaim of `0x7ff000 - 0x7d4000` = `0x2b000` = 176,128 bytes (43 pages), against a 180,736-byte array (44.13 pages); the extra ~0.13 page is accounted for by the pre-conversion page rounding already borrowing partway into the freed range, so the observed reclaim is the predicted whole-page count.
  - Guard output unchanged and unweakened: `scripts/build.sh` still prints the same `BSS check` line shape; the check itself was not touched.
- [x] Swept dead test registrations as the cheap secondary source. Found and removed 12, not the 2 the 2026-09-03 note anticipated.
  - All 12 were `test_suite_register_cat(...)`-registered functions with a genuinely empty body (mechanically verified: brace-balanced empty or comment-only), so each reported PASS while asserting nothing: `test_boot_perf_header_magic` (`test_boot_init.c`), `test_tls_constants` / `test_tls_expansion_post_codes` / `test_auxv_constants` (`test_peb_teb.c`), `test_mbr_gpt_constants` (`test_vfs.c`), `test_mdmp_signature` / `test_mdmp_version` / `test_mdmp_processor_arch` (`test_crashdump.c`), `test_filetime_ticks_per_second` (`test_nt_types.c`), `test_alpc_max_message_length` (`test_alpc.c`), `test_ixfs_magic_value` / `test_ixfs_version` (`test_ixfs.c`).
  - Removing the 12 functions plus their registration call sites moved `.text` from 179023 to 179503 bytes (480 bytes) and `.rodata` from 177458 to 177730 (272 bytes); small next to the pool conversion, but free and it makes the suite count honest -- `PASS: 32852 kernel + 17 user-mode tests passed` held exactly, unchanged, because the removed functions asserted zero conditions and contributed zero to that count either way.
  - Consistency Codex review (round 2) found 3 of the 12 were named, with concrete claims, by other TODOs' own checklist evidence: `TODO-31` §13 (item: "Unit test: `test_mbr_gpt_constants`") and `TODO-11` §12/§13's "6 TLS unit tests"/"9 auxv suites" counts. `test_mbr_gpt_constants` stays removed -- its claim was already covered by `_Static_assert`s two items up in the same `TODO-31` section, so a runtime dup would be tautological (Gate 10); `TODO-31` §13's item was rewritten to say so. `test_tls_constants` and `test_tls_expansion_post_codes` were REIMPLEMENTED in `test_peb_teb.c` with real derived-value/uniqueness assertions, restoring both `TODO-11` counts -- no `TODO-11` edit was needed.
  - `test_auxv_constants` was first reimplemented as 13 `TEST_ASSERT_EQ(AT_X, literal)` calls, then `scripts/lint.sh` Check 6 flagged every one as the same tautological-constant pattern already tracked as legacy debt in `test_exec.c` -- an external-ABI literal echoed against itself is still a compiler-already-enforces-it check, same as an internal one. Rewritten to assert pairwise distinctness across the 13 `AT_*` codes this codebase actually pushes into the auxv array, which is the real, previously-uncovered invariant (a collision would silently overwrite one entry's value with another's when `task_exec()` builds the vector).
- [x] Unparked what the new headroom actually admits, and said what it does NOT.
  - At 177,108 bytes of the tightest (`.data`) budget, every section this file's own reserve table and the parked-elsewhere XREFs name (each blocked by a fraction of ONE page, 95-347 bytes) now fits with over 400x the headroom that stalled them. This item names them; re-applying each preserved diff/patch and re-running its own build+test+review cycle is the actual unpark work and stays owned by §11's sweep -> XREF: this file §11 (item: "Unpark the ceiling-stalled kernel queue").
  - `02-kernel-core/TODO-04-system-logging.md` §14 (item: "Add the RUNTIME regression test driving the renderer at 7/8/9/10-digit `sec` values with guard bytes") -- now fits; not yet re-applied.
  - `02-kernel-core/TODO-09-x86-64-architecture.md` §20 (item: "`topology_init()` consume `per_cpu_data.core_type`") -- preserved diff re-measured at a full page against 95 bytes; now fits with room to spare; not yet re-applied.
  - `02-kernel-core/TODO-10-kernel-security-hardening.md` §32 (`HEAP_ZERO_ON_FREE` flip + 6 `TEST_CAT_FS` regression cases, patch at `.claude/state/deferred-TODO-10-kernel-security-hardening-s32-tests.patch`) -- now fits; not yet re-applied.
  - `02-kernel-core/TODO-11-peb-teb-user-abi.md` §28 (item: "Add an SMP regression test for TEB-published-without-kernel_gs_base", patch at `.claude/state/deferred-TODO-11-peb-teb-user-abi-s28.patch`) -- now fits; not yet re-applied.
  - `02-kernel-core/TODO-12-native-api-ssdt.md` §32 (tail-pack path, variable-length `unveil_entry`, ACCESS_MASK enforcement) -- now fits; not yet re-applied.
  - `02-kernel-core/TODO-26-power-management.md` §2 (S1 idle integration) -- now fits on headroom, but SPLIT-RECOMMENDED (7 items) still applies independent of the ceiling, so this one needs a split decision before re-attempt, not just a re-apply.
  - None of the above is re-implemented BY this item; that re-application, its own build/test verification, and its own review pass are §11's job, tracked per-item there.
- [x] Stated plainly: a FOURTH pass IS expected, and the reserve for it is named below (see Notes).
- [x] Commit: `"kernel/mm: third tactical reclamation pass -- buy a page of headroom"`

**Test checkpoint:** `bash scripts/build.sh` prints the `BSS check` line with `__kernel_end` at least one page below `0x7ff000` and the headroom recorded in the Notes. Full `scripts/test.sh` green, with the converted pool's owning suite green in its own right rather than only in the aggregate. `scripts/test-smoke.sh` boots to `C:\>`, because an allocation-failure regression in a boot-path pool surfaces as a hang rather than a failing assertion, and `scripts/test-smoke-matrix.sh` if the candidate is touched during boot. A control proves the guard still fires and was not relaxed by a byte. Scope: ONE conversion plus the headroom measurement; the permanent retirement stays §7, the address-space move stays §3, and the unpark sweep stays §11. Platforms: QEMU KVM + TCG; **bare metal**.

> **Test runner:** `scripts\debug\kernel\run-desktop-tests.bat` (SUITE=desktop) + `run-abi-tests.bat` (SUITE=abi) | 3 new ctrl_init suites + 3 reimplemented ABI suites, 0 failures -- 32863 kernel + 17 user tests overall

> **Notes:**
>
> - **What shipped** -- `ctrl_windows` (180,736 B) moved to a `pmm_alloc_pages_hhdm` pool, guarded by an atomic CAS (`ctrl_init_state`) + `ctrl_ready()`; plus a 12-function dead-test sweep (all empty-bodied, all previously PASS-on-nothing).
> - **How it integrates** -- `ctrl_init()` is now actually called (never was before), wired into `boot_desktop.c` Phase 3 before `gallery_open()`, which now checks `ctrl_ready()` first instead of opening a non-functional dialog on OOM.
> - **Downstream effects** -- `__kernel_end` `0x7ff000` -> `0x7d4000`, `.text` 95 -> 178735 bytes (post-fix-loop; still 176962+ headroom on the tightest section); unparks the ceiling-stalled queue named above; `PASS: 32863 kernel + 17 user-mode`, 0 failures throughout every fix round.
> - **Reserve for the next pass** -- **SUPERSEDED by §14.** This line names `tasks` 203776 B (`sched/task.c:69`) as next "needing its §12-recorded prerequisites", but §12 DISQUALIFIED that symbol (PIT IRQ handler writer, plus a Phase 1 / Phase 3 ordering gap) and only its reserve line softened it. Do not nominate `tasks`. The corrected menu is §14's.
> - **Canonical doc:** [docs/infrastructure/kernel-address-space.md](../../docs/infrastructure/kernel-address-space.md).
> - **Scope boundary** -- ONE conversion plus headroom measurement and the test sweep; re-applying unparked sections is §11's job, not this section's.

> **Verified:** 2026-09-03 | commit `67e7ca12c` | 8/8 items | build OK | `__kernel_end` 0x7ff000 -> 0x7d4000 (headroom 95 -> 178735 bytes .text) | 32863 kernel + 17 user tests | smoke matrix 4/4 (kvm 1+2 cpu, tcg 1+2 cpu) | lint 0 errors
> **Quality reviewed:** 2026-09-03 | Codex 7x (design, adversarial x2, re-adversarial, test-coverage, consistency, perf) + kernel-quality-auditor | 1H+6M+2L fixed, 0 open | scope: kernel-code-quality + desktop-code-quality

---

## 14. Fourth Tactical Reclamation Pass -- Reclaim the Test-Only Statics

> **Spawned-by:** root

§13 reclaimed 176,128 bytes on 2026-09-03 and set its own successor's trigger: *"trigger the fourth pass on headroom under one page, same signal §12 set"*. MEASURED 2026-09-05 at `ad84efa84`: `scripts/overnight/bss-headroom.py` reports per-section budgets of `.text` 1359, `.rodata` **2**, `.data` 964, `.bss` 1235 bytes, with `__kernel_end` page-aligned back to `0x7ff000`. The trigger has fired. Two days of kernel work spent the entire §13 reclaim, which is the measured refill rate this section should assume rather than treat as an anomaly.

**What a user hits if this is not done:** nothing kernel-side ships, again. At 2 bytes of `.rodata` no kernel section can add a single string literal, test name or const table, and the link fails rather than warning. Verified 2026-09-05 against `02-kernel-core/TODO-26`: every one of its 21 remaining sections is a kernel-code section and none is implementable at this ceiling, on top of the sections §13 already recorded as ceiling-deferred on 2026-09-03.

**The reserve handed forward is unsafe as written and must be re-derived, not inherited. The contradiction ORIGINATES in §12, not §13.** §12 assessed `tasks` (203,776 B, `sched/task.c:69`) and DISQUALIFIED it at line 532, then listed it in its own reserve at line 554 as merely "needs allocation before Phase 1 unmasks the timer, plus explicit zeroing", and repeated that softer framing in its Notes at line 571. §13 inherited §12's reserve wording rather than inventing it. So a reader following the reserve chain reaches a nomination that the same section's assessment had already refused, and converting `tasks` on that wording would put a NULL pointer under the PIT IRQ handler. The disqualification is the correct half and it still holds against this tree.

**Scope was SPLIT on the manifest's own verdict rather than waived.** `section-manifest.py` returns `SPLIT-RECOMMENDED` (7 work items, 6 subsystems, `waiver_required`). §13 waived the same verdict and shipped one section; this pass does not, because the natural seam here is real and cheap: the test-only statics carry NO production code path, while a pool conversion changes live kernel behaviour. Reclaiming the test statics is a strictly-safer, self-contained unit that buys enough headroom on its own. The `pipes` conversion is therefore §15, not an item here.

**Corrected candidate menu, measured from `build/kernel.map` at `ad84efa84` on 2026-09-05** (gap-derived sizes; `tasks` reproduces §12's recorded 203,776 exactly, which is the control that the method is reading real extents):

| Symbol            |   Size | Home                                | Verdict                                                   |
| ----------------- | -----: | ----------------------------------- | --------------------------------------------------------- |
| `klog_ring`       | 288000 | `klog.c:78`                         | ruled out by §10: written pre-PMM                         |
| `devices`         | 277504 | `xhci_dev.c:31`                     | ruled out by §10: hot-plug ISR writer                     |
| `tasks`           | 203776 | `sched/task.c:69`                   | DISQUALIFIED by §12, not merely gated; see the item below |
| `pipes`           |  73216 | `src/kernel/ipc/pipe.c:25`          | production pool: split out to §15                         |
| `cpu_data`        |  64000 | per-CPU data                        | unassessed; expect an ISR/boot-order disqualification     |
| `s_ureap_slot`    |  38208 | --                                  | unassessed                                                |
| `s_bls_fixture`   |  36992 | `test/test_boot_entry_parser.c:428` | TEST-ONLY: reclaimed here                                 |
| `ports`           |  37632 | --                                  | unassessed                                                |
| `glyph_cache`     |  36480 | --                                  | unassessed                                                |
| `s_iocp_pool`     |  33152 | --                                  | unassessed                                                |
| `s_parse_block`   |  32784 | `test/test_env.c:2470`              | TEST-ONLY: reclaimed here                                 |
| `g_cap_subs`      |  32768 | `test/test_knf.c:600`               | TEST-ONLY: reclaimed here                                 |
| `env_test_bigval` |  32016 | `test/test_env.c:61`                | TEST-ONLY: reclaimed here                                 |

**The four test statics are ALREADY a ceiling workaround, which is why they are the right target.** Each was made a shared file-scope buffer specifically to survive this gate, and two say so in their own comments: `test_boot_entry_parser.c:426-427` records *"two function-local statics cost 72 KB of test-build BSS and push the image over the 0x800000 user-base ceiling. Sharing reclaims 36 KB"*, and `test_env.c:59-60` records *"BSS-collision gate rejects the image, so the cases share this buffer"*. Sharing was the cheap half of the fix; moving them off `.bss` entirely is the rest of it, and it costs the production image nothing because none of these bytes serves production code.

- [x] Re-measured the whole reserve against the CURRENT `build/kernel.map` at `ad84efa84` before choosing, rather than acting on the recorded sizes.
  - The sizes above are gap-derived from adjacent symbol addresses, which over-attributes trailing anonymous data to the preceding symbol. That is accurate for large `.bss` arrays (the `tasks` control matches §12's independently recorded figure to the byte) and is NOT reliable for `.rodata`, where anonymous string literals dominate. Do not carry any `.rodata` figure into a decision without re-deriving it.
- [x] Re-assessed `tasks` against §12's disqualification: it STANDS, and §13's reserve wording is corrected above rather than carried forward.
  - §12 line 528 is explicit: `schedule()` writes it from the PIT IRQ handler (`task.c:1710`), `nm_handler` writes `tasks[current_task].fpu_used`/`.xsave_area` from #NM exception context (`task.c:369`), `sti` happens in Phase 1 (`boot_interrupts.c:473-495`) while `task_init()` runs in Phase 3 (`boot_desktop.c:99-103`) so a pointer would be NULL across every intervening tick, and it relies on BSS-zero state for an APC lock (`task.c:616-618`) while `pmm_alloc_pages_hhdm` does not zero.
  - Either confirm the disqualification stands and correct the reserve wording, or, if the boot-order prerequisite is genuinely landable, say so as its OWN section rather than smuggling a scheduler boot re-order into a tactical reclamation pass.
- [x] Moved the four test-only statics off `.bss` without weakening a single assertion: `s_bls_fixture` (36,992), `s_parse_block` (32,784), `g_cap_subs` (32,768), `env_test_bigval` (32,016).
  - Total is 134,532 bytes of `.bss` (declared sizes; the symbol-gap figures in the table above sum to 134,560) that existed solely to run tests. The vehicle is the repo's own `TEST_SCRATCH_KBUF` (`include/kernel/test/scratch.h`), not a hand-rolled allocation: it already routes by size (`kmalloc` at or below 4 KB, `pmm_alloc_contiguous` above), registers its free through `test_add_action` so cleanup fires on assertion-induced early return, and asserts plus returns on OOM. Using it made all four of the design review's recommendations fall out of an existing reviewed primitive.
  - The capacity constants are explicit (`ENV_TEST_BIGVAL_SZ`, `ENV_PARSE_BLOCK_SZ`, `KNF_CAP_SUBS_BYTES`) because `sizeof` on the converted pointer collapses to 8. The design review caught this at `test_env.c:66-68`, where the fill helper would have written seven bytes instead of 32,000 and every large-environ case would have passed over a tiny value.
  - Allocate lazily on first use and release at a defined point, so a suite that never runs pays nothing. `pmm_alloc_pages_hhdm` does not zero: reproduce each buffer's existing initial state explicitly rather than inheriting BSS-zero.
  - Preserve the sharing invariants the current comments record, notably `test_env.c`'s *"any case that mutates it restores it"* single-threaded contract. If a buffer becomes dynamically allocated, the restore contract still has to hold across cases.
  - An OOM path in a test must FAIL the test loudly, never silently skip it. A reclaim that converts a real assertion into a no-op on allocation failure is a coverage regression wearing a headroom win.
- [x] Confirmed the reclaim did not weaken the suites that own these buffers, by CONTROL rather than by inspection.
  - `SUITE=boot` 6138, `SUITE=abi` 2170, `SUITE=knf` 234, each green in its own right, plus the aggregate.
  - The count did not fall, and this was MEASURED rather than argued: the change was stashed, the tree rebuilt and the full suite re-run to get a true baseline of **33,889**, against **33,895** with the change. The delta is exactly +6, one `TEST_ASSERT_NOT_NULL` per scratch site, so no assertion was lost. A stamp elsewhere in the corpus reads 33,871; that is an older commit, and taking it as the baseline would have manufactured a +24 discrepancy out of nothing.
- [x] Recorded the acceptance evidence, §10/§12/§13 shape, from `build/kernel.map` in the same build flavor (`-DKERNEL_TESTS` on).
  - BEFORE at `ad84efa84`: `__kernel_end` page `0x7ff000`, budgets `.text` 1359, `.rodata` **2**, `.data` 964, `.bss` 1235; `tightest: .rodata`, `tight: true`.
  - AFTER: `__kernel_end` page `0x7df000`, budgets `.text` 131551, `.rodata` 134898, `.data` 132036, `.bss` 131667; `tightest: .text`, `tight: false`.
  - Reclaim `0x7ff000 - 0x7df000` = `0x20000` = **131,072 bytes, exactly 32 whole pages**.
  - Reconciled against DECLARED sizes, which are NOT the table's symbol gaps: `s_bls_fixture` 36,980 (`sizeof(boot_entries_parse_result_t)`), `s_parse_block` 32,783 (`ENV_VALUE_MAX` 32,767 + 16), `g_cap_subs` 32,768 (4,096 pointers), `env_test_bigval` 32,001, total **134,532 bytes**. The gap figures in the table above sum to 134,560 because they absorb inter-symbol padding; the two totals are NOT interchangeable and only the declared one belongs in an acceptance claim.
  - The reconciliation closes exactly, and it needs BOTH sides to do so: the conversion removed 134,532 bytes of `.bss` and ADDED 4,100 bytes of `.text`/`.rodata` (six `TEST_SCRATCH_KBUF` call sites with their assertion strings, the capacity constants, the `memset` calls, three `extern` declarations, and the KNF handle fix). Net image shrink 130,432 bytes, and `__kernel_end` `0x7feb2d` - 130,432 = `0x7dedad`, which is the measured value to the byte.
  - Page-aligned, that is `0x7ff000` -> `0x7df000` = **32 pages = 131,072 bytes** of usable headroom. Note the headroom EXCEEDS the net shrink, because the old end sat 2,861 bytes into its page with only 1,235 bytes of slack left.
  - **The removal side alone does NOT predict the result, and two review rounds were spent learning that.** Subtracting 134,532 from the old end predicts `0x7ddda9`, page `0x7de000`, i.e. 33 pages -- one more than was observed. A reclamation pass that budgets only what it deletes will over-predict by whatever its own new code costs. An earlier draft of this bullet claimed a 0.13-page residue copied from §13's wording and then a 3,460-byte residue left unattributed; the consistency leg rejected both. Predict with removed-minus-added, and state the added side.
  - The guard was not touched: `scripts/build.sh` prints the same `BSS check` line shape, now reading `kernel BSS end 0x00000000007df000 < user base 0x800000`. The control that matters here is the stash-and-rebuild above, whose effect the probe demonstrably saw (a different `__kernel_end` and a different test total), rather than a mutation the compiler could fold away.
- [x] Named what the new headroom admits and what it does NOT, and handed the re-application to §11 rather than doing it here.
  - ADMITS: 131,551 bytes on the tightest section, against the 95-347-byte fractions that stalled the parked work. All 21 remaining `02-kernel-core/TODO-26` sections (§12-§25, §27, §29, §33-§36, §39) now fit on headroom, as do the §11 sweep candidates `TODO-04` §14, `TODO-09` §20, `TODO-10` §32, `TODO-11` §28 and `TODO-12` §32.
  - Does NOT admit: anything needing the address-space move itself (§3, §7, and the three `test_highhalf.c` assertions §11 keeps parked), and it does not clear a NON-ceiling blocker. `TODO-26` §2 still needs its own split decision, and the sections deferred on absent ACPI namespace evaluation or an absent hibernation write path are untouched by headroom.
  - Naming them is this section's job; re-applying each preserved diff and re-running its own build, test and review cycle stays §11's. -> XREF: this file §11 (item: "Run the status sweep for the FOURTH pass")
- [x] Stated the reserve for a FIFTH pass plainly, with each entry's VERDICT rather than a bare size, and the same under-one-page trigger.
  - §13's handoff failed because it recorded a size and a soft blocker where §12 had recorded a disqualification. The corrected menu is the table above, and every entry now carries a verdict.
  - FIFTH PASS, in order: `pipes` 73,216 (`src/kernel/ipc/pipe.c:25`) is ALREADY SCOPED as §15 and is the next move; then `cpu_data` 64,000, `s_ureap_slot` 38,208, `ports` 37,632, `glyph_cache` 36,480 and `s_iocp_pool` 33,152, all UNASSESSED and each needing the §10 bar walked before it is touched. `klog_ring`, `devices` and `tasks` stay DISQUALIFIED and must not be re-proposed without clearing the specific hazard recorded against each.
  - The four test-only statics are SPENT: there is no comparable test-only `.bss` left, so the fifth pass necessarily converts production state and carries a real failure mode. Trigger stays headroom under one page.
- [x] Commit: `"kernel/test: fourth tactical reclamation pass -- move the test-only statics off .bss"`

**Test checkpoint:** `bash scripts/build.sh` prints the `BSS check` line with `__kernel_end` at least one page below `0x7ff000` and the headroom recorded in the Notes. Full `scripts/test.sh` green with `SUITE=boot`, `SUITE=abi` and `SUITE=knf` each green in their own right and the aggregate assertion count not lower than before. `scripts/test-smoke.sh` boots to `C:\>`. A control proves the guard still fires. Scope: the four test-only statics plus the measurement and the reserve correction; the `pipes` pool conversion is §15, the permanent retirement stays §7, the address-space move stays §3, and the unpark sweep stays §11. Platforms: QEMU KVM + TCG.

> **Test runner:** `scripts\debug\kernel\run-boot-tests.bat` (SUITE=boot) + `run-abi-tests.bat` (SUITE=abi) + `run-knf-tests.bat` (SUITE=knf) | 6138 + 2170 + 234 kernel tests, 0 failures -- 33895 kernel + 17 user tests overall

> **Notes:**
>
> - **What shipped** -- four test-only statics (134,532 B declared) moved off `.bss` onto per-case `TEST_SCRATCH_KBUF` allocations, plus a partial-failure handle leak fixed in the KNF subscriber-cap case.
> - **How it integrates** -- no production code path changed; the vehicle is the existing `include/kernel/test/scratch.h` primitive, whose `test_add_action` registration frees each buffer on the suite drain, including after an assertion-induced early return.
> - **Downstream effects** -- `__kernel_end` `0x7ff000` -> `0x7df000`, `.rodata` budget 2 -> 134,898 bytes, tightest section now `.text` at 131,551; unparks all 21 remaining `TODO-26` sections and the §11 sweep candidates. `PASS: 33895 kernel + 17 user-mode` against a measured 33,889 baseline, the +6 being one scratch assertion per site.
> - **Reserve for the next pass** -- `pipes` 73,216 is scoped as §15; the test-only source is now SPENT, so the fifth pass necessarily converts production state. Trigger stays headroom under one page.
> - **Canonical doc:** [docs/infrastructure/kernel-address-space.md](../../docs/infrastructure/kernel-address-space.md).
> - **Scope boundary** -- the four test statics plus measurement and the reserve correction; the `pipes` conversion is §15, the permanent retirement stays §7, the address-space move stays §3, and the unpark sweep stays §11.

> **Verified:** 2026-09-05 | commit `a82ffff35` | 8/8 items | build OK | `__kernel_end` 0x7ff000 -> 0x7df000 (`.rodata` budget 2 -> 134,898 bytes, tightest now `.text` 131,551) | 33895 kernel + 17 user tests (measured baseline 33889, delta +6 = one scratch assertion per site) | SUITE=boot 6138 / abi 2170 / knf 234 | smoke PASSED 2.530s | lint 0 errors
> **Deferred:** [L] RESOLVED 2026-09-05 in §16 -- all 26 `boot_entries_parse_result_t` STACK locals moved onto `TEST_SCRATCH_KBUF`; measured 27 over-limit frames -> 1, largest 37,016 B -> 3,944 B. -> XREF: this file §16 (item: "Retired all 26 `boot_entries_parse_result_t` STACK locals")
> **Deferred:** [L] RESOLVED 2026-09-05 in §16 -- the cast is gone; `test_scratch_alloc` routes through `pmm_alloc_pages_hhdm()` and frees the recorded physical base. -> XREF: this file §16 (item: "Decided: it DID block the charter, and is now routed through the HHDM")
> **Deferred:** [L] RESOLVED 2026-09-05 in §16 -- `s_cap_val` converted to `TEST_SCRATCH_KBUF`; `.bss` is no longer the tightest section. -> XREF: this file §16 (item: "Reclaimed `s_cap_val`")
> **Quality reviewed:** 2026-09-05 | Codex 10x (design, adversarial x3, re-adversarial, test-coverage, consistency x2, perf x2) + kernel-quality-auditor + concurrency-evidence-mapper | 3M+5L fixed, 3L deferred, 1L rejected, 0 open | scope: kernel-code-quality

---

## 15. Fifth Tactical Reclamation Pass -- Convert the `pipes` Pool

> **Spawned-by:** §14 (split)

The production half of the fourth-pass candidate menu, split out of §14 on `section-manifest.py`'s `SPLIT-RECOMMENDED` verdict. §14 reclaims test-only `.bss` and touches no production code path; this section converts one live kernel pool and therefore carries a different failure mode, a different review surface, and a different rollback.

**Run EARLY rather than on the trigger, and that is a deliberate departure worth stating.** §12 set the successor trigger at "headroom under one page" and §14 bought 32 pages, so the trigger had NOT fired when this section ran. It ran anyway because §14 measured the refill rate in the same breath: *"Two days of kernel work spent the entire §13 reclaim, which is the measured refill rate this section should assume rather than treat as an anomaly."* At that rate the §14 reclaim is spent inside two days, and waiting for the trigger means meeting the ceiling MID-SECTION again -- which is the failure §14 documents in its own opening, where written-and-designed work was reverted twice over. Converting on a quiet tree, with a full review surface and a clean rollback, is strictly cheaper than converting under a link failure.

`pipes` (`src/kernel/ipc/pipe.c:25`, `static pipe_t pipes[PIPE_MAX]`, 73,216 bytes) is the largest `.bss` consumer not already disqualified: `klog_ring` and `devices` were ruled out by §10 (pre-PMM writer, hot-plug ISR writer) and `tasks` by §12 (PIT IRQ handler writer, plus a Phase 1 / Phase 3 ordering gap). It is referenced from exactly one translation unit, which bounds the symbol-use audit to a single file.

- [x] Assessed `pipes` against the §10 bar before converting anything. Verdict: **QUALIFIED**, with two mandatory conditions that the conversion had to carry.
  - **No ISR or ISR-adjacent writer.** `pipe_write`/`pipe_read` block on `sem_wait` (`pipe.c:100,146`), which is structurally impossible from an interrupt handler, so those two cannot be ISR-reachable even in principle. The remaining entry points reach the pool only from syscall or kthread context: `ob_file.c:269` (`pipe_create`), `ob_file.c:177,230` and `nt_syscall.c:341,464` (read/write), and `ob_file.c:28,45` (`pipe_close` via `file_on_close`/`file_on_delete` under `ObDereferenceObject`). Unlike `tasks`, nothing here is written from the PIT handler or #NM. This is the bar's decisive question and `pipes` passes it.
  - **Init ordering: PASSES, but only after removing a lazy path the old code had.** `pipe_init()` runs at `boot_desktop.c:238` in Phase 3, well after PMM comes up in Phase 1, and its caller already treats `BOOT_FATAL` as halt and `BOOT_DEGRADED` as degraded, so a frame-backed failure policy had a call site waiting for it. But `pipe_create()` ALSO carried `if (!pipe_inited) pipe_init();` -- an allocation on a call path reached once the scheduler is live, which `pmm.h`'s caller contract forbids in as many words (*"Never allocate lazily on a call path"*). Condition one: delete that path and refuse instead.
  - **Symbol-use audit: CLEAN.** `pipes` appears only inside `pipe.c` (14 references, all `pipes[i]` / `&pipes[i]`). No `sizeof(pipes)`, no whole-array address-of, no `_Static_assert` naming it, no external linkage, so the pointer conversion could not silently collapse a `sizeof`. Condition two came out of the same audit: `pipe_write`/`pipe_read`/`pipe_close` indexed the pool with NO init check at all, which was harmless over zeroed BSS (`in_use == 0` returned -1 by accident) and is a NULL dereference over a pointer. What was an accident had to become the contract.
- [x] Converted `pipes` to frame-backed storage via `pmm_alloc_pages_hhdm`, following the `ctrl_windows` conversion §13 shipped and the `reg_value_pool` one at `registry.c:364-378`.
  - Explicit byte count (`(uint64_t)PIPE_MAX * sizeof(pipe_t)`), `memset` through the local, then `pipes_phys`/`pipes_pages`/`pipes` published and `atomic_set(READY)` stored LAST as the release.
  - **The whole initial invariant WAS just `in_use = 0`**, which the section asked to be recorded either way: the old body set only that field and relied on BSS-zero for the rest, because `pipe_create()` assigns every other field of a slot at the moment it claims it. An all-zero pool therefore reproduces the previous initial state exactly, with no field needing a non-zero reconstruction the way `ctrl_windows` needed `focused_id = -1`.
  - Failure policy is DEGRADED, not halt: `klog(LOG_ERROR, "ipc", ...)` and back to `UNINIT` (not a terminal failed state) so a later retry can succeed, with `pipe_ready()` as the readiness accessor that all four entry points gate on.
  - **The test-only reset REFUSES while any slot is claimed, which is where the `ctrl_windows` precedent stops transferring.** Release/acquire publication orders visibility, not storage lifetime: a thread already parked inside `pipe_read()` -> `sem_wait()` holds a `pipe_t *` into the frames, and un-publishing does not drain it. The adversarial leg found the concrete precursor -- `test_ipc.c` returned without joining a successfully-created worker when the OTHER `kthread_create` failed, stranding a reader that was harmless over static `.bss` and a use-after-free once the pool is freed.
  - **The obvious repair for that precursor was WRONG, and round 2 is what established it.** Closing the write end and joining the started reader looks like the clean fix and can hang the entire test boot instead: `sem_wait()` checks `count` and registers the waiter non-atomically (`semaphore.c:29-45`), so a reader preempted between those two steps misses the permit the close publishes, blocks with no writer left to signal it, and the join never returns. That lost-wakeup window is a real pre-existing defect with two open owners and is NOT this section's to close -> XREF: `03-memory-concurrency/TODO-06 §15` (item: "Commit: `\"sched: wait/wake transaction locking -- close the lost-wakeup window in all wait primitives\"`") + `03-memory-concurrency/TODO-08 §11` (item: "**Semaphore + event atomicity**").
  - **So the shipped shape is strand-and-refuse, which needs no scheduler change.** The failure path leaves the pipe CLAIMED and the reader parked; the reset then refuses to free a pool with a claimed slot, and the OOM case RETURNS on that refusal instead of merely recording it. Returning is load-bearing: `TEST_ASSERT_EQ` calls `_test_assert_eq()` and carries on, so continuing past a refused reset would arm `pmm_alloc_fail_next()` against a still-READY pool, have `pipe_init()` return `BOOT_OK` without consuming the injection, mutate slot 0 of the LIVE pool, and leave the unspent injection to fail an unrelated later allocation. A stranded reader now costs one loudly-failed test rather than a use-after-free or a hung boot.
  - **Round 3 found the same class once more, in the reinit case, and it is worth naming as a class rather than three incidents.** `TEST_ASSERT_EQ` records and carries on, so a PREREQUISITE written as an assertion does not stop the test: a failed `pipe_create()` left `fds` uninitialized and the case then fed stack garbage to `pipe_write`/`pipe_read`/`pipe_close` as a pipe id. The bounds check makes that safe from an overrun but not from an in-range hit on a slot the test does not own. Every prerequisite in both new cases now returns; only genuine RESULTS are left as bare assertions. That is why the assertion delta is +12 rather than the +16 an earlier draft recorded -- the prerequisites became failure-only guards, and the delta was re-measured after every round rather than adjusted on paper. It moved with each one (+16 claimed, then 15, 13, 12 measured), which is the whole argument for re-measuring.
  - **The step-13.5 re-adversarial pass found the reset's own admission window, and closing it is a reordering rather than a lock.** The quiescence scan originally ran while the state still advertised READY, which establishes nothing: `pipe_create()` on another CPU could pass the gate and claim a slot the loop had already walked past, and the frames would then be freed underneath it. Admission is now withdrawn BEFORE the scan and restored on refusal, so a refused reset leaves the subsystem exactly as it found it.
  - One window is left open ON PURPOSE and is recorded at `pipe.c` rather than merely here: a caller that passed `pipe_ready()` before admission was withdrawn and has not yet set `in_use` is invisible to both the gate and the scan. Closing it needs an admission refcount or a lock taken by every pipe operation -- on `pipe_write`/`pipe_read`, which already run a per-BYTE `sem_wait`/`mutex_lock` loop. Paying a production hot-path cost to harden a `KERNEL_TESTS`-only helper is the wrong trade, and the reviewer recorded its own finding as a source-derived interleaving that the sequential test does not exercise. What makes the residual safe is the calling context, not the code: `boot_tests_run()` is a sequential BSP-only suite with no concurrent pipe user in flight.
  - **The post-ship review hardened the reset twice more, and the second time caught the first fix being wrong.** Round one replaced the bare `atomic_set` withdraw with a CAS `READY -> UNINIT`, which reads like taking a token and is not: `UNINIT` is precisely the state `pipe_init()`'s own CAS accepts, so it withdrew consumers and in the same instruction invited an initialiser to allocate a replacement pool over the one being freed, with the restore-on-refusal then clobbering that initialiser's `INITIALIZING`. Round two CASes `READY -> INITIALIZING` and holds it through the whole scan and teardown, publishing `UNINIT` only after `pmm_free_contiguous()` returns. `INITIALIZING` excludes both populations, which is what the first attempt only appeared to do.
  - Also corrected: the zeroing extent no longer narrows a `uint64_t` byte count through `(uint32_t)`; the ordering comment no longer credits the release store with ordering the stores that come AFTER it; and the file header no longer reads as a whole-file SMP clearance, since the pool's own slot bookkeeping is still unlocked.
  - Second-init guard is the atomic state machine, not a plain flag, per §13. It also FIXED a latent bug rather than merely preventing a new one: `pipe_init()` is documented idempotent, but the old body re-zeroed `in_use` for every slot, so a second call silently marked every LIVE pipe free while its holders kept their ids -- and `test_ipc.c:125` makes exactly that second call, after `boot_desktop.c:238` already ran. A repeat call is now a no-op reporting the state it found.
- [x] Recorded the acceptance evidence and the reserve for a SIXTH pass, same shape as §14.
  - BEFORE at `cd209c757`: `__kernel_end` `0x7dedad`, page `0x7df000`, budgets `.text` 131535, `.rodata` 134898, `.data` 132036, `.bss` 131667; tightest `.text`.
  - AFTER: `__kernel_end` `0x7cdfad`, page `0x7ce000`, budgets `.text` 203775, `.rodata` 203618, `.data` 201668, `.bss` 200787; tightest now `.bss` at **200,787 bytes**.
  - Those AFTER budgets are from the FINAL build and were re-measured after EVERY review round, not carried forward. The first green build read `.text` 204271 / `.rodata` 203778, and the review rounds then read 203887, 203839, 203807, 203791 and finally 203775 -- the consistency leg caught a stale pair THREE separate times, including once where the smoke and lint evidence had been taken before the last code correction. `.rodata` moved TWICE (203778 -> 203666 -> 203618), which an earlier draft of this very sentence got wrong while correcting a different stale figure; `.data`, `.bss`, `__kernel_end` and the reclaim never moved at all. The rule this section paid for repeatedly: re-measure after the LAST edit, not after the last edit you remember. `__kernel_end`, the reclaim and the four-page-aligned figures never moved across any of them, which is the useful distinction: the ENDPOINT is stable and the per-section budget tracks whatever the last edit did to `.text`. Quote a budget from the build you are shipping.
  - Reclaim `0x7df000 - 0x7ce000` = `0x11000` = **69,632 bytes, exactly 17 whole pages**, which is the section checkpoint's bar met exactly rather than comfortably.
  - **RAW shrink and PAGE-ALIGNED reclaim are two different numbers and must be recorded separately.** RAW: `0x7dedad - 0x7cdfad` = `0x10E00` = **69,120 bytes**, the movement of the actual last `.bss` symbol. ALIGNED: `0x7df000 - 0x7ce000` = `0x11000` = **69,632 bytes**, the movement of the page-rounded `__kernel_end` that the guard and the headroom budget both use. The 512-byte difference is trailing slack inside the final page, which shrank from 595 bytes (`0x7df000 - 0x7dedad`) to 83 (`0x7ce000 - 0x7cdfad`); `69,120 + 512 = 69,632` closes it. Only the ALIGNED figure is usable headroom, and only the RAW figure reconciles against code size.
  - **The first draft of this bullet got exactly that wrong and the consistency leg caught it**, asserting `0x7dedad - 69,632 = 0x7cdfad` (it is `0x7cddad`) by subtracting the aligned reclaim from the raw endpoint. §14 recorded that a reclamation pass which budgets only what it deletes will over-predict; this is the adjacent error, mixing the two units, and it is worth naming separately because the arithmetic looks self-consistent right up until the endpoints are checked.
  - **Removed-minus-added, in RAW units.** Removed 73,216 bytes of `.bss` (declared, not gap-derived: `PIPE_MAX` 16 x `sizeof(pipe_t)` 4,576, and the runtime `klog` in the OOM test prints that same 73216 from the compiler's own computation). Raw shrink 69,120, so the change ADDED **4,096 bytes** net: the readiness accessor, four guards, the CAS init, the quiescence-checked test reset, and two new test cases with their assertion strings.
  - That 4,096 is a measured RESIDUAL (`73,216 - 69,120`), and it is deliberately NOT split across `.text`/`.rodata`/inter-section padding here. Deriving a per-section split needs section headers from a build of the PRE-section tree, which this pass did not take, and the run may not manufacture one by rebuilding over its own receipts. An honest residual beats an attribution nobody measured -- which is the same rule §14 applied when it refused to carry a `.rodata` figure derived from symbol gaps.
  - **The control is the before/after pair, and its effect is one the probe demonstrably saw.** The guard at `scripts/build.sh:401-412` is unchanged and its refusal branch (`BSS_END -ge USER_BASE` -> `BUILD FAILED`, `scripts/build.sh:405-411`) is intact; across the two builds it read two DIFFERENT extents (`0x7df000`, then `0x7ce000`) and printed the same `BSS check` line shape, so it is measuring a live symbol rather than restating a constant. Note precisely what this does and does not prove: it proves the probe tracks the change, NOT that the refusal branch executes -- manufacturing an over-ceiling image would require editing `user/user.ld` or `scripts/build.sh`, and the latter is receipt surface the run may not touch.
  - **Reserve for a SIXTH pass, each entry with its verdict.** `cpu_data` 64,000 (expect a per-CPU/boot-order disqualification -- assess before touching), `s_ureap_slot` 38,208, `ports` 37,632, `glyph_cache` 36,480, `s_iocp_pool` 33,152, all UNASSESSED and each needing the §10 bar walked first. `klog_ring`, `devices` and `tasks` stay DISQUALIFIED and must not be re-proposed without clearing the specific hazard recorded against each. `pipes` is now SPENT, and so is the test-only source §14 exhausted, so the sixth pass has no cheap candidate left: every remaining entry converts production state. Trigger stays headroom under one page, with the same early-run licence this section took if the refill rate makes waiting more expensive than acting.
- [x] Commit: `"kernel/ipc: fifth tactical reclamation pass -- convert the pipes pool"`

**Test checkpoint:** `bash scripts/build.sh` prints the `BSS check` line with `__kernel_end` at least 17 pages below its pre-section value. Full `scripts/test.sh` green with `SUITE=ipc` green in its own right. `scripts/test-smoke.sh` boots to `C:\>`, because an allocation-failure regression in a pool the boot path touches surfaces as a hang rather than a failing assertion. A control proves the BSS guard still fires. Scope: ONE pool conversion plus its measurement; the three test-side items §14 deferred here were split out to §16. Platforms: QEMU KVM + TCG.

> **Test runner:** `scripts\debug\kernel\run-ipc-tests.bat` (SUITE=ipc) | 391 kernel tests, 0 failures (measured on the final tree, not derived) -- 33907 kernel + 17 user tests overall

> **Notes:**
>
> - **What shipped** -- `pipes` (73,216 B) moved off `.bss` to a frame-backed pool behind an atomic three-state init, plus a readiness gate at all four entry points and the removal of a lazy allocation the PMM contract forbade.
> - **How it integrates** -- no caller changed. Every access site already read `pipes[i]`, which is identical syntax over a pointer; `boot_desktop.c:238` already routed `BOOT_DEGRADED` into the degraded-subsystem path, so the new failure mode landed on a call site that was waiting for it.
> - **Downstream effects** -- `__kernel_end` `0x7df000` -> `0x7ce000` (17 pages), headroom 131,535 -> 200,787 bytes, tightest section now `.bss`. `PASS: 33907 kernel + 17 user-mode` against the 33,895 baseline, the +12 being exactly the 8 + 4 UNCONDITIONAL assertions the two new cases add (the rest are prerequisite guards and a recovery retry, which fire only on failure and so are not counted).
> - **Two behaviour changes to know about** -- `pipe_create()` on an un-initialized pool now returns -1 instead of lazily initializing, and a repeat `pipe_init()` no longer resets live pipes. Both are the fix, not a side effect; the second closes a silent free-every-live-pipe bug that `test_ipc.c:125` was triggering on every test boot.
> - **Canonical doc:** [docs/infrastructure/kernel-address-space.md](../../docs/infrastructure/kernel-address-space.md).
> - **Scope boundary** -- ONE pool conversion plus its measurement; the test-side residue is §16, the permanent retirement stays §7, the address-space move stays §3, and the unpark sweep stays §11.

> **Verified:** 2026-09-05 | commit `db0fc9ac5` | 4/4 items | build OK | `__kernel_end` 0x7df000 -> 0x7ce000 (17 pages; headroom 131,535 -> 200,787 bytes, tightest now `.bss`) | 33907 kernel + 17 user tests (measured baseline 33895, delta +12) | SUITE=ipc 391 | smoke PASSED 2.750s | lint 0 errors
> **Accepted:** [H] `pipe_create()` scans for a free slot (`pipe.c:216-219`) and claims it (`:232`) with no lock, so two ring-3 callers on different CPUs can be handed the same pipe id (reason: pre-existing production semantics; a CAS-based claim changes pipe allocation and needs its own review, not a drive-by inside a reclamation pass) -> XREF: `03-memory-concurrency/TODO-09 §11` (item: "Make the slot claim atomic")
> **Accepted:** [M] `count`, `read_open`, `write_open` and `in_use` are read outside `p->lock` while `pipe_write()` mutates `count` under it, so `pipe_read()`'s EOF logic runs on unsynchronised reads (reason: same class as the above and pre-existing; the fix is a `pipe_t` locking decision) -> XREF: `03-memory-concurrency/TODO-09 §11` (item: "Bring `pipe_t`'s state fields under `p->lock`, or make each one atomic")
> **Accepted:** [M] the new degraded state reaches ring 3 as `STATUS_INVALID_HANDLE` on a valid handle, and pool-degraded vs table-full collapse to one `-1` that `nt_syscall.c:1614-1616` maps to `STATUS_NO_MEMORY` (reason: fixing it is a syscall status-code change, out of scope for a `.bss` reclamation) -> XREF: `03-memory-concurrency/TODO-09 §11` (item: "Give the failure paths distinguishable status codes end to end")
> **Accepted:** [M] `PIPE_MAX` 16 is a machine-wide cap with no per-process accounting, so one runaway caller starves every other process (reason: capacity is an anonymous-pipe design decision this section only made fail harder around) -> XREF: `03-memory-concurrency/TODO-09 §11` (item: "Decide whether `PIPE_MAX` 16 with a fixed 4 KiB `PIPE_BUF_SIZE`")
> **Accepted:** [M] the per-byte `pipe_write()` loop breaks the POSIX `PIPE_BUF` write-atomicity guarantee, so two writers interleave a sub-4096-byte write (reason: fixing it means a bulk copy under one lock acquisition, which is the same edit as the locking decision above) -> XREF: `03-memory-concurrency/TODO-09 §11` (item: "Restore the POSIX `PIPE_BUF` write-atomicity guarantee, or state explicitly that it is not offered")
> **Accepted:** [H] Phase 3 does not guarantee exclusive PMM access -- a timed-out `boot_async_group` worker keeps running and can race this allocation (reason: pre-existing and repo-wide; `pmm.h:56-72` states a caller cannot code around it, and §10 already accepted the identical window for three shipped conversions) -> XREF: `03-memory-concurrency/TODO-03 §1` (item: "Close the timed-out-async-worker window" at line 108)
> **Quality reviewed:** 2026-09-05 | Codex 19x (design, adversarial x6, re-adversarial x3, consistency x6, perf x6) + kernel-quality-auditor + concurrency-evidence-mapper + parity-research-analyst + review-evidence-mapper | 1H+4M+5L fixed, 1H+3M accepted-XREF, 1H accepted (PMM window), 1M rejected, 0 open | scope: kernel-code-quality

---

## 16. Test-Side Residue of the Fourth Pass -- `s_cap_val`, the 36 KB Stack Locals, and the Scratch Cast

> **Spawned-by:** §15 (split)

The three items §14 deferred into §15, split back out on `section-manifest.py`'s `SPLIT-RECOMMENDED` verdict for §15 (6 work items, 5 subsystems, `waiver_required`). The seam is the one §14 itself used and named: converting a live kernel pool changes production behaviour and carries an OOM failure mode, while these three touch test-only storage and a test-only allocator. Mixing them puts a `.bss` win and a scheduler-adjacent IPC change under one review surface and one rollback, which is exactly what §14 declined to do.

**None of the three is gated on headroom.** §14 bought 32 pages, so this section is not a reclamation pass and must not be justified as one: `s_cap_val` is 8,192 bytes (consistency, not capacity), the stack locals never touched `.bss` at all, and the scratch cast is a correctness question this file is chartered to answer. They are here because §14 shipped a file into an internally inconsistent state and filed the residue honestly.

- [x] Reclaimed `s_cap_val` (8,192 B) -- a per-case scratch buffer now, so `.bss` is no longer the tightest section.
  - `TEST_SCRATCH_KBUF(cap_buf, ENV_CAP_VAL_SZ)` in `test_env_block_size_cap` (`src/kernel/test/test_env.c:2457`). The capacity is an explicit constant because `sizeof` on the scratch pointer collapses to 8.
  - Same `TEST_SCRATCH_KBUF` route as its three converted siblings, same explicit-capacity constant (`sizeof` on the converted pointer collapses to 8), same loud-failure-on-OOM rule: a reclaim that turns an assertion into a no-op is a coverage regression wearing a headroom win.
- [x] Retired all 26 `boot_entries_parse_result_t` STACK locals onto scratch buffers. NOT an image-size item: these never touched `.bss`.
  - `src/kernel/test/test_boot_entry_parser.c`, matching the two `s_bls_fixture` cases §14 converted in the same file, so it is no longer internally inconsistent about where a 36 KB fixture lives.
  - There are 26 of them (`boot_entries_parse_result_t r;`, first at line 77). Each is roughly 4.5x `TASK_STACK_SIZE` (`include/kernel/sched/task.h:98`, 8192) and is safe ONLY because the test runner executes on the 256 KiB loader boot stack (`BL_KSTACK_SIZE`). Moving these suites onto a kthread, or landing two such locals in one frame, puts the frame straight through the stack guard page.
  - §14 converted the two `s_bls_fixture` cases in the same file to scratch buffers, so the file is now internally inconsistent about where a 36 KB fixture lives; the same `TEST_SCRATCH_KBUF` route fixes these.
  - MEASURED with `-Wframe-larger-than=1024` on the real compile line, before and after: **27 frames over the limit -> 1**, largest **37,016 B -> 3,944 B** (an 89% cut). The one remaining frame is `boot_entries_parse` itself, which this section did not touch; every test frame now sits under the limit, so the deepest chain fell from ~40,960 B to 3,944 B.
- [x] Decided: it DID block the charter, and is routed through the HHDM rather than deferred -- no raw phys-as-pointer cast remains in the test allocator.
  - `test_scratch_alloc` calls the shared `pmm_alloc_pages_hhdm()` (`src/kernel/mm/pmm.c:620`) and records the physical base in its sidecar for the free path.
  - Raised by the §14 audit as a cross-cutting observation rather than a defect: the cast matches ~20 other sites in the tree (`nvme.c:305`, `nvme.c:756`, xHCI) and is today's norm. It matters HERE because §14 moved four more test fixtures onto exactly the phys-equals-virt assumption that §3 and §5 exist to break, so the scratch allocator is now on the higher-half migration's critical path rather than beside it.
  - Routed through the HHDM helper, the way §9 routed the VMM walkers. Reused `pmm_alloc_pages_hhdm()` rather than hand-rolling the gate: it already validates the WHOLE extent (`mm_phys_extent_in_hhdm`), not just the base, and releases the entire run on rejection. The free path uses the RECORDED physical base, never `mm_hhdm_to_phys(ctx)`, whose 0-means-failure return `pmm_free_frame` could not tell from a real frame. §5 keeps the identity-map teardown; this removes one more consumer standing in its way. -> XREF: this file §9, this file §5
- [x] Gave the scratch allocator's own diagnostics a separate klog tag (`KLOG_TAG_SCRATCH`, `src/kernel/test/scratch.c:37`) instead of logging them under `"TEST"`, so a test can suppress the expected warning without discarding its own failures.
  - Raised by the re-adversarial round and CONFIRMED at file:line before fixing: this section's new cases run as `TEST_CAT_BOOT`, so `s_current_tag` is `"TEST"` (`test_runner.c:1404`), the runner emits assertion FAILURES as `klog(LOG_ERROR, test_tag(), ...)`, and `klog_suppress_begin` demotes the tag to `LOG_FATAL`. Suppressing `"TEST"` to silence one expected warning would therefore have thrown away that case's own failure message, actual/expected values and file:line, leaving a bare count.
  - Took the separate-tag route over the reviewer's other suggestion (a saved `LOG_ERROR` threshold) because the latter means parameterising `klog_suppress_begin`, which other suites share; the tag change is local to test-only code. Applying it also caught a SECOND case the review did not name: the record-table exhaustion test deliberately trips the table-full warning and was emitting it unsuppressed.
  - Both halves proved by control rather than argued: an intentionally broken assertion in that case now prints with its message and actual value (`got 8409`), where the old suppression discarded it, and the expected `unknown ptr` warnings still leak 0 times into the log.
- [x] Converted `s_bt_val` (8,192 B, `src/kernel/test/test_env.c`) too -- the twin static the fourth pass's sweep missed, two functions below `s_cap_val` and structurally identical.
  - Found by the post-commit kernel-quality audit, which is the point of running it: the section had claimed the file's 8 KiB test-only statics were dealt with while an identical one survived in the same file. Both suites refill the buffer completely, so a per-case allocation each is exactly equivalent to the shared static.
- [x] Synced the scratch allocator's HEADER contract to what it now does (`include/kernel/test/scratch.h`), and stated that the PMM route hands back a DIRECT-MAP address that must never be passed where a physical one is required.
  - The header still documented `pmm_alloc_contiguous` and "uses raw physical pages", which is precisely the behaviour this section retired -- the file a caller actually reads was describing the bug. Also corrected a `mode` field the sidecar never had, reconciled the two comments that disagreed about whether the record table and the action stack share a bound, and reordered the swap-with-last to publish the surviving record before retiring the slot.
- [x] Commit: `"kernel/test: retire the fourth pass's test-side residue"`

**Test checkpoint:** `bash scripts/build.sh` OK with the `BSS check` line no higher than its pre-section value. Full `scripts/test.sh` green with `SUITE=boot` and `SUITE=abi` each green in their own right and the aggregate assertion count not lower than before, since every item here touches a test fixture and a silent coverage loss is the failure mode. `scripts/test-smoke.sh` boots to `C:\>`. Scope: test-side storage and the scratch allocator's addressing decision only; no production code path. Platforms: QEMU KVM + TCG.

> **Test runner:** `scripts\debug\kernel\run-boot-tests.bat` (SUITE=boot) + `run-abi-tests.bat` (SUITE=abi) | 26 converted parser cases, the new zero-before-validation case, and 5 new scratch-allocator cases (HHDM membership, non-LIFO phys preservation, record-table exhaustion, routing boundary, foreign/NULL/repeat free) and the two `s_bt_val` conversions the review added; full suite 33973 kernel + 17 user, 0 failures; smoke matrix 4/4 legs.

> **Notes:**
> - **What shipped** -- the three items §14 filed as residue, plus three review-found repairs: `s_cap_val` and 26 `boot_entries_parse_result_t` stack locals moved onto `TEST_SCRATCH_KBUF`, and `test_scratch_alloc` re-routed off its raw phys-as-pointer cast.
> - **How it integrates** -- the scratch allocator now calls the shared `pmm_alloc_pages_hhdm()` and frees the recorded physical base, so every PMM-backed test fixture in the tree reaches its buffer through the direct map instead of the identity map.
> - **Downstream effects** -- one fewer consumer blocking §5's identity-map teardown; `.bss` is no longer the tightest section; the largest frame in the parser TU fell 37,016 B -> 3,944 B, so these suites are safe to move off the 256 KiB loader boot stack.
> - **Measurement, not inspection** -- frame counts came from `-Wframe-larger-than=1024` on the real compile line before and after, and Codex reproduced both numbers independently; the assertion count rose 33907 -> 33973 (+66), so nothing was silently dropped. Two claims were proved by CONTROL rather than argued: dropping `phys` from the swap-with-last failed exactly its two intended assertions and showed the precise 16-frame leak (8409 vs 8393), and breaking an assertion under the new klog tag proved the failure text is still readable where the old tag swallowed it.
> - **Canonical doc:** [docs/infrastructure/kernel-address-space.md](../../docs/infrastructure/kernel-address-space.md).
> - **What the review found beyond the section** -- the post-commit audit surfaced a repeated-top-level-key buffer overflow in the boot-entry parser (disk-sourced input, writes past a fixed 64-entry array). Production pre-EBS boot code and out of this section's scope, so it is filed with its owner rather than fixed here.
> - **Scope boundary** -- test-side storage and the scratch allocator's addressing decision only; no production path changed. The ~20 other raw phys-as-pointer sites (`nvme.c`, xHCI) stay with §5, the permanent ceiling retirement stays §7, and the address-space move stays §3. One test-coverage finding was ACCEPTED, not fixed: the extent-rejection cleanup path needs a seam in `memmap.h` -> XREF: this file §7 (item: "Cover the post-allocation extent-rejection cleanup in the HHDM page allocator").

> **Verified:** 2026-09-05 | ship commit `5445e921e` + the review-fix commit that carries this stamp (the `s_bt_val` conversion and the guard/comment repairs live in the latter, so every measurement below is taken on THAT tree, not on the ship commit alone -- the ship commit alone reports 33971) | 6/6 items | build OK | 27 over-limit frames -> 1, largest 37,016 B -> 3,944 B (`-Wframe-larger-than=1024`, reproduced independently by Codex) | 33973 kernel + 17 user tests (baseline 33907, +66, no assertion lost) | SUITE=boot 6172 / abi 2171 green in their own right | smoke matrix 4/4 legs | lint 0 errors | `.bss` no longer the tightest section, headroom 209,698 B
> **Accepted:** [H] `boot_entries_parse()` accepts a REPEATED top-level `entries` key: `idx` and `all_ids_count` are block-scoped and reset per occurrence while `out->entry_count` does not, so a second array writes past the fixed 64-entry `entries[]` (reason: production pre-EBS boot code outside this test-side section, needing its own review and boot validation) -> XREF: `01-boot-platform/TODO-07-boot-entry-store-menu-policy.md` §19 (item: "Reject a repeated top-level key outright, which is the fix that also closes the sibling holes rather than patching one symptom")
> **Accepted:** [M] `src/kernel/env.c:309` still casts a `pmm_alloc_contiguous` result straight to a pointer, the production twin of the cast this section retired test-side (reason: production code and one of ~20 such sites, which the identity-map teardown owns as a single inventory) -> XREF: this file §5 (item: "Convert the remaining raw phys-as-pointer consumers before the map is retired")
> **Quality reviewed:** 2026-09-05 | Codex 18x (design, adversarial x6, re-adversarial x2, test-coverage, consistency x4, perf x4; 2 adversarial legs crashed in the reviewer sandbox and were re-dispatched) + kernel-quality-auditor + concurrency-evidence-mapper | 6M+8L fixed, 2 accepted, 0 open | scope: kernel-code-quality

---

## 17. Sixth Tactical Reclamation Pass -- the Shared Test `boot_info` Off `.bss`

> **Spawned-by:** root
> **User impact:** integrating the PE loader core (TODO-07 section 4, 2026-12-01) took the kernel image end to `0x802000`, past the `0x800000` firmware floor, so the build refused every image and no section could ship.

The shared unit-test `boot_info` (`s_fixture`, 28,696 B, `src/kernel/test/boot_info_fixture.c`) was the largest test-only static left in `.bss`. Every user reaches it through `test_boot_info_fixture()`, so moving its storage changes no call site.

- [x] `test_boot_info_fixture()` takes whole PMM frames through the direct map (`pmm_alloc_pages_hhdm`) on first use and keeps them for the boot; the pointer is published with a compare-exchange.
  - Measured: image end `0x802000` -> `0x7fb000` (BSS check OK, 20 KiB headroom).
- [x] An allocation failure is logged at `LOG_ERROR` before the NULL return, never silent.
- [x] The usermode-launcher reap cases' six-slot synthetic task table (38,976 B) moves to frames taken at suite registration; a missing table fails its cases.
  - Measured after the environment-block integration: image end `0x800000` (no headroom) -> `0x7f7000`.
  - Both tables are zeroed on allocation: the PMM frames are not, and the suites were written against zeroed `.bss`.
- [x] Commit: `"kernel/test: the shared test boot_info leaves .bss"`

**Test checkpoint:** `bash scripts/build.sh` OK with `BSS check: kernel image end 0x7fb000`; the full `scripts/test.sh` run passes every suite that uses `TEST_BOOT_INFO`.

> **Test runner:** `bash scripts/test.sh QUIET=1` (38,713 assertions; the six `TEST_BOOT_INFO` suites pass)
> **Verified:** 2026-12-01 | commits `4eb9b2e9a`, `fabcfa942` and the reap-table follow-up | 4/4 items | build OK at image end `0x7fb000`; full suite: the only failure was the PE load test's cross-case ownership, fixed in the same change
> **Quality reviewed:** 2026-12-01 | no Codex pass: a test-only storage move behind an unchanged accessor, verified by the build's BSS check and the full suite | the permanent fix stays [§3](#3-linker-vmalma-split--higher-half-jump) and [§7](#7-retire-the-0x800000-user_base-ceiling--bss-guard)

## 18. Seventh Tactical Reclamation Pass -- the Test Suite Table Off the Image

> **Spawned-by:** root
> **User impact:** integrating the boot handoff body-integrity work (01-boot-platform TODO-01 section 23, 2026-12-02) took the kernel image end to `0x804000`, past the `0x800000` floor, so the build refused every image and no section could ship.

The unit-test suite table (`g_test_state.suites`, 4,096 slots of 24 bytes, 98,352 B with its counters) was the largest test-only object left in the image, and it sat in `.data` because the state is statically initialised. Only `test_suite_register_cat()` and `test_runner_run()` index it, both after `test_runner_init()`.

- [x] `test_runner_suite_table()` takes whole PMM frames through the direct map (`pmm_alloc_pages_hhdm`) once per boot, zeroes them, and publishes them in `g_test_state.suites` before any suite registers.
  - Measured: image end `0x804000` (refused) -> `0x7ec000` (80 KiB headroom).
- [x] No table: `test_runner_init()` logs `LOG_ERROR` and registers nothing, and a registration without a table is refused with its suite name, never a write through NULL.
  - Plan and round review: the missing table counts one failure after the `[COUNT]` trailer, so the verdict reports it while the per-suite trace still sums to its trailer.
- [x] Harness test: the table is in the direct map (first and last slot), taken once, and holds every registered suite.
  - Plan review: the test saves the published pointer before calling the accessor, and checks every counted slot's name and callback.
  - Round review: a second harness suite refuses the frames (`pmm_alloc_fail_next`) and asserts no table is published and a registration is refused.
  - Rounds 2-5: a refused table and a fixture without frames join the setup tally, which `test_runner_close_counts` folds into the verdict after emitting COUNT-END (a SUITE= filter cannot hide them); the probe records that the trailer was emitted before the fold. Rounds 6-7: `test_runner_setup` owns the init decision and a refused fixture is shown to register nothing.
  - Round 8: its findings were the shared loader and receipt ones, fixed under 01-boot-platform/TODO-03 section 25 round 29 and TODO-01 section 23 round 6.
  - Round 9: no finding in this section's own code; the shared loader and receipt findings are fixed under TODO-03 section 25 round 30 and TODO-01 section 23 round 7.
  - Round 10: the PMM test frees only frames it owns, probes the lock with a bounded acquire, and the scans release the lock between chunks (03-memory-concurrency/TODO-03 section 1).
  - Round 11: contiguous scans claim frames as they go (one chunk of work per lock hold, broken runs given back in steps); the older PMM and bare-metal tests no longer free frames they do not own.
  - Round 12: the contiguous scan finds and takes a run in one critical section again, skipping whole 64-frame words, from a lowest-free hint; no frame is claimed provisionally, so a failed request never makes another allocation fail. The HHDM tests judge release counts, not the machine-wide free count.
  - Round 13: a contiguous scan reads at most 32,768 frames per lock hold and checks a whole run again before taking it (no provisional claims); the free-frame search stops at the interval end; a failed in-lock scan is tested.
  - Round 14: a run seen whole is re-checked and taken in chunk-sized holds, given back if another allocator took a frame meanwhile; a test steals a frame between holds, during the search and during the taking.
  - Round 15: a contested take gives its prefix back a chunk per hold; claims in progress are counted as pending, and an allocator that would fail waits for them where it can; tests drive the collision after a known claimed prefix and bound the search to the interval.
  - Round 16: the pending-claim protocol is replaced, not patched (Q88): a seen-whole run is re-checked and taken in one hold with word-wide stores; the contested test steals between search holds; the PE tests judge their own task's frames (pmm_test_track_begin/end).
  - Round 17: a failed recheck ends the hold so the next takes a fresh chunk bound; the contested test steals the candidate run's own frame (fails with the recheck removed, checked); the interval test checks every read stays below the exclusive end; the allocation record is per task, CPU and thread context and retires one allocation per release.
  - Round 18: the take rechecks only the part of the run read under earlier holds and finds the last taken frame there, keeping the evidence above it (no rescan, at most one recheck per hold); single-frame search reads at most one chunk per hold; pmm_free_contiguous clears in 512-frame batches; reads are observed where the finders make them; the record skips DPC routines (dpc_routine_running) and is tested with a fed sequence.
  - Round 19: the contested test steals from each nearly read candidate (up to four); an aligned one-frame interval is read exactly to its end; a same-CPU DPC allocation is shown unrecorded; the DPC depth marker is test-build only.
  - Round 20: a test scan lowers the hint in its own first hold, so both interval-read tests assert the exact read end; the contested test steals only from a candidate whose unread frames read free.
  - Round 21: the contested test runs in a freed 300-frame interval and asserts the exact fallback run; the aligned interval test keeps one frame free so the free-count check cannot end the scan first; a failed search that saw a release restarts (PMM_SCAN_RESTARTS).
  - Round 22: the allocator state is one struct pmm_space; the contested, free-behind, churn and exact-read tests run the production scanner on fixture spaces; repeated release churn ends in one coherent locked pass (Q88 addendum).
  - Round 23: the churn test pins the returned run to the half the hook does not hold and checks all 64 frames claimed; the parent-disk lookup no longer depends on a measured path.
  - Round 24: the parent-disk record is tri-state (only confirmed absence falls back to the path) and the A/B I/O keeps one media identity.
  - Round 25: the parent record needs a complete scan and the path fallback a full prefix; no PMM change.
  - Round 26: GPT layout, UKI marker, label bound and kernel GPT and sector-size findings fixed under 01-boot-platform/TODO-03 section 25 round 47; no PMM change.
  - Round 27: kernel GPT single-pass decode (entries 128 to 4096 bytes, range-checked), read error vs corruption, raw-sector rebuild; FAT32/NTFS refuse non-512 sectors, IXFS tiles a block by sector size; load-status buffer off .bss for the 8 MiB floor.
  - Round 28: GPT_COPY_UNSUPPORTED, overlap refusal, one primary retry, read-only backup maps, rebuild only over the same layout; NTFS BPB sector equals the device; IXFS bitmap geometry checked first; VirtIO logical blocks; PE 64-bit section offsets.
  - Round 29: rebuild only over the same map (array CRC), torn over-limit arrays corrupt, read-only partitions have no write path, 1024-entry block and partition registries, IXFS read-only mounts and kept dirty blocks, IXFS bitmap geometry in one predicate, VirtIO per-queue gate and gated stripe members.
  - Round 30: registries grow with memory (grow_table), VirtIO timeouts quiesced under a device gate with no descriptor freed, the stripe set removed (Q92), IXFS and FAT32 refuse read-only mutations, IXFS journal head bounded.
  - Round 31: VirtIO queue reset fixed and an unresettable timeout fences and offlines the device without recursion; registry retry when a racing registrar takes the prepared index; IXFS promotion, inline truncate and journal replay made failure-safe.
  - Round 32: the image crossed the 8 MiB floor by 2.7 KB on the round 53 fixes; three test-only buffers in `test_env.c` (about 14 KB) moved to per-case scratch, leaving 8 KB of headroom.
  - Round 33: the IXFS volume lock is a yield-poll word (WORKAROUND for the mutex lost wakeup, 03-memory-concurrency TODO-06 section 15); the PMM contiguous-take hold is filed under 03-memory-concurrency TODO-03 section 1.
  - Round 34: the image crossed the 8 MiB floor again on the round 55 tests; the usermode launcher stamp task moved to per-case scratch (end 0x7ff000).
  - Round 35 (own paths only, Q95): no finding. The image then reached 0x800000 on the next round's tests; the report-dispatch scratch task moved to per-case scratch (end 0x7ff000).
  - Performance (own paths): clean. Completion on dfd37871d: a NULL argv in the large command-line case now returns before it is read; the checkpoint states the current image end.
  - Reconciliation on e90ad0b7d (scoped none): the attestation scoped-verdict case uses one JSON buffer it allocates itself; the kernel-config parse buffer moved to per-case scratch (image end 0x7fe000).
  - Round 40, performance and reconciliation on 2c8aa0f9b (own paths, Q95): no blocking finding; the performance P3 (the fixture is cleared again by the parser) is fixed after the stamp.
- [x] Commit: `"kernel/test: the unit-test suite table leaves the kernel image"`

**Test checkpoint:** `bash scripts/build.sh` OK with `BSS check: kernel image end 0x7fe000` (8 KiB headroom after the kernel-config parse buffer moved to per-case scratch; the 0x7ec000 above was the first measurement, before later tests grew the image); the full `scripts/test.sh` run passes, including "Harness: the suite table is off the kernel image".

> **Verified:** 2026-12-03 | commit `2c8aa0f9b` | 4/4 items | `bash scripts/build.sh` `=== BUILD OK ===` with `BSS check: kernel image end 0x7fe000` (8 KiB headroom); full suite 40320 kernel + 17 user-mode PASS; smoke matrix 42/42; static analysis clean
> **Quality reviewed:** 2026-12-03 | Codex: plan 2, then rounds to 40 with performance, completion and reconciliation passes; round 40, its performance pass (one P3) and the reconciliation clean on `2c8aa0f9b` | every finding in this section's own code fixed with a regression; the storage, loader and PMM findings its batched rounds reached are owned by their sections (Q95) | open: the permanent fix for the 8 MiB floor stays with section 3 and section 7

## 19. Page-Table Entries and CR3 as Distinct Types -- a Raw Cast Fails to Compile

**Release:** 1

> **Spawned-by:** section 7 (review)
> **User impact:** none visible; a physical address used as a pointer becomes a compile error instead of a fault that only appears once the identity map is gone (§5).

A draft of 2026-12-24, unreviewed and never on main, is kept on the build PC as `.claude/state/draft-2026-12-24-todo33-s19.patch` (on `186abe9f1`): read it before starting.

A text lint cannot tell an entry from a pointer without types: nine review rounds of §7's Check 45 each found a new spelling (todo/answers.md Q103). The owner of "this value is a physical address" is the type system. `pte_t` is `typedef uint64_t pte_t` today (`include/kernel/mm/vmm.h:58`), so `(void *)entry` compiles. This section makes an entry and a CR3 value distinct one-member struct types, read only through inline accessors, so a pointer cast of either is refused by the compiler on every spelling.

- [ ] `pte_t` is `struct { uint64_t v; }` with inline `pte_val()`, `pte_make()` and `pte_phys()` in `vmm.h`; every use in `vmm.c`, `swap.c` and the tests goes through them (89 sites in `vmm.c` today).
- [ ] The CR3 accessors (`read_cr3()`, `read_cr3_raw()`, `vmm_get_kernel_cr3()`) return a distinct physical-address type that only `mm_phys_to_hhdm()`, `pt_walk()` and the CR3 write take.
- [ ] Atomic entry updates (compare-exchange, set-bit) keep their width and ordering through the accessors; the generated code for `vmm_set_user_page()` is unchanged (`llvm-objdump` diff in the commit).
- [ ] Host compile-fail test: `(void *)entry`, `(pte_t *)table[i]` and `(void *)read_cr3()` each fail to compile, and the accessor forms compile.
- [ ] Check 45 becomes the backstop for `uint64_t` values outside these types, or is removed if none remain; Q103 records which.
- [ ] Commit: `"mm: page-table entries and CR3 are distinct types; a raw pointer cast fails to compile"`

**Test checkpoint:** `bash scripts/build.sh` `=== BUILD OK ===`; `SUITE=mm` and the full suite green; the compile-fail test refuses all three casts; the smoke matrix passes.

## 20. Review follow-up: Linker VMA/LMA Split + Higher-Half Jump

**Release:** 1

> **Spawned-by:** section 3 (review)

> **User impact:** A process read whose buffer crosses a guard page can fault the kernel instead of failing the call, until this section and its native API dependency land.

Section 3 (Linker VMA/LMA Split + Higher-Half Jump) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [ ] The block layer refuses a buffer outside the kernel half; a test passes a user-range buffer and gets an error
  - blkdev_read/blkdev_write and the AHCI and VirtIO entry points, so a user address never reaches DMA translation or a bounce copy.
  - P1, round pass at `f37a32a83`, `src/kernel/drivers/ahci/ahci_rw.c:279-289`: the bounce check walks the kernel root, the copy the active root.
  - The other half, handing the filesystem a kernel buffer, is `02-kernel-core/TODO-12-native-api-ssdt.md` section 6 (item: "NtReadFile/NtQueryDirectoryFile output via a kmalloc'd kernel bounce buffer"); this item lands after it, or it would refuse today's NtReadFile.
- [ ] Fixed DMA metadata is translated once per queue lifetime, not once per request; a test counts no page-table walk for it per I/O
  - P3, performance pass at `2f91ff961`: virtio-blk header, status and indirect table (`src/kernel/drivers/virtio/blk_io.c:144-148`), virtio-input recycling under the queue lock (`src/kernel/drivers/virtio/input.c:170-175`).
  - P3, same pass: an NCQ busy retry rebuilds the whole PRD table (`src/kernel/drivers/ahci/ahci_ncq.c:73-75`); prepare the table once per owned tag.
- [ ] The DMA proof's suite dies with its wrapper and the linger scan keeps its deadline; a test kills the wrapper mid-suite and retries at once
  - P2, performance pass at `69f113b19`, outside its fix range: a killed wrapper leaves `test.sh` running on the scratch disks while a retry takes the proof lock (`scripts/test-dma-proof.sh:119-121`).
  - P2, same pass: the linger loop greps the whole serial log each poll and can run past its 40 s (`scripts/test.sh:4904-4907`); scan from an offset, bounded by the time left.

---

## 21. Review follow-up: Descriptor Tables + Per-CPU at High Addresses + AP Path

> **Spawned-by:** section 4 (review)

> **User impact:** None left: every finding below is fixed.

Section 4 (Descriptor Tables + Per-CPU at High Addresses + AP Path) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] An abandoned AP can retain the lock the BSP needs to finish boot
  - P1, round pass at `deb6ceece`, `src/kernel/smp/smp.c:1235`
  - Recommendation: Give MSR probes per-CPU fault recovery through a permanently registered fixup so a stalled probe owns no resource needed by another CPU. Exercise a bounded hold inside an AP probe and verify the BSP and a healthy sibling finish bringup while that AP remains held.
  - Fixed in `7944d1fa2`: the probes have a static #GP fixup and no lock, so a stalled probe holds nothing.
- [x] A two-second shootdown can still mask interrupts for six seconds
  - P2, performance pass at `deb6ceece`, `src/kernel/mm/tlb.c:128-134`
  - Recommendation: Use an IRQ-safe counter with a known rate for the lock, delivery and acknowledgement deadline. If no usable deadline source exists, fail the remote round promptly so the caller can roll back or retain its frames.
  - Fixed in `7944d1fa2`: with no measured rate the deadline takes a nominal one, two seconds at 1 GHz and less above it.
- [x] AP bring-up can spend eight seconds in its shared response windows
  - P2, performance pass at `deb6ceece`, `src/kernel/smp/smp.c:1204-1213`
  - Recommendation: Use a calibrated early-boot counter for the protocol minimums and absolute response deadlines. If no counter can establish those intervals, take the existing BSP-only fallback before sending INIT.
  - Fixed in `7944d1fa2`: with no measured rate a wait assumes 6 GHz, not 100: about 30 ms for a healthy 2 GHz machine.
- [x] Reclaimable exec frames depend on a future exec for release
  - P2, performance pass at `deb6ceece`, `src/kernel/sched/task.c:944-952`
  - Recommendation: Keep the per-exec cap and schedule a deferred worker when acknowledged tables remain. Have it drain bounded batches until the freeable list is empty. Verify that four misses and one success return all covered frames without a second exec.
  - Fixed in `7944d1fa2`: an acknowledged round frees every table it covers; the cap and the second list are gone.
- [x] Decide what a boot does when the loader could not measure the TSC: it runs on one CPU
  - P2, performance pass at `b7caa34bb`: measuring it in the kernel went wrong whenever the host stopped the CPU during the sample, and each fix added another case, so the measurement was removed. A wrong rate mistimes every wait; one CPU is safe.
  - Replaced by [Every Processor Starts](TODO-08-time-filetime-management.md#22-every-processor-starts): a reading that errs only high lengthens waits, so every processor starts (operator, 2026-12-10).
  - Measuring it properly belongs with the timer calibration -> XREF: `02-kernel-core/TODO-08-time-filetime-management.md` section 22 (item: "Remove the one-processor fallback").
- [x] Log an unstarted CPU once, after the startup windows
  - P2, performance pass at `b7caa34bb`, `smp_resolve_ap`: each CPU that never claimed its record logs a warning inside the response window, then again in the final report. At 9600 baud the first costs about 68 ms per CPU.
  - Done when the final report is the only line, and it still says whether the CPU claimed its record.
  - The bringup summary is the only line, and names a CPU that never claimed its record. The abandoned-CPU line went too.

- [x] The timeout log still says a stalled AP has parked
  - P2, round pass at `deb6ceece`, `src/kernel/smp/smp.c:852-854`
  - Recommendation: Report the BSP decision as “bringup timed out, excluded from online set.” Reserve “parked” for the AP's 0xD2A5 marker and update the smoke expectation accordingly.
  - Answered: that line is gone; the summary says parked only for a CPU whose own stage is 0xd2a5, and the smoke leg checks for it.
- [x] The fork regression counts a persistent page table as a leaked frame
  - P2, round pass at `deb6ceece`, `src/kernel/test/test_sched.c:166-168`
  - Recommendation: Allocate the guard fixture before taking the fork accounting baseline. Hold it until after destroying both roots and checking the frame balance, then release it.
  - Answered: the guard is allocated before the baseline and released after the balance check.
- [x] A skipped exec test can fail an unrelated shootdown
  - P2, round pass at `deb6ceece`, `src/kernel/test/test_sched.c:178-181`
  - Recommendation: Pass the requested failure mode into the helper and arm it after both allocations succeed, immediately before the intended round. Scope the injection to that caller so another CPU cannot consume it.
  - Answered: `task_test_exec_displace_one` arms the failure after both allocations, and it fires only on the CPU that armed it.

> **Verified:** 2026-12-10 | all section items [x], landed with section 4 | suite and smoke matrix 47/47 as in section 4's stamp

> **Quality reviewed:** 2026-12-10 | Astra, in section 4's closing passes: performance at `9a29acf7a` (none), completion at `50959429e` (fixed), reconciliation at `66e334782` (one P3, wording) | the processor rate's answer is [Every Processor Starts](TODO-08-time-filetime-management.md#22-every-processor-starts)

---

## 22. Review follow-up: Bootloader / `boot_info` / Framebuffer High Handoff

> **Spawned-by:** section 5 (review)

> **User impact:** An unsuccessful DMA fence lets request buffers go out of scope, and the other findings below, stay in the shipped code until this section lands.

Section 5 (Bootloader / `boot_info` / Framebuffer High Handoff) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] An unsuccessful DMA fence lets request buffers go out of scope
  - Fixed: the device is asked to stop until it does or finishes; one that will do neither stops the machine (`virtio_blk_fence`). A probe gives a device no DMA until it has reset, a queue reset keeps its ring, and the interrupt handler reads no ring.
  - -> XREF: `todo/04-drivers-hardware/TODO-13-storage-controller-device-drivers.md` §11
  - P1, round pass at `a56ea7fdb`, `src/kernel/drivers/virtio/blk_io.c:88-93`
  - Recommendation: Keep every DMA-visible part of the request in driver-owned storage until completion or confirmed quiescence. Quarantine that storage on fence failure. Cover the case where both fencing mechanisms fail.
- [x] Shutdown invalidates queue state while the request owner still holds the gate
  - Fixed in `e8ca01411`: the queues are left as they are and hotplug refuses while they are in use.
  - P1, round pass at `a56ea7fdb`, `src/kernel/drivers/virtio/blk_init.c:1001-1006`
  - Recommendation: Close admission, retain the queue object and defer teardown and reprobe until the current owner exits. Test a delayed owner resuming after the shutdown timeout.
- [/] Both ring-3 entry paths drop required NtAllocateVirtualMemory arguments
  - -> XREF: `todo/02-kernel-core/TODO-12-native-api-ssdt.md` §3 (item: "Extend INT 0x2E + SYSCALL entry to read stack arguments 5-6+")
  - P2, round pass at `a56ea7fdb`, `src/kernel/nt/nt_memory.c:159-164`
  - Recommendation: Fetch the required stack arguments through a fault-safe user copy at both syscall entries. Exercise a successful reserve, commit and release from ring 3.
- [x] A capability can name the upper register of a 64-bit BAR as a separate aperture
  - Fixed in `e8ca01411` (`bar_is_upper`), with a layout test.
  - P1, round pass at `a56ea7fdb`, `src/kernel/drivers/virtio/virtio.c:104-113`
  - Recommendation: Decode BARs from slot zero, record which slots are continuations, and reject capability and MSI-X references to continuation slots before probing or mapping. Add a layout test with a nonzero upper address word.

- [x] Fork can inherit a failed or partially committed allocation
  - Fixed in `e8ca01411`: the fork holds the parent's memory mutex (`user_vm_hold`).
  - P2, round pass at `a56ea7fdb`, `src/kernel/mm/user_vm.c:437-444`
  - Recommendation: Give fork a consistent snapshot of the region list and its leaves. A nonblocking fork can abandon and retry or fail when a layout mutation overlaps its snapshot. Test fork during both a successful commit and injected backing-allocation failure.
- [x] Releasing memory can fail for lack of a region slot it does not need
  - Fixed in `e8ca01411`: only a hole in the middle asks for room; `test_uvm_full`.
  - P2, round pass at `a56ea7fdb`, `src/kernel/mm/user_vm.c:533-544`
  - Recommendation: Validate the region first and grow the list only for a strict interior cut that creates a second region. Test explicit-size releases with a full list and metadata growth unavailable.
- [x] A firmware-view allocation failure permanently consumes MMIO address space
  - Fixed in `e8ca01411`: the record comes first and an unused one is kept for the next.
  - P2, round pass at `a56ea7fdb`, `src/kernel/mm/vmm.c:2924-2929`
  - Recommendation: Reserve a reusable registry record before consuming MMIO space. Return unused records on mapping failure or duplicate insertion. Test repeated registry allocation failure against the MMIO allocation cursor.
- [x] A release that needs no metadata can return STATUS_NO_MEMORY
  - Fixed in `e8ca01411`: only a hole in the middle asks for room; `test_uvm_full`.
  - P2, performance pass at `a56ea7fdb`, `src/kernel/mm/user_vm.c:533-544`
  - Recommendation: Look up the region first. Call vm_room only for a strict interior cut that creates an extra region. Test an explicit-size release with the region array at maximum capacity.
- [x] Exec performs a separate all-CPU shootdown for every committed allocation
  - Fixed in `e8ca01411`: one retire covers the whole range.
  - P2, performance pass at `a56ea7fdb`, `src/kernel/mm/user_vm.c:739-745`
  - Recommendation: Mark owned leaves across all recorded regions, issue one arena-wide shootdown if any need retirement, then reclaim frames by populated table. Keep the marked frames unavailable if acknowledgement fails.
- [x] Automatic reservations still traverse the entire occupied prefix
  - Fixed in `e8ca01411`: each space keeps the lowest free granule (`low`).
  - P2, performance pass at `a56ea7fdb`, `src/kernel/mm/user_vm.c:287-298`
  - Recommendation: Maintain the lowest potentially free granule per address space, advance it when its gap is consumed, and lower it when a release opens an earlier gap. Preserve lowest-fit behavior for larger requests.
- [x] Fixed-address insertion shifts the allocation array under a global IRQ-saving lock
  - Fixed in `e8ca01411`: the list changes under the process's own mutex, interrupts on.
  - P2, performance pass at `a56ea7fdb`, `src/kernel/mm/user_vm.c:157-162`
  - Recommendation: Use an ordered per-space structure that supports insertion and deletion without shifting the entire suffix. Keep the global root-registry lock out of region updates.
- [x] Query walks each populated page table twice per reserved page
  - Fixed in `e8ca01411`: one walk for each page table.
  - P2, performance pass at `a56ea7fdb`, `src/kernel/mm/user_vm.c:612-619`
  - Recommendation: Resolve the leaf table once per 2 MiB chunk. Skip an absent table in one step and scan a present table through its leaf pointer until the state changes or the allocation ends.
- [x] Concurrent firmware misses still build and discard duplicate mappings
  - Fixed in `5599f33a8`: the loser's record is given back, so a duplicate costs only its mapping.
  - P2, performance pass at `a56ea7fdb`, `src/kernel/mm/vmm.c:2924-2931`
  - Recommendation: Obtain registry capacity and claim the extent before reserving MMIO VA. Let concurrent callers reuse the published result, and return the claim to the registry if mapping fails.
- [/] Terminating a mutex owner can permanently block surviving threads
  - -> XREF: `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md` §15 (item: "A thread terminated by another dies at a safe point")
  - P1, plan pass at `c759468c6`, `src/kernel/nt/nt_process.c:412-419`
  - Recommendation: Defer remote termination until the target reaches a safe point after releasing its kernel resources. Add a deterministic owner-death regression that requests termination during a VM transaction and verifies both transaction consistency and progress by a surviving waiter.
- [x] A failed protection change leaves the new permissions in the page tables
  - Fixed: each leaf keeps its old protection until the flush is confirmed, and gets it back when it is not (`test_uvm_lifecycle`).
  - P2, plan pass at `c759468c6`, `src/kernel/mm/user_vm.c:568-575`
  - Recommendation: Define recovery for an unacknowledged protection change. Preserve the original per-page protections for rollback and obtain a confirmed flush before resuming normal use, or prevent the affected root from running or being forked until recovery completes. Exercise the existing shootdown failure injector with a mixed-protection range.

- [x] The private-memory tests prove what they say (section 23's last P3 findings)
  - `test_uvm_lifecycle`: the exec-timeout case tracks its frames, so page-table frees cannot hide a lost page
  - A size-0 decommit and a release of the caller's own result page go through the NT call, on a process with its own root
  - The zero-fill check looks each page up once
- [x] Two section 5 tests prove what they say (its last P3 findings)
  - `test_hh_firmware_still_answers` fails, not skips, when the boot lost its runtime root
  - The TPM log's backing check has a case `vmm_ram_ptr()` alone would let through
- [x] An unconfirmed protection change keeps the page's accessed and dirty bits (`vm_leaf_changed`, `src/kernel/mm/user_vm.c`)

- [x] Waiting forever for a DMA fence can hang boot
  - Nothing waits: ten tries, about a second, then a bugcheck that names the disk. A copy of every transfer, for a device that ignores both its reset and its bus-master bit, was not taken.
  - P1, plan pass at `b5523599d`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:1591-1594`
  - Recommendation: Use the single-in-flight invariant to keep one reusable set of driver-owned DMA buffers per device. On an unfenced timeout, retain those buffers and rings, leave the device offline, and return failure. Test a permanently unresponsive GET_ID through initialization.
- [x] Protection rollback releases the VM mutex without confirming the rollback flush
  - Fixed in the shootdown: after a round that went unanswered the next flushes everything, so no CPU loses a range it missed; and an undo is repeated until every CPU answers, or the machine stops.
  - P1, plan pass at `b5523599d`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:1648-1651`
  - Recommendation: Reopen the item. Require confirmed invalidation on every CPU that could retain the temporary permissions, or prevent the affected root from executing until that is established. Cover failure of both shootdowns with a sibling CPU that observed the temporary permission.
- [x] Remote termination can strand the process VM mutex
  - Declined here: filed in `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md` §15, whose fix it is.
  - P1, plan pass at `b5523599d`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:1644-1647`
  - Recommendation: Complete the referenced scheduler change before closing this finding. Exercise remote termination while a sibling owns the VM mutex and verify a surviving waiter completes.
- [x] Concurrent firmware lookups still permanently consume duplicate MMIO space
  - Declined: at most once for each extent in a boot, of a 512 GiB window; a claim that makes the second wait is a new mechanism.
  - P2, plan pass at `b5523599d`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:1640-1643`
  - Recommendation: Reopen the item and serialize creation of a missing extent before reserving MMIO VA. Test simultaneous first lookups and verify that both get the same view and the cursor advances exactly once.
- [x] Valid ring-3 allocations still lose their protection argument
  - The same finding as above, in `todo/02-kernel-core/TODO-12-native-api-ssdt.md` §3.
  - P2, plan pass at `b5523599d`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:1599-1602`
  - Recommendation: Complete fault-safe stack argument capture on both entry paths. Verify reserve, commit and release using actual ring-3 calls through each entry.
- [x] The planned one-minute logging interval bypasses an existing warning
  - That loop was not built; ten tries log ten lines at most.
  - P3, plan pass at `b5523599d`, `src/kernel/drivers/virtio/virtio.c:242-243`
  - Recommendation: If the retry design is retained, let its caller control repeated reset diagnostics and test the warning count across multiple failed attempts.

- [x] An IRQ vector becomes allocatable before unregister finishes
  - Fixed: the vector is given back last, once, after the handler is gone and done, and one CPU can take it.
  - P2, plan pass at `6d301fc8d`, `src/kernel/irq.c:284-291`
  - Recommendation: Keep the vector reserved through IDT removal and dispatch drain. Serialize allocation, registration and final release so the old owner publishes the vector as free exactly once. Add an SMP regression that attempts reuse during teardown and delivers an interrupt to the next owner.
- [x] Reprobe can install a disk while the previous shutdown still owns its cleanup
  - Fixed: a shutdown holds the request gate to its end, and the hotplug call, which nothing used, is gone.
  - P2, plan pass at `6d301fc8d`, `src/kernel/drivers/virtio/blk_init.c:997-1002`
  - Recommendation: Serialize shutdown and reprobe across the entire device lifecycle, including vector release, block-device removal and global-state reset. Exercise a hotplug attempt while shutdown is paused immediately after ring release, then verify the replacement disk's capacity and interrupt-driven I/O.

- [x] A pending MSI-X interrupt can reach the next vector owner
  - Declined: a handler must bear a call with nothing to do, as with any shared or spurious interrupt, and each here reads its device or sets a flag.
  - P2, plan pass at `5a9cf87d6`, `src/kernel/irq.c:327-330`
  - Recommendation: Keep the vector unavailable to unrelated owners until the interrupt source is quiesced and pending delivery on its destination CPUs is accounted for. Add an SMP test that holds an old interrupt pending across unregister and verifies that it never invokes the replacement callback.
- [x] Successful hotplug leaves virtio0 absent from the block registry
  - Nothing called it: removed, and filed in `todo/04-drivers-hardware/TODO-01-pci-pcie-pnp-resource-manager.md` §7.
  - P2, plan pass at `5a9cf87d6`, `src/kernel/drivers/virtio/blk_init.c:1094-1113`
  - Recommendation: Extract the single-disk registration used by blkdev_register_all and call it under the hotplug gate. Propagate registration failure. Verify a replacement through block-layer lookup, capacity, and a read before declaring the lifecycle item complete.
- [x] Reprobe can initialize a different PCI function from the one requested
  - As above.
  - P2, plan pass at `5a9cf87d6`, `src/kernel/drivers/virtio/blk_init.c:1085-1088`
  - Recommendation: Separate boot discovery from initialization of a specific PCI function. Pass the validated coordinates through hotplug and verify replacement identity and capacity with two distinct virtio-blk functions.
- [x] Protection rollback coverage ends before a failed recovery flush
  - Fixed: the test fails three flushes in a row.
  - P3, plan pass at `5a9cf87d6`, `src/kernel/test/test_user_vm.c:112-129`
  - Recommendation: Exercise two consecutive acknowledgement failures during a mixed-protection change. Verify that recovery obtains a remote acknowledgement and restores the sibling’s effective permissions before the operation returns.

- [x] A retiring callback can receive the next owner's context
  - Fixed: nothing is registered on a vector until the last call of its old handler is over.
  - P1, plan pass at `5d1e84494`, `src/kernel/irq.c:184-190`
  - Recommendation: Keep the vector busy to direct registration from detachment through the final drain. Serialize that ownership transition with registration and allocation. Extend the SMP regression to attempt direct registration during teardown using distinct contexts.
- [x] An unstable device configuration can hang an IRQ CPU and its teardown
  - Fixed: one read of the capacity for both paths, 100 tries.
  - P1, plan pass at `5d1e84494`, `src/kernel/drivers/virtio/blk_core.c:77-87`
  - Recommendation: Use a bounded coherent-config read in both paths. On exhaustion, exit the ISR with the last confirmed capacity intact and report probe failure during initialization. Test a device whose generation changes on every read.
- [x] DEVICE_NEEDS_RESET abandons every initialized request ring
  - Fixed: the probe stops the device and gives the rings back.
  - P2, plan pass at `5d1e84494`, `src/kernel/drivers/virtio/blk_init.c:520-526`
  - Recommendation: Call the existing fenced ring cleanup before returning probe failure. Exercise DEVICE_NEEDS_RESET after queue enable and verify that an acknowledged stop returns every ring allocation.

- [x] Two callers can claim the same vector and publish a mixed callback
  - Fixed: a lock covers the check and the claim.
  - P2, plan pass at `ed8268297`, `src/kernel/irq.c:190-199`
  - Recommendation: Serialize the claim and publication for each vector so exactly one registrant succeeds, and keep the vector claimed through passive teardown. Add an SMP regression that races two fixed-vector registrations with distinct handlers and contexts, then dispatches to verify the winning pair.
- [x] The drain regression can pass even when unregister skips the wait
  - Declined: it failed every time without the wait; the handler runs 20 ms and the caller unregisters at once.
  - P3, plan pass at `ed8268297`, `src/kernel/test/test_irq_timer.c:390-409`
  - Recommendation: Use a rendezvous to hold the handler active until teardown reaches the drain, then release it from an independent execution context. Give successive registrations distinct context cookies and verify the cookie inside the handler.

- [x] Reusing a callback address can pair it with another handler’s context
  - Fixed as above: there is no second handler to pair with.
  - P1, plan pass at `b525e4fc2`, `src/kernel/irq.c:151-157`
  - Recommendation: Snapshot the handler and context together under irq_owner_lock, then release the lock before invoking the callback. Keep dispatch_active elevated through callback completion. Exercise A/B/A reuse with distinct contexts and verify each callback receives its own.
- [x] Passive unregister can release a vector another caller has already claimed
  - Fixed as above: a vector being retired cannot be allocated.
  - P2, plan pass at `b525e4fc2`, `src/kernel/irq.c:345-348`
  - Recommendation: Make a retiring vector unavailable to both registration and allocation from detachment through drain completion. Serialize the final release with allocation so only the retiring owner can return its claim. Cover teardown of a directly registered dynamic-range vector while another CPU allocates.

- [x] Passive GSI teardown can return while the old handler still uses its context
  - Fixed: freeing a GSI waits for its handler.
  - P1, plan pass at `00cde17c1`, `src/kernel/irq.c:332-335`
  - Recommendation: Determine whether teardown may wait at the public entry point. For passive GSI teardown, detach under the ownership locks, keep the vector retiring, and drain outside the spinlock before clearing the context or returning. Exercise irq_free_gsi with an active exclusive handler and a non-NULL context on another CPU.
- [x] Parking a GSI briefly releases its vector to another owner
  - Fixed: it is parked without being given back.
  - P2, plan pass at `00cde17c1`, `src/kernel/irq.c:1061-1062`
  - Recommendation: Keep the allocation claimed throughout retirement and transition directly to parked after the drain. Publish a free vector only on paths that actually return it to the allocator. Verify that a competing allocator cannot obtain the vector during parking.

- [x] A direct registration can escape the shared-GSI drain
  - Fixed: a vector a GSI has, parked or not, takes no other registration.
  - P1, plan pass at `bc6c05670`, `src/kernel/irq.c:1027-1040`
- [x] Two passive unregister callers can release a subsequent allocation
  - Fixed: the first of them gives the vector back, the second only waits.
  - P2, plan pass at `bc6c05670`, `src/kernel/irq.c:340-343`
  - Recommendation: Give exactly one caller ownership of the retirement transition. An overlapping passive caller should wait for that retirement to finish without releasing the vector itself. Test two unregister callers with reallocation between their returns, leaving the new vector allocated but unregistered.

- [x] A delayed second unregister can detach the replacement handler
  - Declined: that is a double free, the caller's defect as with `kfree()`, and no driver here makes one. The rule is now written at the call.
  - P2, plan pass at `fca47a520`, `src/kernel/irq.c:346-356`
  - Recommendation: Identify the registration being retired with a generation-bearing handle checked under irq_owner_lock, or serialize teardown once per registration at the owner before reuse. Add an SMP regression that pauses one teardown before its claim, completes the other, registers a replacement, then verifies the replacement still receives interrupts after the paused caller returns.

- [x] CPU migration can make passive teardown bypass the drain
  - Fixed: the level is read with interrupts off. Raise and lower are filed in `todo/02-kernel-core/TODO-07-irql-model-dpcs.md` §13.
  - P1, plan pass at `3be07b1bd`, `src/kernel/irq.c:34-37`

- [x] The drain regression can fail before it exercises teardown
  - Fixed: the handler waits for the caller.
  - P2, plan pass at `cb3fe3f68`, `src/kernel/test/test_irq_timer.c:395-405`
  - Recommendation: Use a bounded rendezvous that keeps the handler active until it observes its registration entering retirement. Have it attempt registration then and record whether the attempt ran separately from its return code.

- [x] The unregister regression can pass with the drain removed
  - Declined: only when the caller stalls for 20 ms, and then it passes rather than fails. Without the wait it failed on every run.
  - P3, plan pass at `65da49139`, `src/kernel/test/test_irq_timer.c:399-403`
  - Recommendation: Synchronize the handler with an observable retirement or drain phase before it attempts registration. Use a bounded timeout that fails the test if that phase is never reached, and verify that removing the drain makes the regression fail.

- [x] The performance pass at `2d51c7231`: waits that run long or end early
  - Fixed: the disk gate and a disk request each wait to one deadline, and an undone protection change flushes three times, not four.
  - The pass at `40f2672b5`: a wait could spin or halt instead of yielding, and end past its deadline. Fixed: both check, then yield; the event between them is gone.
  - The pass at `e8d13e954`, the same deadline in the adaptive polling modes, is owned by `todo/04-drivers-hardware/TODO-13-storage-controller-device-drivers.md` §4.
  - Declined: an insertion moves the list after it. It is at most 128 KiB, in the caller's own process, at the limit of 8,192 reservations.
  - Declined: a hole too small for a request is passed by at each one. Finding its place reads 8,192 entries of 16 bytes at most, a few microseconds.
  - Declined: a protection change rewrites pages that have it already. 256 MiB is 65,536 pages, about a millisecond beside the flush that follows.
  - Declined: the level is read with interrupts off, three instructions more.

- [x] The defect round at `848ee2768`: the private memory test writes through a null leaf when its setup runs out of frames
  - Fixed: it fails and stops there.
  - The rounds at `c64c0d13c` and `3568f1bce`: a failure injected for a flush that never came reached the next. Fixed: each is withdrawn after its call.
  - Declined: an unresponsive disk stops a sequential boot. With Bus Master Enable read back clear the disk is stopped; reaching the bugcheck takes one that ignores that and its reset.

- [x] The defect round at `b6a58b40f`: a disk resized while it is being set up
  - Fixed: its size is read again once it is registered.
  - Declined: a test of the capacity read, whose two outcomes are one return value.
  - Filed: a disk with no interrupt never tells of a resize, at any time, in `todo/04-drivers-hardware/TODO-13-storage-controller-device-drivers.md` §4, with the test of both.

- [x] The defect round at `abf2b27bd`: an interrupt no CPU takes during an async probe, and a disk resized to nothing
  - Fixed: MSI and MSI-X go to the boot CPU (VirtIO, xHCI and AHCI), and a size of zero is told from a failed read.
  - Declined: an unfenced disk in an async probe stops that CPU and not the machine. The CPU keeps the memory it was lent, so nothing is handed back.
  - Declined: a test of the initiating CPU's own flush, which is one call beside the remote one the test covers.

- [x] Shutdown can clear an IRQ callback between its check and call
  - Fixed: `irq_unregister` waits for a running handler, and the dispatcher reads the handler once.
  - P1, round pass at `41f998fd1`, `src/kernel/drivers/virtio/blk_init.c:1018-1027`
  - Recommendation: Mask delivery and retire the queue and config registrations on their destination CPU after any executing callback returns. Retain vector ownership when the device can still deliver interrupts.
- [x] Multi-queue IRQ names expire before teardown logs them
  - Fixed: static names.
  - P2, round pass at `41f998fd1`, `src/kernel/drivers/virtio/blk_init.c:567-574`
  - Recommendation: Pass a static string literal for all queue handlers, or give each queue name static storage if the index is needed in diagnostics.
- [x] MSI-X completion delivery assumes a CPU with APIC ID zero
  - Fixed: the boot CPU's own LAPIC id.
  - P2, round pass at `41f998fd1`, `src/kernel/drivers/virtio/virtio.c:887-899`
  - Recommendation: Encode the selected online CPU's LAPIC ID in every queue and config message address in both setup functions. The AHCI driver already shows the address calculation.
- [x] A failed optional request leaves probe resources claimed
  - Fixed: a disk that goes offline in its probe is shut down.
  - P2, round pass at `41f998fd1`, `src/kernel/drivers/virtio/blk_init.c:955-960`
  - Recommendation: Exit probe initialization as soon as an optional request takes the controller offline. Unwind acquired resources according to the confirmed stop state, and assert that a fenced GET_ID timeout returns its vectors and ring frames.

- [x] A transiently unstable capacity read can lose an acknowledged resize
  - Declined: the read fails only when the configuration changes as it is read, and the device interrupts again for that change.
  - P2, completion pass at `0c1c31162`, `src/kernel/drivers/virtio/blk_core.c:90-93`
  - Recommendation: Keep the ISR bounded and record a pending refresh when the coherent read fails. Retry outside interrupt context and clear the pending state after publishing a coherent capacity. Test one notification followed by 100 unstable reads and then a stable larger capacity.
- [x] The failed rollback-flush test is checked off without coverage or an open owner
  - Fixed: the test fails the change's flush and the first two of its undoing.
  - P3, completion pass at `0c1c31162`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:1710-1713`
  - Recommendation: Add the two-failure recovery test and verify the restored permissions from a sibling CPU, or mark the item partial and link a concrete open test item.

- [x] A failed capacity refresh has no retry if the device misses its final notification
  - Filed in `todo/04-drivers-hardware/TODO-13-storage-controller-device-drivers.md` §4.
  - P2, reconciliation pass at `976575ee2`, `src/kernel/drivers/virtio/blk_core.c:92-94`
  - Recommendation: Record a pending refresh on exhaustion and retry outside the ISR with bounded work and backoff. Cancel the retry on teardown. Verify that one notification followed by unstable reads and then a stable capacity updates the registry.
- [x] A live disk requesting reset remains open for I/O
  - Filed in `todo/04-drivers-hardware/TODO-13-storage-controller-device-drivers.md` §4.
  - P2, reconciliation pass at `976575ee2`, `src/kernel/drivers/virtio/blk_core.c:48-53`
  - Recommendation: Close admission when the ISR observes DEVICE_NEEDS_RESET and schedule recovery outside interrupt context. Coordinate the reset with the current queue owner and verify that a request arriving after the notification is refused until recovery completes.
- [x] A topology-only notification can leave the driver reporting old values
  - Filed in `todo/04-drivers-hardware/TODO-13-storage-controller-device-drivers.md` §4.
  - P2, reconciliation pass at `976575ee2`, `src/kernel/drivers/virtio/blk_core.c:126-137`
  - Recommendation: Read all four negotiated topology fields in the coherent configuration snapshot and publish the snapshot when any field differs. Cover a notification that changes only min_io_size.
- [x] Consuming both injected failures does not prove rollback obtained an acknowledgement
  - Fixed: three fail, the third only if the flush is tried again, and giving up stops the machine.
  - P3, reconciliation pass at `976575ee2`, `src/kernel/test/test_user_vm.c:123-134`
  - Recommendation: Keep the two-failure assertion and add an SMP observation that requires the successful recovery round before user_vm_protect returns. Have a sibling using the test root verify the restored access. The test should fail if recovery exits after consuming the second injected failure.
- [x] Requesting zero failed rounds arms the injector
  - Fixed: it does not.
  - P3, reconciliation pass at `976575ee2`, `src/kernel/mm/tlb.c:263-266`
  - Recommendation: Treat zero as disarmed when publishing the injector state, so a request for zero failures leaves the next shootdown unaffected.

- [x] The rollback test can pass before a sibling acknowledges recovery
  - Declined: the flush the undoing ends on is the same `tlb_shootdown()`, whose acknowledgement `src/kernel/test/test_vmm.c` tests.
  - P3, reconciliation pass at `20ea10796`, `src/kernel/test/test_user_vm.c:123-134`
  - Recommendation: Keep the three-failure assertion. On SMP, have a sibling using the test root observe the restored permissions during the successful recovery round. Assert that observation immediately after user_vm_protect returns, before another operation can trigger a shootdown.

> **Verified:** 2026-12-10 | commit `9d4f01f13` | every item [x] but two [/] with their owners | build OK | smoke PASS (TCG and KVM boot matrix, 50/50 legs, 686 s); DMA proof PASS; suite 41216 kernel + 17 user-mode PASS
> **Quality reviewed:** 2026-12-10 | Astra: rounds to `3568f1bce`, where the spiral stop filed the rest in [§24](#24-review-follow-up-2-bootloader--boot_info--framebuffer-high-handoff); performance none at `9d4f01f13`; reconciliation P3 at `20ea10796`, after which only the roadmap changed | every P1 and P2 fixed, declined with its reason in the items above, or filed with its owner | limits: the TPM log paths ran only in unit tests (no `swtpm` on the host), and bare metal is the deferred sign-off

---

## 23. Private Process Memory and Its NT Calls

> **Spawned-by:** section 5 (split)

Section 5 takes the low identity map away, so `NtAllocateVirtualMemory` can no longer hand out pages every process shares. Each process gets private pages from its own list of regions (`src/kernel/mm/user_vm.c`), and the four NT memory calls (`src/kernel/nt/nt_memory.c`) use it. It is reviewed here, ahead of section 5, so that the teardown's own review ends (operator, 2026-12-10).

> **Scope:** private frames, correct protection, one lock for each process, one region list. Top-down placement, address bounds and original-protection queries belong to the NT virtual memory sections, and copy-on-write to the fork section. -> XREF: `D03 T01 §3`, `D03 T05 §1`. The calls themselves shipped in `D02 T12 §9`; this replaces the shared pages behind them.

- [x] Private frames in the caller's own root; reserve and commit kept apart, each all or nothing
- [x] One mutex for each process over its region list and leaves; a fork copies under it
- [x] A change no CPU confirms (protect, decommit, release) leaves every page as it was
- [x] A failed release can make fork silently omit committed pages
  - Fixed: an unconfirmed release restores every page (`test_uvm_lifecycle`).
  - P1, plan pass at `c759468c6`, `src/kernel/mm/user_vm.c:461-470`
  - Recommendation: Retain each leaf's original protection during retirement and restore its mapping to the same retained frame on timeout before unlocking. Add a regression that writes a sentinel, injects a release shootdown failure, then verifies the original protection and sentinel in both the parent and a subsequent fork.
- [x] An NT memory call fails before it changes anything, names only its own process, and refuses cache modifiers
- [x] Commit: `d0c78b8fa` made the memory private; `c2e6c1fe8` and later commits corrected it

**Test checkpoint:** two roots hold different contents at one address; a fork, a failed commit and an unconfirmed release each leave the region list and the pages consistent; no frame is lost. Test on: QEMU KVM + TCG, the boot matrix.

> **Test runner:** `bash scripts/test.sh SUITE=mm` (the `UserVm:` suites), `bash scripts/test-smoke-matrix.sh`

- [x] An exec timeout permanently loses the old image's committed frames
  - Fixed: the pages are put back, the process ends, and the root's teardown frees them once no thread runs in it (`test_uvm_lifecycle`).
  - P2, plan pass at `878248f1a`, `src/kernel/mm/user_vm.c:505-511`
  - Recommendation: Keep ownership of the retired frames across root teardown and reclaim them after a later confirmed invalidation. Add an exec-timeout regression that verifies the frames remain unavailable before confirmation and return to the allocator after recovery.
- [x] Protect rollback discards its own shootdown result
  - Fixed: a second timeout is logged. User threads run on the first processor only, and its own flush precedes any timeout.
  - P3, plan pass at `878248f1a`, `src/kernel/mm/user_vm.c:472-476`
  - Recommendation: Make rollback confirmation explicit. Before enabling concurrent user execution on APs, prevent an unconfirmed CPU from resuming the affected root until it has invalidated the temporary translation.

- [x] [plan-delivery] An interior pointer can release the whole allocation
  - Declined: this is what Windows does. Wine's `NtFreeVirtualMemory` also rounds the base down to its page before comparing it with the allocation's start.
  - P1, completion pass at `db9ba37c5`, `src/kernel/nt/nt_memory.c:223-230`
  - Recommendation: Validate the original address for a zero-size whole-allocation release before rounding. Add an SSDT regression that confirms an interior address is refused, the region and its contents survive, and an exact-base retry succeeds.
- [x] [record] The declared ship order places section 23 after section 5
  - Fixed: the row is ahead of section 5's.
  - P3, completion pass at `db9ba37c5`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:72-77`
  - Recommendation: Move the section 23 row between sections 4 and 5, preserving its section number and dependencies.
- [x] [record] The checked commit item names a commit absent from the candidate history
  - Fixed: it names the commits.
  - P3, completion pass at `db9ba37c5`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:1595`
  - Recommendation: Replace the planned subject with the actual landing hash and subject.

- [x] [adversarial] Whole-allocation decommit rejects a valid call
  - Fixed: size 0 decommits the whole allocation (`test_uvm_lifecycle`).
  - P2, reconciliation pass at `06632f48b`, `src/kernel/nt/nt_memory.c:219-220`
  - Recommendation: Resolve a zero-size decommit at the allocation base under the region mutex and retire the full extent while preserving the reservation. Add an SSDT test that checks the resulting reserved state and zero-filled pages after recommit.
- [x] [record] The correction range starts one commit late
  - Fixed: it starts at `c2e6c1fe8`.
  - P3, reconciliation pass at `06632f48b`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:1595`
  - Recommendation: Keep d0c78b8fa as the landing commit and start the inclusive correction range at c2e6c1fe8.

> **Verified:** 2026-12-10 | commit `f0970045a` | all items [x] | build OK | smoke PASS (TCG and KVM boot matrix, 50/50 legs, 678 s); suite 41158 kernel + 17 user-mode PASS
> **Quality reviewed:** 2026-12-10 | Astra, at `f0970045a`: round P3, performance P3, reconciliation P3 | every P1 and P2 fixed, or declined with its reason in the items above | open: four P3 test findings, filed in [§22](#22-review-follow-up-bootloader--boot_info--framebuffer-high-handoff)

---

## 24. Review follow-up 2: Bootloader / `boot_info` / Framebuffer High Handoff

> **Spawned-by:** section 22 (review)

> **User impact:** An unresponsive optional disk can still stop sequential boot, and the other findings below, stay in the shipped code until this section lands.

Section 22 (Review follow-up: Bootloader / `boot_info` / Framebuffer High Handoff) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] An unresponsive optional disk can still stop sequential boot
  - Declined: a disk that only stops answering goes on after a queue reset it acknowledges, or is taken offline, and the boot goes on (`src/kernel/drivers/virtio/blk_io.c`, `virtio_blk_quiesce_timeout()`). The machine stops only for one that keeps Bus Master Enable set when told to clear it, ignores its reset and finishes nothing, and may then write to any memory it was lent.
  - P1, round pass at `3568f1bce`, `src/kernel/drivers/virtio/blk_io.c:111-119`
  - Recommendation: Give the probe request driver-owned DMA storage that can remain quarantined with the ring. Return a degraded probe result and verify that sequential boot reaches the next controller after a permanently unresponsive GET_ID.
- [/] Both user-mode syscall entries discard allocation protection
  - Owned by `todo/02-kernel-core/TODO-12-native-api-ssdt.md` §3, which captures arguments five and up.
  - P2, round pass at `3568f1bce`, `src/kernel/sched/syscall.c:1329-1335`
  - Recommendation: Capture the required stack arguments with a fault-safe user copy on both entries. Exercise reserve, commit and release from ring 3 through each entry.
- [x] Failed fork setup can consume the exec fault in the parent's next operation
  - Fixed at `a006d9ac6`: an injected failure is withdrawn after its call, whatever the call did, so a failed setup needs no test of its own.
  - P2, round pass at `3568f1bce`, `src/kernel/test/test_user_vm.c:156-165`
  - Recommendation: Save the fork result and arm the exec injector only after a successful fork with a committed child page. Keep child destruction and allocation-tracker cleanup unconditional. Force failure before the first copied leaf and check that the next parent protection change succeeds.

- [/] Valid ring-3 allocations fail through both syscall entries
  - Owned by `todo/02-kernel-core/TODO-12-native-api-ssdt.md` §34 and §3, now ahead of the file calls in `todo/focus-plan.md`. Two more words read for every service would hand garbage to the callers that pass four arguments: it takes a count for each service. Their test, not this section, settles the recommendation below.
  - P2, plan pass at `9d6a83d02`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:1933-1936`
  - Recommendation: Implement fault-safe capture of the required user-stack arguments on both entry paths. Verify from ring 3 that each entry can reserve, commit, write to, and release memory with the requested protection before closing section 24.

- [x] [plan-delivery] Optional telemetry can delay the next controller by another five seconds
  - Filed in `todo/04-drivers-hardware/TODO-13-storage-controller-device-drivers.md` §4, the `GET_ID` item.
  - P2, completion pass at `555b60a75`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:1929-1932`
  - Recommendation: Skip remaining optional probe I/O after a GET_ID timeout, or park that change with an open storage-driver item. Verify that a disk which acknowledges reset but completes no requests lets the next controller start without a GET_LIFETIME timeout.
- [x] [record] The run log claims a deadline that polling modes do not enforce
  - Fixed.
  - P3, completion pass at `555b60a75`, `docs/overnight/run-log.md:369`
  - Recommendation: Limit the shipped claim to gate acquisition and the interrupt-mode completion wait. Reference TODO-13 storage §4 for the polling modes.

- [x] [record] Section 24 leaves both completion findings open
  - Fixed.
  - P3, reconciliation pass at `81f3e265e`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:1947-1952`
  - Recommendation: Mark the telemetry row [/] and cite the GET_ID timeout item in 04-drivers-hardware/TODO-13 §4. Mark the run-log row [x] and cite the corrected entry at docs/overnight/run-log.md:369.

> **Verified:** 2026-12-10 | commit `81f3e265e` | no code: every item [x] but two [/] with their owners | build, suite and boot matrix as for [§22](#22-review-follow-up-bootloader--boot_info--framebuffer-high-handoff), whose tree this is
> **Quality reviewed:** 2026-12-10 | Astra, at `81f3e265e`: round P3, performance P3, reconciliation P3 | each finding fixed, declined with its reason in the items above, or filed with its owner

---

## 25. Review follow-up: Per-Process PML4: Kernel High Shared, User Low Private

> **Spawned-by:** section 6 (review)

> **User impact:** Almost none: a fork or exec that fails for want of memory, on a machine where a processor has also stopped answering, loses one stack's memory until this section lands.

Section 6 (Per-Process PML4: Kernel High Shared, User Low Private) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] PAGE_EXECUTE grants data reads
  - Fixed in `4b23a0398`: `NtCreateSection` refuses it, and a test asks for it.
  - P1, round pass at `118e78461`, `src/kernel/ob/ob_section.c:358-361`
  - Recommendation: Reject execute-only protection at creation when the architecture cannot enforce it. Keep PAGE_EXECUTE_READ available and test that the two requests have distinct outcomes.
- [x] A successful write-copy map terminates its writer on first write
  - Fixed in `4b23a0398`: `NtCreateSection` refuses both modes, and a test asks for each.
  - P1, round pass at `118e78461`, `src/kernel/ob/ob_section.c:353-361`
  - Recommendation: Reject both write-copy modes with a protection-specific error until section write faults support private copies. Add a regression through the native section API for both modes.
- [x] Failed fork rollback can lose the only pointer to a guarded stack
  - Fixed: `kstack_free` keeps a stack it cannot release and `kstack_alloc` retries one per call, so no caller can lose one; `test_vmm.c` fails a real fork and refuses its guard restore.
  - P2, round pass at `118e78461`, `src/kernel/sched/task.c:2548-2553`
  - Recommendation: Transfer a refused stack release to a durable retry owner before returning. Exercise a failed address-space allocation followed by a refused guard restore and verify that a later retry returns the run exactly once.

- [x] An exact-fit argument frame can crash a PE at entry
  - Fixed in `66193aad9`, with the largest frame there is as its test.
  - P1, round pass at `399fea453`, `src/kernel/sched/task.c:3770-3773`
  - Recommendation: Use the same PE stack limit for entry-frame construction and TEB publication. Add an exact-fit argv regression that enters the PE and verifies Win64 entry alignment.
- [x] Unrelated frame activity can still reverse the rundown verdict
  - Fixed in `66193aad9`: the test asks about the section's own frame.
  - P2, round pass at `399fea453`, `src/kernel/test/test_ob.c:1713-1714`
  - Recommendation: Assert release of the fixture's own section backing. If using the PMM test tracker, include contiguous allocations so it observes both section frames.

- [x] Frame reuse can still fail a correct rundown
  - Fixed: the test counts live sections, and follows its own two frames through the PMM test tracker.
  - P2, round pass at `5fd9d5b0f`, `src/kernel/test/test_ob.c:1717-1724`
  - Recommendation: Record successful frees of both fixture frames at the PMM release operation. Assert that neither was released before the final rundown and that each was released once during it.

- [x] Exec rereads short strings already present in its scratch buffer
  - Fixed.
  - P3, performance pass at `e78d5055b`, `src/kernel/sched/syscall.c:698-708`
  - Done when: a string that ends in its first part is taken from there.

- [x] A damaged ELF or EIF file ends the program that execs it
  - Fixed with section 6's import finding: the image loads before the old address space goes.
  - Only a PE is checked before `exec` commits (`src/kernel/exec.c`, the two formats with no `admit`); the same refusal of an ELF or EIF comes after the caller's image is gone.
  - Done when: both formats have an `admit` that runs the loader's own checks, and a test execs a truncated file of each and goes on running.

- [x] The reduced-grant section test says so when it could not open the file to read and write
  - Fixed: the open is asserted.
  - P3, reconciliation pass at `dbd017820`, `src/kernel/test/test_ob.c:1949-1950`

- [x] A stale release can free the replacement stack
  - Fixed: a second release is refused only while the stack waits, and the test releases a replacement only through its new owner.
  - P1, plan pass at `0cf007efc`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2288-2290`
  - Recommendation: Limit duplicate-release rejection to the period when the queue owns the run. Test retry and automatic allocation separately. For the automatic path, force address reuse, verify the old run was returned exactly once at the PMM boundary, and release the replacement only through its new owner. If rejection after reuse is a required API guarantee, carry a generation in the release handle.
- [x] AP rollback would report queued stacks as reclaimed
  - Fixed: `KSTACK_DEFERRED` reaches the AP report, which says the stack is not released yet.
  - P2, plan pass at `0cf007efc`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2288-2290`
  - Recommendation: Distinguish immediate reclamation from transfer to the retry queue in the release result. Both outcomes consume the caller's pointer. Propagate the deferred outcome through IST and AP teardown so the boot report describes the actual disposition.
- [x] Allocation failure does not identify which run the queue owns
  - Fixed: a failed install answers `VMM_GUARD_KEPT` for the guard it kept, and only that run waits.
  - P2, plan pass at `0cf007efc`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2288-2290`
  - Recommendation: Return a distinct retained-registration result directly from the failed install rollback. Enqueue on that result. Test both unsafe-install outcomes through kstack_alloc() and verify that only the run whose registration this install retained enters the queue.
- [x] The proposed injector cannot exercise the fork rollback obligation
  - Fixed: the one-shot now fires inside the guard restore, and the test calls `task_fork` itself.
  - P3, plan pass at `0cf007efc`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2289-2290`
  - Recommendation: Use a guard-restore-specific one-shot at the locked operation, following the existing failed-install rollback seam. Update the alias test for VMM_GUARD_KEPT. Drive one address-space allocation failure through task_fork(), verify that its stack reaches the queue, then observe exactly one PMM return on retry.

- [x] An ELF or EIF image may not reach into the main thread's stack, and no program's stack is executable
  - `elf_parse.c` and `eif_parse.c` end an image at `USER_IMAGE_END`; `exec_address_space` maps the stack no-execute, all of the window for a PE. Tests in `test_exec.c`.

> **Test runner:** `scripts/debug/kernel/run-mm-tests.bat`, suite "kstack: a stack that cannot be released yet": all pass.

> **Notes:**
> - Shipped: `kstack.c` owns a stack whose guard cannot be restored, in a list kept in the stacks themselves; the next `kstack_alloc` tries the oldest.
> - Integrates with every stack user (task, thread, AP, IST): a pointer handed to `kstack_free` is always done with.
> - Closes the retry owner asked for by `03-memory-concurrency/TODO-01-vmm-memory-protection.md` section 1 and `02-kernel-core/TODO-21-process-model-extensions.md` section 19.
> - Scope boundary: a stack the direct map never mapped writable stays out of the allocator for good.

- [x] A second install can overwrite the fixture’s ownership state
  - Fixed: the failed-shootdown test goes on only after `VMM_GUARD_UNAVAILABLE`, and hands a guarded run to the stack owner.
  - P2, plan pass at `43b1dd4f0`, `src/kernel/test/test_vmm.c:876-887`
  - Recommendation: Allow the second install only after the first returns UNAVAILABLE. Send every other result directly to the common cleanup with its ownership state intact. Exercise an unexpected KEPT at the first install in the fixture regression.
- [x] A timed-out AP can finish the probe after fixture cleanup
  - Fixed: clearing a probe waits up to two seconds for one that is running, and a test keeps its frames when it does not end. Section 27 holds giving them back.
  - P2, plan pass at `43b1dd4f0`, `src/kernel/mm/tlb.c:255-260`
  - Recommendation: Give the test-only probe a disarm operation that accounts for callbacks already admitted. Keep the run and result storage owned until the last callback exits. Exercise the timeout with a callback held after admission.
- [x] The address-reuse regression can pass without reusing the address
  - Moved to section 27, which holds the one item for this.
  - P3, plan pass at `43b1dd4f0`, `src/kernel/test/test_vmm.c:1009-1018`
  - Recommendation: Drive automatic retry with deterministic reuse of the released run, assert that the replacement has the old base and its new guard, then release it through its new owner.
- [x] The allocation test covers KEPT but skips VA_UNSAFE
  - Moved to section 27, which holds the one item for this.
  - P3, plan pass at `43b1dd4f0`, `src/kernel/test/test_vmm.c:977-990`
  - Recommendation: Use a controlled run to drive VA_UNSAFE through kstack_alloc. Assert allocation refusal, zero frames returned and no retry entry for that run. Restore the test mapping before reclaiming the fixture.

- [x] Clearing the probe pointer and reading the count need store-to-load ordering
  - Fixed: the clear and the probe count themselves in one order (`tlb.c`).
  - P2, plan pass at `43b1dd4f0`, `src/kernel/mm/tlb.c:255-260`
  - Recommendation: Specify the admission protocol's atomic ordering. For example, use sequentially consistent operations for the pointer clear, count check, admission increment and pointer load, with the decrement after the callback. Apply the drain contract to both remote-probe callers, including test_tlb_shootdown_remote_stale before it releases its frames.
- [x] A callback that finishes after the deadline leaves its fixture orphaned
  - Moved to section 27, which holds the one item for this.
  - P2, plan pass at `43b1dd4f0`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2352-2354`
  - Recommendation: On timeout, retain the fixture and its callback context under a test-owned pending-cleanup record. Prevent context reuse until the last callback exits, then finish teardown from test context. Exercise a callback held past the deadline and verify its eventual release exactly once.
- [x] Eight allocations cannot guarantee reuse of the released stack
  - Dropped: it was a defect of a redesign that four plan passes did not clear, and that redesign was not built.
  - P2, plan pass at `43b1dd4f0`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2355-2357`
  - Recommendation: Use a test-owned allocation range or controlled allocator fixture that makes the released run the only eligible replacement and excludes competing allocations from that range. Keep the normal automatic retry path and assert the old PMM return count before releasing the replacement.
- [x] OOM can leave the VA_UNSAFE one-shot armed for another allocation
  - Dropped: it was a defect of a redesign that four plan passes did not clear, and that redesign was not built.
  - P2, plan pass at `43b1dd4f0`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2358-2360`
  - Recommendation: Bind the injection to the intended allocation, reset its recorded address when arming, and disarm it on every exit. Require a consumption witness before inspecting or reclaiming the run. Cover OOM before the installer and verify that the next allocation is unaffected.

- [x] A late shootdown callback can fault on a newly installed guard
  - Fixed: both remote probes now read through the fault-safe byte read, so a late one cannot fault.
  - P1, plan pass at `43b1dd4f0`, `src/kernel/test/test_vmm.c:709-713`
  - Recommendation: Give each admitted probe stable address and result storage. On timeout, retain its mapping and frames until the target has exited the callback, with bounded waiting on the test CPU. Cover both probe callers with a callback delayed across disarm.
- [x] The failed-install test can pass after OOM without exercising rollback
  - Dropped: it was a defect of a redesign that four plan passes did not clear, and that redesign was not built.
  - P2, plan pass at `43b1dd4f0`, `src/kernel/mm/kstack.c:131-153`
  - Recommendation: Require tlb_test_fail_none() to report that the round was consumed. Identify the page of that failed round and verify its writable leaf, retired label and frame return. Report allocation failure before the injection as an unexercised case.
- [x] A correct release can fail the remote-read assertion
  - Dropped: it was a defect of a redesign that four plan passes did not clear, and that redesign was not built.
  - P2, plan pass at `43b1dd4f0`, `src/kernel/mm/kstack.c:81-96`
  - Recommendation: Observe restored readability while the releasing owner still holds the frames, before pmm_free_contiguous. If the redesign must use only existing interfaces, limit the post-release assertion to the owner’s release result and explicitly retain remote readability as an uncovered obligation.
- [x] The automatic-retry regression still passes without address reuse
  - Moved to section 27, which holds the one item for this.
  - P3, plan pass at `43b1dd4f0`, `src/kernel/test/test_vmm.c:1011-1018`
  - Recommendation: Make same-address replacement after automatic retry a separately reported case. Require equality for a pass, report a skip when reuse was not observed, and keep the section item open until a run exercises it.
- [x] The retained-guard test does not cover an unsafe direct-map address
  - Moved to section 27, which holds the one item for this.
  - P3, plan pass at `43b1dd4f0`, `src/kernel/mm/kstack.c:153-164`
  - Recommendation: Exercise VA_UNSAFE with an identified test run and observe both the queue and PMM release point, or leave that specific coverage item open.

- [x] Disarming the probe can return while the AP still owns a read
  - Fixed: clearing a probe waits up to two seconds for one that is running, and a test keeps its frames when it does not end. Section 27 holds giving them back.
  - P2, plan pass at `43b1dd4f0`, `src/kernel/mm/tlb.c:255-260`
  - Recommendation: Apply one admission and completion protocol to both probe callers. Keep the admitted callback's address, result slot and frames owned until it exits. If the wait expires, defer cleanup. Test by holding a callback after admission across disarm and checking that the frames are released exactly once after it resumes.
- [x] UNAVAILABLE does not prove the injected shootdown ran
  - Fixed: the test requires the injected round to have been consumed before it credits the rollback.
  - P2, plan pass at `43b1dd4f0`, `src/kernel/test/test_vmm.c:876-883`
  - Recommendation: Capture tlb_test_fail_none() immediately after the first install and require zero remaining rounds before crediting rollback or starting the second install. Check the original frame and writable leaf while the run is still owned.
- [x] The cleanup regression checks the guard label after ownership ends
  - Fixed: no test reads a guard once its frames have gone back.
  - P2, plan pass at `43b1dd4f0`, `src/kernel/test/test_vmm.c:897-904`
  - Recommendation: Check label retirement while the fixture owns the run. For immediate release, assert the frame count returned by pmm_free_contiguous or the existing per-stack release witness. For deferred release, verify the ownership transfer and count the eventual return on retry.
- [x] Same-address replacement remains an unreported coverage gap
  - Moved to section 27, which holds the one item for this.
  - P3, plan pass at `43b1dd4f0`, `src/kernel/test/test_vmm.c:1011-1018`
  - Recommendation: Report same-address replacement as a separate case. Require base equality for a pass and report a skip when reuse does not occur.
- [x] The installer test cannot verify kstack_alloc's VA_UNSAFE disposition
  - Moved to section 27, which holds the one item for this.
  - P3, plan pass at `43b1dd4f0`, `src/kernel/mm/kstack.c:150-164`
  - Recommendation: Keep the allocation-level item open unless a controlled run reaches VA_UNSAFE through kstack_alloc and witnesses allocation refusal, zero returned frames and no retry entry for that run.

- [x] [plan-delivery] The stale-TLB fixture can free frames while a CPU still translates A to B
  - Fixed: both frames go back only when the mapping is restored on every CPU and no probe is running.
  - P1, completion pass at `e43f5746f`, `src/kernel/test/test_vmm.c:799-807`
  - Recommendation: Make successful restoration of A's leaf, acknowledgement of its invalidation, and callback drain explicit conditions for releasing either allocation. Preserve ownership on each failure and retry the unfinished teardown.
- [x] [plan-delivery] A probe that finishes after the deadline leaves its fixture allocated
  - Moved to section 27, which holds the one item for this.
  - P2, completion pass at `e43f5746f`, `src/kernel/test/test_vmm.c:801-807`
  - Recommendation: Retain the fixture and its teardown state across timeout. After the callback exits, finish teardown once from test context. Exercise a callback held across the deadline and observe the eventual frame returns.
- [x] [plan-delivery] The lifecycle test still judges a guard after releasing its frames
  - Fixed: it takes the release's own answer, and the deferred-release test counts the frames; the failed-shootdown test checks the restored page while it still owns it.
  - P2, completion pass at `e43f5746f`, `src/kernel/test/test_vmm.c:960-963`
  - Recommendation: Observe the restored writable leaf and retired label while the fixture still owns the run. Once the frames reach the PMM, judge release using the frame-return witness.
- [x] [plan-delivery] The first failed-install regression omits two promised checks
  - Fixed: the page must be writable again. The kept outcome is tested at the second install, where it is forced.
  - P3, completion pass at `e43f5746f`, `src/kernel/test/test_vmm.c:901-915`
  - Recommendation: Require both consumption and UNAVAILABLE before starting the second install, check the restored leaf's writable bit, and exercise first-install KEPT with an observed ownership transfer.
- [x] [record] Several checked dispositions describe a different implementation
  - Fixed: the lines above say what the code does.
  - P3, completion pass at `e43f5746f`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2367-2374`
  - Recommendation: Update the dispositions against HEAD. Record the ordering fix as implemented, describe the actual rundown witness, and leave the timeout cleanup and post-release observation open until fixed or assigned to an explicit owner.

- [x] A failed restore shootdown loses the cleanup handles even when the probe drains
  - Moved to section 27, whose item now covers a shootdown that failed with no probe running.
  - P2, reconciliation pass at `6084b61f5`, `src/kernel/test/test_vmm.c:799-810`
  - Recommendation: Retain both allocation handles and the unfinished restore step. Retry from test context and release the frames after restoration, acknowledged invalidation and probe drain. Extend the section 27 item to cover shootdown failure with zero active callbacks.
- [x] The lifecycle witness can count a replacement stack's release
  - Fixed: the test takes the release's own answer and counts nothing.
  - P2, reconciliation pass at `6084b61f5`, `src/kernel/test/test_vmm.c:965-968`
  - Recommendation: Have the releasing operation claim the armed witness before returning the run to the PMM, then publish that operation's returned-frame count. A later owner of the same base must be unable to contribute.
- [x] The first install's consumption check still does not gate the second install
  - Fixed: the test ends there when its first failure was not used.
  - P3, reconciliation pass at `6084b61f5`, `src/kernel/test/test_vmm.c:900-915`
  - Recommendation: Save the result of tlb_test_fail_none(). If the first install returns UNAVAILABLE with an unused injection, release the owned run and return before arming the second install.

- [x] Section 25 still credits the lifecycle test with counting returned frames
  - Fixed.
  - P3, reconciliation pass at `9172a2d08`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2435`
  - Recommendation: Update line 2435 to attribute the release result to the lifecycle test and the frame count to the deferred-release test. Keep the existing tests.

> **Verified:** 2026-12-11 | commit `9172a2d08` | every item [x] | build OK | smoke PASS (TCG and KVM boot matrix, 50/50 legs, 657 s); suite 41462 kernel + 17 user-mode PASS
> **Quality reviewed:** 2026-12-11 | Astra: rounds to `1fd1e7c6b`, where the spiral stop filed the rest in [§27](#27-review-follow-up-2-per-process-pml4-kernel-high-shared-user-low-private); performance P3 at `9172a2d08`; reconciliation P3 at `9172a2d08`, after which only the roadmap changed | every P1 and P2 fixed, declined with its reason in the items above, or filed in §27 | limits: not run on WHPX or bare metal

---

## 26. A Section Grows While It Is Mapped

**Release:** 1

> **Spawned-by:** root

`NtExtendSection` copies a section's memory to a larger run and frees the old one. It looks for views before and after the copy, and nothing keeps one from being mapped and unmapped in between. Section 6's review found this old fault; four repairs each left another, so it is designed here (2026-12-11).

> **Design:** one mutex in the section, held across all of a map and all of an extension, and no flag, count or retry beside it. A thread killed by another while it holds the mutex would keep it for ever, and one killed while it waits would keep its reference, so the safe point of `D03 T06 §15` comes first.

- [ ] A write through a view is kept, whether the view came and went before an extension or was asked for during one (P1)
  - Reconciliation pass at `7d152903c`, `src/kernel/ob/ob_section.c`, `ObExtendSectionObject`. Tests: a write by a view that is unmapped before the extension survives it; a map begun while an extension holds the mutex gets the new memory when it ends.
- [ ] A map during an extension waits for it and then works: it neither fails nor is told that its handle is invalid (P2)
- [ ] A process killed while it extends or waits to map leaves the section usable by the others, and its memory is freed with the last handle (P1)
  - Performance pass at `ac86794bf`. -> XREF: `03-memory-concurrency/TODO-06 §15`
- [ ] Commit: `"sections: a map and an extension take turns"`

Who may open a named section, and what `MAXIMUM_ALLOWED` gives, is `02-kernel-core/TODO-15 §5`'s.

**Test checkpoint:** two threads of two processes map and extend one section, and one is killed half way; the other goes on and no frame is lost. Test on: QEMU KVM + TCG, 2 CPUs.

> **Test runner:** `bash scripts/test.sh SUITE=ob`

---

## 27. Review follow-up 2: Per-Process PML4: Kernel High Shared, User Low Private

> **Spawned-by:** section 25 (review)

> **User impact:** None today: every item is about a kernel test, not shipped code.

Section 25 (Review follow-up: Per-Process PML4: Kernel High Shared, User Low Private) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] Remote-guard cleanup drops ownership on KEPT
  - Fixed in `43b1dd4f0`.
  - A fix is in `43b1dd4f0`; the round that would have judged it was refused, so this section reviews it.
  - P2, round pass at `1fd1e7c6b`, `src/kernel/test/test_vmm.c:830-834`
  - Recommendation: After clearing the probe, hand a retained run to kstack_free(va + KSTACK_PAGE_SIZE, 1) so it restores the guard or enqueues the run. Use the same ownership transfer after a refused cleanup uninstall.
- [x] The failed-fork test watches the FIFO head instead of the child's stack
  - Fixed: a test of its own counts the frames the failed fork's thread gave back.
  - A fix is in `43b1dd4f0`; the round that would have judged it was refused, so this section reviews it.
  - P2, round pass at `1fd1e7c6b`, `src/kernel/test/test_vmm.c:997-1006`
  - Recommendation: Capture the run at the fixture's injected restore failure. Check membership and PMM returns for that run, and allow older queue entries to be serviced without counting them toward the fixture's verdict.
- [x] A test keeps its frames until the machine restarts when its last shootdown fails or its remote probe outlives the wait
  - Declined: the frames are kept whenever the test cannot show that every CPU has dropped the old translation. By then the test has failed and the machine is about to stop.
  - P2, completion pass at `e43f5746f`, `src/kernel/test/test_vmm.c:801-807`. It needs a CPU that has stopped answering, and the test has failed by then.
  - Done when: the frames go back once every CPU has answered and the probe has ended, or the reason to keep them is recorded.
- [x] The automatic retry test checks the replacement guard only when the released address comes back
  - Fixed: that check is gone, as the address cannot be promised.
  - P3, plan pass at `43b1dd4f0`, `src/kernel/test/test_vmm.c:1009-1018`
  - Done when: a run that does not see the address again reports a skip, not a pass.
- [x] No test drives an unsafe guard install through `kstack_alloc`
  - Declined: the installer's refusal is tested in `test_highhalf.c`; what is left is one `return 0`, and an injection plus an allocator tracker to reach it would be more code than it guards.
  - P3, plan pass at `43b1dd4f0`, `src/kernel/mm/kstack.c:150-164`
  - Done when: a test sees the allocation refused, no frame returned and nothing waiting for a retry.

- [x] The negative controls can make teardown free another owner's frames
  - Dropped with that test, which is not built.
  - P1, plan pass at `c432dba07`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2515-2517`
  - Recommendation: Make cleanup conditional in control flow. Record disposition for this allocation at the return and enqueue sites. Manually reclaim only a run positively witnessed as retained by the fixture. End tracking and disarm the injection on every exit.
- [x] The PMM tracker misses the three-frame allocation
  - Dropped with that test, which is not built.
  - P2, plan pass at `c432dba07`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2515-2517`
  - Recommendation: Record real contiguous claims in the test tracker at the PMM claim site, or use a disposition witness tied to the identified run. Verify the unchanged allocator passes before crediting either negative control.
- [x] The failed-fork verdict still depends on FIFO order
  - Fixed: the fork test no longer looks at the queue.
  - P2, plan pass at `c432dba07`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2505-2508`
  - Recommendation: Arm a child-specific release witness at the injected failure before queue publication. Allow older entries to be serviced and judge the child's recorded release. Exercise an older entry ahead of the child.
- [x] A recovered CPU still leaves the timeout fixture orphaned
  - Declined: the frames are kept whenever the test cannot show that every CPU has dropped the old translation. By then the test has failed and the machine is about to stop.
  - P2, plan pass at `c432dba07`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2509-2511`
  - Recommendation: Retain the allocation handles and unfinished teardown step in test-owned state. Retry from test context after recovery and verify one release after an acknowledged restore and probe drain. If retention until reboot is accepted, record the original finding as accepted rather than fixed.
- [x] OOM can leave the unsafe-install injection armed
  - Dropped with that test, which is not built.
  - P2, plan pass at `c432dba07`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2515-2517`
  - Recommendation: Clear the recorded page when arming. Immediately after kstack_alloc, atomically disarm and retrieve the consumption result. If unused, end tracking and exit before inspecting the page. Verify that OOM before installation leaves the next allocation unaffected.

- [x] An early fork rejection is reported as stack OOM
  - Fixed: the test has no skip, so any refusal but the injected one fails it.
  - P2, plan pass at `aab89ebe2`, `src/kernel/test/test_vmm.c:1044-1055`
  - Recommendation: Record whether the child stack allocation was attempted and why it failed. Use the stack-OOM skip only for a confirmed shortage, and narrow the log allowance so unrelated fork errors retain their diagnostics.
- [x] The retry gate cannot distinguish an AP from the test thread
  - Fixed: the test's CPU is checked with its thread. The lock part is not built: it would take a thread caught between the check and the lock as the test starts, with a stack already waiting because a CPU had stopped answering.
  - P3, plan pass at `aab89ebe2`, `src/kernel/mm/kstack.c:83-88`
  - Recommendation: Record the fixture CPU with its thread and exclude ISR and DPC execution. Check that identity under the deferred-list lock when removing an entry, and publish the fixture owner under the same lock so a retry admitted before begin cannot later dequeue the fixture's stack.

- [x] A silent fork refusal bypasses the rollback verdict
  - Fixed: the tests have no skip; a stack not taken, a fork refused or an injection not reached is a failure.
  - P2, plan pass at `70441bf74`, `src/kernel/test/test_vmm.c:1045-1055`
  - Recommendation: Record an explicit child-stack allocation outcome. Permit the skip only when the fork attempted that allocation and encountered a confirmed memory shortage. Fail if the allocator was never reached.
- [x] A missed guard shootdown can skip the test and leak its stack
  - Fixed: the tests have no skip; a stack not taken, a fork refused or an injection not reached is a failure.
  - P2, plan pass at `70441bf74`, `src/kernel/test/test_vmm.c:1009-1016`
  - Recommendation: Disarm both injections, then check next before considering a skip. Fail and release any returned stack. For a null result with an unused injection, require positive evidence of allocation shortage before skipping.

- [x] The retry gate still admits interrupt work on the fixture CPU
  - Declined: no interrupt handler or DPC takes or frees a stack, and test code should not grow to guard against one that might.
  - P3, plan pass at `c4cc424ce`, `src/kernel/mm/kstack.c:80-85`
  - Recommendation: Have test_thread() reject nonzero ISR depth and KeIsExecutingDpc(), using the existing context checks in src/kernel/klog.c as a reference. This covers both retry admission and frame accounting.

- [x] [plan-delivery, record] An empty queue does not rule out an admitted retry
  - Declined, and the reason recorded above is corrected.
  - P3, completion pass at `c4cc424ce`, `src/kernel/mm/kstack.c:131-138`
  - Recommendation: Publish the fixture owner under s_deferred_lock and check it under that lock immediately before dequeue. Keep the empty-queue fast path. Alternatively, record the execution constraint that actually prevents competing retries during this fixture.
- [x] [record] The retention decision omits failure before a shootdown is sent
  - Fixed: both records above now say so.
  - P3, completion pass at `c4cc424ce`, `todo/02-kernel-core/TODO-33-higher-half-kernel-relocation.md:2512-2515`
  - Recommendation: State that teardown retains both runs whenever it cannot establish the restored mapping, complete its invalidation, or drain the probe. Apply the same wording to the repeated disposition at line 2538.
- [x] The duplicate-free check can release another owner's stack
  - Fixed in `aab89ebe2`: no other thread can retry the stack while the test runs.
  - P1, performance pass at `18f469ee7`, `src/kernel/test/test_vmm.c:1006-1010`
  - Recommendation: Exercise duplicate rejection while the fixture controls when its entry becomes eligible for retry. Once another allocator can reclaim the run, observe release through a recorded result and never free the old base.

> **Test runner:** `scripts/debug/kernel/run-mm-tests.bat`, suites "kstack: a stack that cannot be released yet" and "kstack: a failed fork gives its stack back": all pass.

> **Notes:**
> - Shipped: the two stack tests never skip, and judge a release by the frames that went back; the product build does not change.
> - Integrates with `kstack.c`: while a stack test runs, its thread alone retries stacks that wait, in test builds only.
> - Scope boundary: the follow-up section filed when the review chain stopped is withdrawn, as its one finding was fixed here.

> **Verified:** 2026-12-11 | commit `c4cc424ce` | every item [x] | build OK | smoke PASS (TCG and KVM boot matrix, 50/50 legs, 673 s); suite 41460 kernel + 17 user-mode PASS
> **Quality reviewed:** 2026-12-11 | Astra at `c4cc424ce`: round P3, performance P3, completion P3, after which only the roadmap changed | every P1 and P2 fixed or declined with its reason in the items above | limits: not run on WHPX or bare metal

---

## OS Comparison

| ⭐  | Feature                           | 🪟 Win11                 | 🐧 Linux                         | 🚀 Impossible OS                                                              |
| --- | --------------------------------- | ------------------------ | -------------------------------- | ----------------------------------------------------------------------------- |
| 💎  | Kernel in upper canonical half    | ✅ `0xFFFF800000000000`+ | ✅ `0xffffffff80000000` (-2 GiB) | ⚠️ §1 pins `0xffffffff80000000`; §2-§3 move it                                |
| 💎  | Direct physmap of RAM (HHDM)      | ⚠️ PFN db + dynamic PTEs | ✅ `page_offset_base` physmap    | ✅ §2 HHDM (PML4 273-400); §9 walkers + §16 scratch route through it          |
| 💎  | 128 TB user / 128 TB kernel split | ✅ 48-bit split          | ✅ 48-bit split                  | ⚠️ §1 defines the split; §7 retires the ceiling                               |
| 💎  | Per-process address space         | ✅ per-process           | ✅ `mm_struct` per task          | ✅ §6 private lower half, shared kernel half                                  |
| 💎  | Kernel/user page-table isolation  | ✅ KVA Shadow            | ✅ KPTI                          | ⬜ Unblocked by §6 (D02 T10 §6)                                               |
| 💎  | KASLR                             | ✅ kernel ASLR           | ✅ KASLR                         | ⬜ Unblocked by §3 (D02 T10 §14)                                              |
| 💎  | SMEP / SMAP clean split           | ✅ enforced              | ✅ enforced                      | ⬜ Unblocked by §6 (D02 T10 §2)                                               |
| 💎  | PCID no-flush ring transitions    | ✅ with KVA Shadow       | ✅ with KPTI                     | ⬜ Unblocked by §6 (D02 T10 §7)                                               |
| 💎  | No hardcoded user ceiling         | ✅ no low ceiling        | ✅ no low ceiling                | ⬜ §7 retires `0x800000`                                                      |
| ⭐  | 5-level paging (LA57, 128 PiB)    | ❌ not supported         | ✅ unconditional (6.10+)         | ⬜ Planned -- §8 (surpasses Win11)                                            |
| 💎  | Kernel pools dynamic, not static  | ✅ `ExAllocatePool*`     | ✅ slab / `kmem_cache`           | ✅ §10 registry + atom pools, §12 crash-recovery, §13 ctrl_windows, §15 pipes |
| ⭐  | Layout as asserted single source  | ⚠️ undocumented publicly | ⚠️ macros + prose, no manifest   | ✅ §1 `memmap.h` + 20-assert gate (live)                                      |
| ⭐  | Phys<->virt relations type-split  | ⚠️ single blended macro  | ⚠️ single `__pa`/`__va` pair     | ✅ §1 HHDM vs image, range-checked + rejecting                                |

> **After §1-§7:** Impossible OS matches the Windows 11 / Linux memory model -- higher-half kernel, private per-process lower half, and the security split that KASLR / SMEP / SMAP / KPTI build on.
> **After §8:** Impossible OS exceeds Windows 11, which has no 5-level paging support.

---

## Unit Tests

> Wire into `test_runner_init()` via `test_register_highhalf()` -- register in `src/kernel/test/test_runner.c`. Use `TEST_CAT_MM` (memory management).

> [!NOTE]
> The suite shipped with §3 as `src/kernel/test/test_highhalf.c`. Two cases wait on later sections and are items there: the per-process root (§6) and the retired ceiling (§7).
>
> **Coverage is NOT absent meanwhile.** `tools/memmap-check/check.sh` (48 checks, wired into `scripts/test-tooling.sh`) exercises the same constants and translation helpers on the HOST at zero kernel-image cost. This is not a stopgap: a `_Static_assert` cannot evaluate a static-inline call, so the helpers have no compile-time net in-kernel either -- and clang-19 does not diagnose the top-of-address-space wraparound under `-Wall -Wextra -Werror` or even `-Weverything`, while host gcc catches it via `-Wtype-limits`. The host gate is the only automated net for that bug class and stays after §7.

- [x] Create `src/kernel/test/test_highhalf.c` with (the last two cases are §6 and §7 items):
  - `phys_to_virt(p)` / `virt_to_phys(v)` round-trip equals the original for a sample physical page.
  - A kernel symbol address (e.g. `&kmain`) is `>= KERNEL_VIRT_BASE` (canonical higher half).
  - `KERNEL_VIRT_BASE` and the direct-map offset are canonical (bits 48-63 all 1, or bit-56 sign-extended under LA57).
  - A freshly created process PML4 shares the kernel upper-half entries and has an empty lower half (post-§6).
  - The retired `user_range.h` ceiling is gone or set to the new low base (post-§7).
- [x] Register in `test_runner_init()`: `test_register_highhalf()`
- [x] Runner: `scripts/debug/kernel/run-mm-tests.bat` already runs every `TEST_CAT_MM` suite; no new category needed.
- [x] Commit: shipped in the §3 commit `"boot: kernel linker VMA/LMA split + higher-half jump"`

---

## Verification

- [ ] `bash scripts/build.sh clean` -> `tail -1 build/build.log` -> `=== BUILD OK ===` (BSS-collision guard removed after §7).
- [ ] `readelf -l build/kernel.exe` shows kernel `LOAD` VirtAddr at `KERNEL_VIRT_BASE`, PhysAddr at the load address.
- [ ] Boot serial shows the higher-half POST16 sequence in order; a logged kernel RIP resolves (via `llvm-addr2line-19 -e build/kernel.exe`) to a high-virtual address.
- [ ] `scripts/test-smoke.sh` boots to `C:\>` with the kernel running high-half.
- [ ] Two user processes run in separate PML4s with private lower halves + shared kernel high half.
- [ ] `make test-mm` shows all PASS including the new higher-half suite.
- [ ] Runner bar: QEMU KVM + TCG green per section (smoke + unit tests). Bare-metal sign-off is DEFERRED -- file per-section items in `overnight-todo.md` (see the Runner-autonomy policy above).
- [ ] Commit: `"mm: higher-half kernel relocation -- complete"`

> **Test runner:** `scripts\debug\kernel\run-mm-tests.bat` (SUITE=mm) | N suites, 0 failures
