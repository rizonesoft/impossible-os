---
schema_version: 1
id: win32-pe-loader
domain: 10-platform-services
status: active
title: "TODO-07 -- Native Win32 Execution & PE Loader"
---

# TODO-07 -- Native Win32 Execution & PE Loader

> **Goal:** Impossible OS is natively Win32 -- PE32+ is the native binary format and Win32 is the native API. This TODO proves ring-3 `SYSCALL` execution for PE programs (the MSRs are set up, but user programs still use `INT 0x80`), moves them to the Windows x64 syscall ABI (`SYSCALL` + RCX/RDX/R8/R9), and completes the PE loader stack (relocations, callable imports, user CRT) that makes Win32 user-mode programs work natively.

> [!IMPORTANT]
> **Already exists** (re-checked 2026-09-29 against code): GDT user segments are already in SYSRET order, `GDT_USER_DATA=0x18` below `GDT_USER_CODE=0x20` (`include/kernel/gdt.h`, static-asserted); `gdt_set_tss_rsp0()` exists. `STAR`/`LSTAR`/`FMASK` are programmed by `syscall_init_fast()` (`src/kernel/sched/syscall_fast.c`) with the entry stub in `src/kernel/sched/syscall_entry.asm`, which dispatches into the SSDT; `INT 0x80` and `INT 0x2E` remain live and the ELF test programs still use `INT 0x80`. The kernel PE loader shipped under `02-kernel-core/TODO-17-binary-system.md`: PE32+ structs in `include/kernel/pe.h`, `pe_validate()` and `pe_load()` in `src/kernel/pe.c` (AMD64 only, fixed `ImageBase` >= 16 MiB, no relocations), by-name import binding that writes SSDT service numbers into the IAT, `.pdata` registration, and the `kernel32.dll` (14) and `ntdll.dll` (96) built-in tables. `exec_load_fmt()` picks ELF, EIF or PE by magic bytes (`src/kernel/exec.c`). `task_create_user()`, `task_exec()`, `elf_load()`, `vfs_open/read/close()` and `user/lib/crt0.asm` (ELF `_start` + `INT 0x80`) exist. **Existing kernel syscall numbers** (`SYS_EXIT=3`, `SYS_GETPROCS=10`, `SYS_KILL=11`, etc.) are stable. **Still missing:** relocations, callable imports, a PE user CRT, and any PE program using `SYSCALL` directly.

## Inputs

- `include/kernel/gdt.h` -- `GDT_USER_DATA=0x18`, `GDT_USER_CODE=0x20` (SYSRET order, static-asserted); `gdt_set_tss_rsp0()` -- §1 STAR MSR encoding
- `include/kernel/sched/task.h` -- `task_create_user()`, `user_stack_base`, `kernel_rsp`, `task_exec()` -- §7 PE execution process setup
- `include/kernel/elf.h` -- `elf_load(data, size)`, `struct elf_load_result` -- §8 format precedence; PE tried first, ELF fallback
- `include/kernel/sched/syscall.h` -- existing `SYS_*` constants -- §2 ABI extension; new Win32-named constants added alongside
- `include/kernel/fs/vfs.h` -- `vfs_open/read/stat()` -- §7 PE file load from VFS
- `include/kernel/mm/vmm.h` -- `vmm_map_page()`, `vmm_range_has_any_pte()` -- §4 section mapping at the preferred `ImageBase` (reserved by `pe_reserve_slot()`)
- `user/lib/crt0.asm` -- existing ELF `_start` (replace for PE; keep ELF version as `crt0_elf.asm`) -- §9
- `user/include/syscall.h` -- existing Linux-style ABI (extend with Windows x64 ABI wrapper macros) -- §2, §9
- → XREF: `02-kernel-core/TODO-15-security-reference-monitor.md` -- privilege model; §1 SYSRET ring transition is the security boundary
- → XREF: `02-kernel-core/TODO-10-kernel-security-hardening.md` -- SMEP/SMAP; §1 ring-3 execution must respect kernel page protections
- → XREF: `02-kernel-core/TODO-17-binary-system.md` -- scope overlap: PE header structs, section loader, import resolver (including API-set + delay-load/bound import handling), and base relocation are authoritative in `02-kernel-core/TODO-17-binary-system.md` (kernel-level binary format infrastructure, where `pe.h` and `pe.c` shipped). This TODO focuses on Win32 subsystem integration: SYSCALL/SYSRET ABI, user CRT, and process launch. §3–§6 here should consume and extend that loader rather than re-implementing it.
- → XREF: `10-platform-services/TODO-08` (next) -- Win32 API stubs (CreateFile/ReadFile/CreateProcess/CreateWindow); §6 IAT resolution depends on those stubs being present

## Outcome

- STAR/LSTAR/SFMASK MSRs set; `syscall_entry` saves/restores all registers; `SWAPGS` kernel ↔ user GS; ring-3 test stub works.
- `include/kernel/sched/abi.h`: Windows x64 syscall numbers + calling convention.
- `include/kernel/pe.h`: all PE32+ structs (DOS header, COFF, optional header, section, data dir, import/reloc descriptors), layouts pinned by `_Static_assert`, fields read through `PE_FIELD` + `le*_at`.
- `pe_load(data, size)`: validate → map sections → return entry VA.
- `pe_apply_relocations()`: walk `BASE_RELOCATION` blocks, apply `DIR64` delta.
- `pe_resolve_imports()`: walk IAT, lookup by name/ordinal in built-in DLL stub tables.
- `pe_exec(path)`: VFS load → PE load → TEB/PEB setup → ring-3 launch at entry point.
- `exec_load()` tries PE first, then ELF; file associations use correct loader.
- `user/lib/crt0_pe.asm`: PE `_start` (Windows `__start` convention) + `ExitProcess`; `kernel32_stub.c`: `CreateFile/ReadFile/WriteFile/ExitProcess` thin wrappers.

## Implementation Order

| ⭐  | Order | Deliverable                                                                                            | Depends On                                                                                 | Status |
| --- | :---: | ------------------------------------------------------------------------------------------------------ | ------------------------------------------------------------------------------------------ | :----: |
| ⭐  |   1   | §1 Fix ring-3 -- STAR/LSTAR/SFMASK MSRs, `syscall_entry` asm, `SWAPGS`, minimal ring-3 test           | `GDT_USER_CODE/DATA` (exists); `gdt_set_tss_rsp0()` (exists); QEMU `-d int` debug        |  [ ]   |
| 💎  |   2   | §2 Win x64 ABI -- `include/kernel/sched/abi.h`; stable `SYS_*` naming; RCX/RDX/R8/R9 dispatch       | §1 SYSCALL handler (arguments land in correct registers post-SYSCALL)                     |  [ ]   |
| 💎  |   3   | §3 PE header structs -- `include/kernel/pe.h`; DOS/COFF/optional/section/data-dir/import/reloc        | PE spec; no runtime deps                                                                   |   [x]   |
| 💎  |   4   | §4 PE loader core -- `pe_load(data, size)`: validate → map sections; return entry VA                  | §3; `pe_reserve_slot()` + `vmm_range_has_any_pte()`; PMM                                   |  [x]   |
| 💎  |   5   | §5 Base relocations -- `pe_apply_relocations()`: walk `BASE_RELOCATION`, apply `DIR64` delta           | §4                                                                                         |  [ ]   |
| 💎  |   6   | §6 Import resolution -- `pe_resolve_imports()`: IAT walk, name/ordinal lookup, DLL stub tables         | §5; built-in DLL stub tables (`kernel32.dll`, `user32.dll`, `gdi32.dll`, `ntdll.dll`)    |  [ ]   |
| ⭐  |   7   | §7 PE execution -- `pe_exec(path)`: TEB/PEB setup, ring-3 switch at PE entry point                    | §4+§5+§6; `task_create_user()` (exists); VFS file load                                   |  [ ]   |
| 💎  |   8   | §8 Format precedence -- `exec_load()` tries PE first, ELF fallback; file assoc routing                 | §7; `elf_load()` (exists); `task_exec()`                                                  |  [ ]   |
| 💎  |   9   | §9 User CRT -- `crt0_pe.asm` Windows `_start`; `kernel32_stub.c` thin wrappers; `libcrt.a`            | §2 ABI; §7 working PE execution; `user/lib/` (exists)                                    |  [ ]   |
| 💎  |  10   | §10 Section 3's open findings -- shared import names; the owed plan, round and reconciliation passes | §3                                                                                         |  [x]   |
| ⭐  |  11   | §11 Native PE carries what EIF carried -- API version gate, `.imos` metadata, LZ4 sections, W^X, ASLR, signing| §4, §5; Q163, Q165                                                                         |  [ ]   |

---

## 1. Fix Ring-3 User-Mode Execution

**Release:** 1

Set `MSR_STAR` (SYSCALL/SYSRET CS selectors), `MSR_LSTAR` (`syscall_entry` address), `MSR_SFMASK` (clear IF on entry). Write `syscall_entry` in NASM: `SWAPGS`, save all registers (including R12-R15, RBX, RBP), dispatch by RAX, restore + `SYSRETQ`. Minimal ring-3 test: `SYSRET` to stub calling `SYS_EXIT(0)`.

**Files:** `include/kernel/gdt.h`, `include/kernel/smp.h`, `include/kernel/sched/syscall.h`, `src/kernel/sched/syscall_entry.asm`, `src/kernel/sched/syscall_fast.c`, `src/kernel/sched/syscall.c`, `src/kernel/smp/smp.c`, `src/kernel/main/boot_desktop.c`, `src/kernel/test/test_bulletproof.c`, `user/test/test_fastpath.c`, `user/test/test_fastpath_fuzz.c`

> [!NOTE]
> **GDT layout for STAR**: `include/kernel/gdt.h` already pins `GDT_KERNEL_CODE=0x08`, `GDT_KERNEL_DATA=0x10`, `GDT_USER_DATA=0x18`, `GDT_USER_CODE=0x20` (`GDT_USER_CODE == GDT_USER_DATA + 8` static-asserted). `STAR[47:32]=0x08`, `STAR[63:48]=0x10` (`SS=0x18|3`, `CS=0x20|3`), `LSTAR=syscall_entry`, `FMASK=0x47700` (`TF|IF|DF|IOPL|NT|AC`), `EFER.SCE=1` are programmed with readback verification on BSP (`syscall_init_fast()`) and quietly on every AP (`syscall_init_fast_ap()` in `ap_entry()`, audited via `per_cpu_data.syscall_fast_ok`). `syscall_entry.asm` uses `swapgs`, 16-byte-aligned kernel stack frame, preserves all 5 live Win64 syscall args (`rax`, `r10`, `rdx`, `r8`, `r9`) across transition tracing, validates canonical lower-half user RIP before restoring user RSP / `swapgs` / `o64 sysret`, sanitizes `R11`, and routes non-canonical RIP through `syscall_bad_return_rip()`. `syscall_dispatch_fast()` and `INT 0x2E` (`syscall_handler_2e()`) dispatch into the SSDT and propagate `TEB->LastErrorValue` via fault-recovering `copy_to_user()`. Legacy `INT 0x80` (`SYS_EXIT=3`, etc.) stays live for ELF compat while `SYSCALL` invokes SSDT services (`SSDT_NtClose=0x0000`, `SSDT_NtTerminateProcess=0x0033`, `SSDT_NtQuerySystemInformation=0x00D0`).

- [/] Verify GDT SYSRET order (`GDT_USER_CODE == GDT_USER_DATA + 8` static-asserted in `include/kernel/gdt.h`)
- [/] `syscall_init_fast()` / `syscall_init_fast_ap()` in `src/kernel/sched/syscall_fast.c` + `src/kernel/smp/smp.c`: `EFER.SCE`, `STAR`, `LSTAR`, `FMASK=0x47700` with readback verification on BSP and every AP
- [/] `src/kernel/sched/syscall_entry.asm`: `swapgs`, per-CPU `PCPU_SYSCALL_RSP0`, 16-byte stack alignment, callee-saved + 5-arg trace preservation, canonical RIP guard, `R11` sanitization, `verw`, `swapgs`, `o64 sysret`
- [/] `syscall_dispatch_fast()` in `src/kernel/sched/syscall_fast.c` and `syscall_handler_2e()` in `src/kernel/sched/syscall.c`: SSDT dispatch + fault-recovering `copy_to_user()` for `TEB->LastErrorValue`
- [/] `BP: SYSCALL/SYSRET` in `src/kernel/test/test_bulletproof.c`: live BSP MSR verification, per-CPU `syscall_fast_ok` audit, and `copy_to_user` fault-injection regression on `LastErrorValue`
- [/] Ring-3 `SYSCALL` proof in `user/test/test_fastpath.c` (Probes 1-7 + `SSDT_NtTerminateProcess` exit) and `user/test/test_fastpath_fuzz.c` (3-way `INT 0x80` / `SYSCALL` / `INT 0x2E` parity)
- [/] Legacy `INT 0x80` handler preserved in `src/kernel/sched/syscall.c` for ELF compat alongside `INT 0x2E` and `SYSCALL` SSDT paths
- [/] Ready for Orchestrator integration, full build/QEMU test verification, and final `[x]` stamp

## 2. Windows x64 Syscall ABI

**Release:** 1

`include/kernel/sched/abi.h`: Win32-named `SYS_*` constants mapping to existing numeric IDs. Windows x64 calling convention: args in RCX, RDX, R8, R9 (then stack), syscall number in RAX. New file I/O, process, memory, and UI syscall numbers.

**Files:** `include/kernel/sched/abi.h` (new), extend `include/kernel/sched/syscall.h`

> [!NOTE]
> `abi.h` maps Win32 names to the existing stable kernel numbers AND adds new ones: `SYS_CREATEFILE=60` (→ open/create file via VFS), `SYS_READFILE=61` (map to VFS read with HANDLE), `SYS_WRITEFILE=62`, `SYS_CLOSEHANDLE=63`, `SYS_SETFILEPOINTER=64`, `SYS_EXITPROCESS=3` (alias `SYS_EXIT`), `SYS_CREATEPROCESS=65`, `SYS_GETCOMMANDLINE=66`, `SYS_GETCURRENTPID=67`, `SYS_VIRTUALALLOC=68`, `SYS_VIRTUALFREE=69`, `SYS_VIRTUALPROTECT=70`, `SYS_MSGBOX=71`, `SYS_CREATEWINDOW=72`, `SYS_POSTMESSAGE=73`. Note: numbers 60–59 chosen to follow after `SYS_PRIVILEGE_REQUEST=59`. **Handle table**: user-mode file operations need a kernel handle table; `HANDLE` is an index into `task.handle_table[]` -- `struct kernel_handle { int type; union { vfs_node_t *node; } u; }`. Add `handle_table[64]` to `struct task`. **Dispatch**: `syscall_dispatch()` extended with new cases; WIN32-named cases just translate HANDLE→node and call existing VFS functions.

- [ ] `include/kernel/sched/abi.h`: Win32-named `SYS_*` constants; numbering from 60 up; all Win32 calling convention documented in comments
- [ ] `struct kernel_handle { int type; vfs_node_t *node; }` + `handle_table[64]` added to `struct task`
- [ ] `handle_alloc(task, node)` → returns HANDLE index; `handle_resolve(task, handle)` → `vfs_node_t *`
- [ ] `SYS_CREATEFILE` handler: `vfs_open(path)` → `handle_alloc()` → return HANDLE to user
- [ ] `SYS_READFILE/WRITEFILE/CLOSEHANDLE` handlers using `handle_resolve()`
- [ ] `SYS_VIRTUALALLOC/FREE/PROTECT` handlers: `vmm_alloc_user()` + page table flags
- [ ] `SYS_GETCURRENTPID`: return `task_current()->pid`
- [ ] `SYS_MSGBOX` stub: enqueue message box request to compositor
- [ ] Commit: `"kernel: win32 abi -- SYS_CREATEFILE/READFILE/WRITEFILE/CLOSEHANDLE/VIRTUALALLOC, handle table"`

## 3. PE Header Structures

Extend the authoritative `include/kernel/pe.h` (per `02-kernel-core/TODO-17-binary-system.md` XREF; no duplicate `include/pe.h`) with `pe_thunk_data64_t`, `pe_base_reloc_block_t`, `pe_base_reloc_entry_t`, relocation type constants, and alias macros alongside the existing DOS/COFF/optional/section/data-dir/import structs.

**Files:** extend `include/kernel/pe.h`, extend `src/kernel/test/test_exec.c`

> [!NOTE]
> `include/kernel/pe.h` is the single source of truth for PE32+ structures (`pe_dos_header_t`, `pe_coff_header_t`, `pe_optional_header64_t`, `pe_section_header_t`, `pe_data_directory_t`, `pe_import_descriptor_t`, `pe_import_by_name_t`, `pe_thunk_data64_t`, `pe_base_reloc_block_t`, `pe_base_reloc_entry_t`), with compile-time `_Static_assert`s on Microsoft PE/COFF ABI sizes and offsets (4-byte `'PE\0\0'` signature before the 20-byte COFF header, 32-bit `NumberOfRvaAndSizes` at offset `0x6C`). File-chosen headers can sit at unaligned offsets, so parsers read fields through `PE_FIELD` + `le*_at` byte loads rather than packed-pointer dereferences.

- [x] `include/kernel/pe.h` defines PE32+ header, section, import, thunk (`pe_thunk_data64_t`), and base-relocation (`pe_base_reloc_block_t`/`pe_base_reloc_entry_t`) structs with `_Static_assert` ABI checks and `PE_FIELD`/`le*_at` byte-safe accessors
- [x] Constants: `PE_DOS_MAGIC=0x5A4D`, `PE_SIGNATURE=0x4550`, `PE_MACHINE_AMD64=0x8664`, `PE32PLUS_MAGIC` (`PE_OPT_MAGIC_PE32PLUS=0x020B`)
- [x] Data directory indices: `PE_DIR_EXPORT=0`, `PE_DIR_IMPORT=1`, `PE_DIR_RESOURCE=2`, `PE_DIR_BASE_RELOC` (`PE_DIR_BASERELOC=5`), `PE_DIR_DEBUG=6`, `PE_DIR_TLS=9`, `PE_DIR_IAT=12`
- [x] Relocation types and helpers: `IMAGE_REL_BASED_ABSOLUTE=0`, `HIGH=1`, `LOW=2`, `HIGHLOW=3`, `HIGHADJ=4`, `DIR64=10`, plus `PE_RELOC_TYPE()` / `PE_RELOC_OFFSET()`
- [x] Section characteristics: `PE_SCN_CNT_CODE=0x20`, `PE_SCN_MEM_EXECUTE=0x20000000`, `PE_SCN_MEM_READ=0x40000000`, `PE_SCN_MEM_WRITE=0x80000000`
- [x] Import hint/name struct (`pe_import_by_name_t`, flexible `Name[]` after the 2-byte hint) and `test_pe_reloc_and_thunk_helpers` in `src/kernel/test/test_exec.c`
- [x] Commit: `"kernel: pe.h -- PE32+ struct definitions, constants, section/import/reloc descriptors"` (landed as `a42870a89` and the review fixes through `797c36ca1`)

**Test checkpoint:** `PE: import table bounds`, `PE: import table walk`, `PE: reloc+thunk helpers`, `PE: struct sizes` and `PE: import struct sizes` in `TEST_CAT_EXEC` pass; `bash tools/fuzz/run.sh pe` passes.

> **Test runner:** `scripts/debug/kernel/run-exec-tests.bat` (or `bash scripts/test.sh SUITE=exec`): every exec suite passes, the import-walk bounds included; `FUZZ_SECONDS=30 bash tools/fuzz/run.sh pe` passes

> **Verified:** 2026-12-01 | commit `797c36ca1` | 7/7 items | `bash scripts/build.sh` `=== BUILD OK ===` with the ceiling gate at 0x7fb000 (20 KiB free); full suite 38477 kernel + 17 user-mode pass; `tools/fuzz/run.sh pe` 30 s, 2,752,734 runs; every walker fix red on its parent and green on its commit
> **Quality reviewed:** 2026-12-01 | Codex: round 18, performance 3, completion 2 (23 passes: pass_cap 20 plus closing_cap 3) | rounds fixed with regressions: one terminator rule for the import walk, half-zero descriptors refused, names read to their NUL up to 4,096 characters, a name budget and a thunk budget of the image size so the walk stays linear, the fuzz harness requiring every name to end inside the image, and the kernel image ceiling gate (one implementation, fails closed, the advisory on one artifact) | open, filed in [§10](#10-section-3s-open-findings): the completion pass's shared-name P2, and the plan, round and reconciliation passes owed

> **Notes:** the import walk lives in `src/kernel/pe_validate.c` (`pe_walk_imports`) and is shared by the loader and the host fuzz target. It reads only inside the image, ends a descriptor list only at Name and FirstThunk both zero, and charges every name byte and every import to budgets set by SizeOfImage. The review also fixed the kernel image ceiling: `scripts/overnight/bss-headroom.py --gate` is the build's one check (an exclusive `__kernel_end` equal to the base is adjacent), and test BSS moved to `TEST_SCRATCH_KBUF` to keep 20 KiB of headroom.


## 4. PE Loader Core

`pe_load_ex(data, size, &entry)` (and `pe_load(data, size)`, which returns the entry VA or 0): validate `MZ`→`e_lfanew`→`PE\0\0`→COFF Machine==AMD64→PE32+ magic. Allocate `SizeOfImage` bytes at the preferred `ImageBase`; `pe_load_ex` returns `PE_ERR_ALLOC` for an occupied span (alternate-base placement with relocations is section 5). Map each section via `memcpy` raw→VA, zero BSS. `pe_load_ex` writes the entry VA on success.

**Files:** `src/kernel/pe.c` (new), `include/kernel/pe_loader.h` (new)

> [!NOTE]
> **VMM prerequisite (2026-04-04):** `vmm_set_user_page()` auto-splits 2 MiB huge pages on demand; `pe_load_core()` maps at the preferred `ImageBase` only after `pe_reserve_slot()` reserves it and `vmm_range_has_any_pte()` finds it empty (alternate-base placement is section 5). `vmm_destroy_user_pml4()` frees all dynamically split PT frames on process exit. However, per-process PML4s still share physical frames (identity-mapped clones) -- true process isolation requires unique physical backing per process (D3/T1§3).
> **Accepted XREFs (pre-existing OS-wide prerequisites owned outside §4):** PMM bitmap SMP locking (delivered by `03-memory-concurrency/TODO-03-advanced-allocator.md` section 1); `get_or_create_table` lock (`03-memory-concurrency/TODO-01-vmm-memory-protection.md`, item "VMM-wide kernel page-table-creation lock"); central kernel VA allocator and PE reserved-range rejection (`03-memory-concurrency/TODO-01-vmm-memory-protection.md`, items "Implement `vmm_map_mmio(phys_base, size)`" and "PE loader takes reserved kernel VA ranges from the central allocator"); fixed allocations over a loaded image (same file, item "Fixed allocations respect a live PE image"); protection changes before BSS first touch (same file, item "Protection changes over deferred PE BSS"); per-process physical isolation (same file, section 3 item "Per-process physical isolation"); SMP TLB shootdown IPI (`03-memory-concurrency/TODO-07-smp-phase2.md` §2); process-owned PE image handle teardown (`pe_unload()` on exit/replace/failed exec + unwind-reader lifetime pinning) and ring-3/active-CR3 1 GiB-boundary BSS first-touch integration test (`#7-pe-execution`).

> [!NOTE]
> `pe_load_ex(const uint8_t *data, uint64_t size, uint64_t *entry_va_out)`: (1) validate: `pe_validate()` (the existing validator), which reads every field with byte loads because the file chooses the offsets: `le16_at(data) == PE_DOS_MAGIC`; `le32_at(data + e_lfanew) == PE_SIGNATURE`; the COFF `Machine == PE_MACHINE_AMD64` and optional-header `Magic == PE_OPT_MAGIC_PE32PLUS` through `PE_FIELD`, never a typed-pointer dereference; return `PE_ERR_*` on any failure. (2) reserve preferred `ImageBase` span and reject collisions or reserved mmap/MMIO VA windows with `PE_ERR_ALLOC` (alternate-base placement is wired together with base relocations in section 5). (3) per section: copy file-backed pages via HHDM and defer pure zero-fill / BSS pages to demand-zero fault backing. (4) `*entry_va_out = image_base + opt->entry_point_rva`. **Error codes**: `PE_OK=0`, `PE_ERR_BAD_DOS=-1`, `PE_ERR_BAD_SIG=-2`, `PE_ERR_NOT_AMD64=-3`, `PE_ERR_NOT_PE32PLUS=-4`, `PE_ERR_ALLOC=-5`, `PE_ERR_BAD_LAYOUT=-6`, `PE_ERR_IMPORTS=-7`, `PE_ERR_NOT_EXE=-8` (not a program: judged after the headers validate and before the entry and layout, so a zero-entry DLL is NOT_EXE, not BAD_LAYOUT). Log each error via `klog(LOG_ERROR, "pe", "pe_load: %s", pe_strerror(err))`.

- [x] `include/kernel/pe_loader.h`: `pe_load_ex()`, `pe_unload()`, `pe_strerror()`, `pe_handle_demand_zero_fault()`, and `PE_OK`/`PE_ERR_*` codes (extending `include/kernel/pe.h`)
- [x] `pe_load()` / `pe_load_ex()`: header validation chain (`pe_preflight()`), atomic VA interval reservation + PTE collision check, per-section HHDM copy + demand-zero tail (`src/kernel/pe.c`)
- [x] `pe_strerror(int err)` -- human-readable error string for klog (`src/kernel/pe_validate.c`)
- [x] Handle `SizeOfImage` > VMM user space guard: `pe_preflight()` sets `PE_ERR_ALLOC` and `pe_load_ex()` logs `pe_strerror(err)` + returns `PE_ERR_ALLOC`
- [x] Handle section `raw_size=0` (BSS-only sections): recorded as demand-zero runs and zeroed on first touch (`test_pe_load_bss_and_demand_zero`)
- [x] `pe_validate()` keeps file-backed header views as `const uint8_t *` (structs only for `sizeof`/`offsetof`), so an odd `e_lfanew` never forms a misaligned typed pointer
  - Verified by `test_pe_validate_odd_lfanew` (`e_lfanew=0x81`) and `pe_validate.c` byte-pointer refactor.
- [x] Test: `test_exec.c` covers PE load, odd `e_lfanew`, `pe_load_ex` errors/`pe_strerror`, BSS demand-zero, map-failure rollback, and 65 separated demand-zero runs
- [x] Complete `pe_load()` rollback: `pe_map_file_pages()` maps its pages through `vmm_fill_user_pages()`, whose frames go back on a failure and `pe_unload()` detaches demand-zero runs + unmaps present pages (`test_pe_load_rollback_on_map_fail`)
  - The other half (sections past an RVA gap surviving `pe_rollback()`) is gone: since 2026-11-11 `pe_preflight` refuses gaps, so the mapped pages are one contiguous run from `ImageBase`.
- [x] Back zero-fill pages (BSS, alignment padding past a section's data) on first touch instead of at exec
  - Heap-sized per-image demand-zero run table (`1 + num_sections`), `pe_handle_demand_zero_fault()` wired into `vmm.c` `page_fault_handler()` with active-CR3 PDPT/PML4 sync, and recoverable `ensure_readable` backing during import walk.
- [x] Main round 2 (on f3b2a733d) findings, fixed in worker round-2 slice:
  - P1: swap-in/out claims exclusive slot ownership (`swap_temp_buf`-hosted metadata, zero added static `.bss`), uses `vmm_cas_active_pte_sw()` + atomic `vmm_clear_active_accessed()` + single-owner dirty-preserving short-write rollback, verifies a fresh sequentially-preallocated pagefile, releases displaced markers in `vmm_map_page()`, and pins PE image pages (`pe_is_image_va()`) as non-swappable (`src/kernel/mm/swap.c`, `src/kernel/mm/vmm.c`, `src/kernel/pe.c`).
  - P1: `RtlLookupFunctionEntry` and `RtlVirtualUnwind` read image metadata, `.pdata`, epilog bytes, and stack slots via `vmm_copy_active_nofault()` so `PAGE_NOACCESS`, deferred, unloaded, or unreadable targets fail safe without supervisor faults (`src/kernel/rtl/unwind.c`, `src/kernel/mm/vmm.c`).
  - P1: `task_exec_commit_cr3_grants()` revokes inherited parent PE demand-zero grants on reused CR3 before granting the replacement image, and `pe_ensure_page_backed_pinned()` keeps `active_faults` pinned through `vmm_sync_kernel_slot()` (`src/kernel/sched/task.c`, `src/kernel/pe.c`). Full per-process private PE page-table isolation across fork/exec/swap is tracked under §7.
  - P3: cold rollback retry test gates dormant-root and `pe_unload()` cleanup on `retry_rc == PE_OK` (`src/kernel/test/test_exec.c`).
  - P2 (boot_info fixture NULL running its suites) is fixed on main: the runner registers one failing setup case and no suites.
- [x] Main integration (2026-12-02, handoff 48e8768328): the suite failed 53 tests the worker could not run; fixed on main
  - The codes array was read at `ui + sizeof(UNWIND_INFO)` (6, the struct declares `UnwindCode[1]`), one slot late; now the 4-byte header (`UNWIND_INFO_HDR_SIZE`, static-asserted).
  - `vmm_copy_active_nofault` could not read kernel image frames (statics, the boot stack): the loader keeps the image out of the direct map (W^X). It now reads them through the image's linked range, verified against the kernel tables (`test_vmm_copy_active_nofault_image_frames`).
  - The `.pdata` test asserted the eager backing the performance pass removed; it now asserts the lazy design (two frames, page unbacked, unload returns both) and a `.text` OOM rollback.
- [x] Main round 3 (2026-12-02): swap and isolation findings filed with their owners; production boot does not start swap (only the `test_swap_roundtrip` kernel test calls `swap_init`)
  - Eviction shootdown, interrupted-eviction recovery and owner identity -> XREF: `03-memory-concurrency/TODO-04` section 1 (item: "Eviction frees or reads a detached frame only after an acknowledged TLB shootdown").
  - A forked child that execs keeps reach to the parent image's backed pages -> XREF: `03-memory-concurrency/TODO-01` section 3 (item: "Per-process physical isolation").
  - Fixed here: the unwind indirect-jump decoder sees only the snapshot's bytes; `vmm_set_user_range` checks a zero root before walking it.
- [x] Main round 4 (2026-12-02): a misaligned exception directory is refused like an out-of-image one (tested); no decoder test for the snapshot bound, since `avail` now comes from the same count EPI_FITS checks
- [x] Main round 5 (2026-12-02): the misaligned-directory test asserts the module records no pdata, which the pre-fix loader fails
- [x] Performance pass (2026-12-02): lowest-free PMM hint, footprint refused before any copy, pages written once, shorter BSS install, one fault lookup, batched epilog reads and teardown
- [x] Performance pass 2 (2026-12-02): a demand-zero page is claimed per page before its frame is taken (other pages fault in parallel), and admission counts page-table frames
- [x] Performance pass 3 (2026-12-03): admission counts page tables once per table, only for spans that take pages; the zero-fill test judges its own leaves
- [x] Performance pass 4 (2026-12-03): admission charges only page tables kernel_pml4 lacks (vmm_missing_table_levels); the OOM and unload tests judge the image's own frames
- [x] Performance pass 5 (2026-12-03): admission compares against frames no take holds provisionally (Q88); the load and unload tests track this task's own allocations and releases
- [x] Performance pass 6 (2026-12-03): a contested take no longer searches past its chunk in one hold (the hold ends after a failed recheck)
- [x] Round on 6b1c74985 (2026-12-03): the final admission check charges the page tables the deferred pages still need (pe_dz_need_frames); admission is tested with a missing PT (one table for three pages)
- [x] Round on 80b489e50 (2026-12-03): the final admission samples need and free once each; a test refuses a load one far table short and checks the whole rollback (fails with the need back to pages only)
- [x] Round on e434f9a56 (2026-12-03): the final admission free count is a per-call parameter (pe_test_load_final_free); the retry is admitted at exactly the pages plus the far tables
- [x] Performance on f907bf0f8 (2026-12-03): the BSS first-touch lookup binary-searches the sorted runs and computes CR3 authorization once per fault
- [x] Completion on d35c693e8 (2026-12-03): every allocation failure message carries pe_strerror with its step (tested on collision, map failure, lazy .pdata); prerequisites named by owning item
- [x] Completion on b6777b90b (2026-12-03): preflight and import failures name their step in one record; cold rollback checks use per-task tracking; occupied base returns PE_ERR_ALLOC (section 5 places elsewhere)
- [x] Completion on 67eb0805f (2026-12-03): the section text names pe_load_ex (PE_ERR_ALLOC on an occupied span, entry VA on success) and pe_load (entry VA or 0)
- [x] Completion on 1f883710c (2026-12-03): the VMM handoff names the two new 03-memory-concurrency/TODO-01 section 1 items (protection before BSS first touch, fixed allocations over a loaded image)
- [x] Completion on 0b315d042 (2026-12-03): the reserved-range item now names the fixed-window refusal that exists and the allocator work that remains; the isolation reference names its item; the swap note says only production boot leaves swap off
- [x] Completion on 0f86bf6d4 (2026-12-03): the P3 naming finding is fixed: dependency row, inputs and commit name `pe_reserve_slot`, `vmm_range_has_any_pte` and `vmm_map_page`; alternate-base placement stays section 5.
- [x] Completion on 9e6ba24bf (2026-12-03): the P2 offset finding is fixed: `pe_load_core` computes the section file offset in 64 bits and its page mapper (now `pe_map_file_pages`) takes a 64-bit offset.
- [x] Completion on 0e5256df3 (2026-12-03): the PE tests count frames on the per-task tracker and check all 16 BSS pages; `pe_section_page_copy` carries the 64-bit copy span, with a test past 4 GiB.
- [x] Completion on a1d3fb38d (2026-12-03): the section text names `pe_load_ex` and `PE_OK`, and the comparison row names the preferred-base reservation and PTE collision check.
- [x] Completion on fb7ab9f6d (2026-12-03): the `pe_exec` plan calls `pe_load_ex` once, since it resolves imports itself.
- [x] Completion on 410fd5c62 (2026-12-03): a PE32+ optional header is a 112-byte prefix plus its declared directories; a short one loads, one past `SizeOfOptionalHeader` is refused.
- [x] Completion on 9ea6ded05 (2026-12-03): no finding; the section is complete.
- [x] Main round 26, late plan and performance on 2c8aa0f9b (2026-12-03): the module record spans the mapped extent (an unaligned SizeOfImage maps whole); import names are read in one pass; write-plus-execute sections map as Windows maps them (Q97).
- [x] Main round 27 and performance on a3c32b08e (2026-12-03): IAT writes translate each page once and back a demand-zero page only on a miss; the import walk is tested with a name across a page boundary.
- [x] Round clean and performance on 0f9548536 (2026-12-03): each lookup-table page is checked readable once, not once per entry.
- [x] Round on ae5b0f085 (2026-12-03): a hint/name record shared by several lookup entries is read, charged and looked up once (per-walk memo); the name budget still refuses cycling long records.
- [x] Round on 3a511c306 (2026-12-03): a shared record is read and charged once whichever DLLs name it; only the export lookup repeats per DLL.
- [x] Round on 321aeeef4 (2026-12-03): the name budget reopened a third time, so it is replaced by a per-walk map of name bytes read; each byte is read once, no valid sharing is refused.
- [x] Round on 40957ec0f (2026-12-03): the name map is single pages taken as the walk reaches them (no contiguous run, none for an image without imports); an IAT slot over a name already read is refused.
- [x] Round on cd7974100 (2026-12-03): the walk keeps a second map of the bytes its IAT writes changed and never reads one as a lookup entry, descriptor, hint or name; a name-map page failure is tested through the loader.
- [x] Round on 485e46b09 (2026-12-03): descriptors sharing an IAT may replay the same values, but a write that changes a byte an earlier write installed is refused.
  - Every write, a replay included, counts against the per-image budget of SizeOfImage / 8 writes; replays succeed while the total fits (the `test_exec.c` replay-budget case refuses its third 900-entry replay in a 16 KiB image, 2,700 writes against 2,048).
- [x] Round on 52546e0c5 (2026-12-03): P3 only; a slot overlapping a filled one at its second byte is now tested too.
- [x] Performance on 0024e3663 (2026-12-03): the IAT writer reuses the last page it translated, and consecutive names on one page share its readability check.
- [x] Process launch takes programs only (PE_ERR_NOT_EXE), judged in pe_preflight before the entry; exec refuses others before the caller's image is replaced (exec_admit).
  - Refused: a DLL, a SYSTEM file, no EXECUTABLE_IMAGE, or a subsystem other than native, GUI or console.
  - SYS_EXEC admits before it replaces argv and environ; `user/test/test_process.c` sub-test 4b execs `notprog.dll` in process, survives with -1, and reads back its own EXEC_REFUSED=0 through NtQueryEnvironmentVariable (the exec offered 1).
- [x] exec claims the preferred span before anything changes (exec_reserve, pe_reserve) and loads into the claim, so a taken span returns -1 to an intact caller.
  - SYS_EXEC claims before argv and environ change and hands the claim to `task_exec_claimed`; other callers claim at task_exec's commit point.
  - `test_exec.c`: a taken span refuses with EBUSY and leaves the occupant intact; a held claim refuses any other load; a claim handed to a load naming another span is given back; a given-back claim frees the span.
  - Ring 3: `test_loader_pe.exe` execs its own file (its span is held by itself), gets -1, and reads back the EXEC_REFUSED=0 it set before the exec offered 1.
- [x] A PE entry is entered as a Win64 call: RSP 8 mod 16 with a zero return slot (task_exec); `test_loader_pe.exe`'s 16-byte locals faulted (#GP, movaps) without it.
- [x] Performance on 5cc71217f (2026-12-04): SYS_EXEC admits and claims with one validation (exec_reserve; task_exec takes the admitted claim); the import walk stops at the first failed IAT write.
- [x] Performance on e91d62368 (2026-12-04): validation writes no success record (default klog level is DEBUG); the load's line names base, entry and sections.
- [x] Performance on de72dc0c8 (2026-12-04): the import walk writes no per-DLL record; its completion line counts DLLs, resolved and stubbed imports.
- [/] NT probes reject buffers in a PE image (ceiling 0x7FFF0000, image base 0x140000000); raised with the User-PTE check. -> XREF: `02-kernel-core/TODO-10-kernel-security-hardening.md` §2
- [x] Commit: `"kernel: pe_load -- header validation, section mapping, BSS zero, preferred ImageBase reserved and collision-checked"` (add347abf)

> **Verified:** 2026-12-04 | commit `add347abf` | build OK | `bash scripts/build.sh` `=== BUILD OK ===`; full suite 40449 kernel + 17 user-mode PASS (`test_loader_pe.exe` self-exec collision PASS); smoke matrix 42/42 (578 s); static analysis 71 files clean; fuzz pe PASS
> **Quality reviewed:** 2026-12-04 | Codex: plan 2, rounds 36, performance 29, completion 50, reconciliation 4; last pass performance on add347abf clean | every finding fixed with a regression where code changed; a Win64 entry-stack defect found by the ring-3 fixture fixed | open: NT probes over a PE image, owned by `02-kernel-core/TODO-10-kernel-security-hardening.md` §2

## 5. Base Relocations

**Release:** 1

`pe_apply_relocations(base, data, delta)`: parse DataDirectory[5] (BASE_RELOCATION). Walk relocation blocks. For each `IMAGE_REL_BASED_DIR64` entry: add `delta` to the 64-bit value at `base + page_rva + entry_offset`. Skip type=0 (padding).

**Files:** extend `src/kernel/pe.c`

> [!NOTE]
> `pe_apply_relocations(uint8_t *base, const uint8_t *file_data, uint64_t delta)`: skip if `delta == 0` (loaded at preferred base -- no work needed). When `delta != 0`, reject immediately if `PE_FILE_RELOCS_STRIPPED` is set in COFF `Characteristics`. Require `NumberOfRvaAndSizes > PE_DIR_BASE_RELOC` before reading slot 5 (treat an undeclared slot as absent). If `dir_size == 0` -> return `PE_OK` (only when `PE_FILE_RELOCS_STRIPPED` is clear). Bound `[dir_rva, dir_rva + dir_size)` (both read from `DataDirectory[PE_DIR_BASE_RELOC]` with `PE_FIELD` + `le32_at` on `VirtualAddress`/`Size`) inside `SizeOfImage` with widened 64-bit arithmetic and walk the directory's declared byte count (never relying on a zero `page_rva` terminator). Require each block's image RVA to be 4-byte aligned, at least `PE_RELOC_BLOCK_HDR_SIZE` (8) bytes remaining, and an even `SizeOfBlock` in `[8, remaining]`; read header fields via `PE_FIELD` + `le32_at` and entries via `le16_at`. For `IMAGE_REL_BASED_DIR64`: validate `(uint64_t)page_rva + offset + 8 <= size_of_image` before an unaligned-safe 64-bit read-modify-write adding `delta`; for `IMAGE_REL_BASED_ABSOLUTE`: skip (padding); reject unsupported relocation types (never silently continue past unknown or multi-slot types such as `HIGHADJ`). Advance by `SizeOfBlock` bytes until the directory byte count is consumed.

- [ ] `pe_apply_relocations(uint8_t *image_base, const uint8_t *file_data, uint64_t delta)` -- skip if `delta==0`; reject nonzero `delta` when `PE_FILE_RELOCS_STRIPPED` is set
- [ ] Block walk: require `NumberOfRvaAndSizes > PE_DIR_BASE_RELOC`, 4-byte-aligned block RVA, even `SizeOfBlock` in `[8, remaining]`, bounded by directory byte count
- [ ] `IMAGE_REL_BASED_DIR64`: validate 8-byte target within `SizeOfImage` (64-bit math) and apply `delta` via unaligned-safe byte read/write
- [ ] `IMAGE_REL_BASED_ABSOLUTE`: skip silently (it's padding)
- [ ] Unsupported relocation types (including unimplemented `HIGHADJ`): `klog_err()` and reject the load rather than continuing with unpatched addresses
- [ ] On a preferred-span collision, reserve a free alternate span for a relocatable image (a fixed-base or RELOCS_STRIPPED image keeps PE_ERR_ALLOC) and relocate it before import resolution.
  - Test with the preferred span occupied by a live mapping: the mapping survives and the relocated program loads and runs. Section 4's collision refusal hands this here.
- [ ] Call `pe_apply_relocations()` from `pe_load()` after section mapping, passing `actual_base - preferred_base` as delta
- [ ] A `DIR64` target in a read-only section is patched through its backing frames (as `pe_write_iat_entry()` does), never a store through the read-only image VA under CR0.WP
  - Done when the section's acceptance test relocates a pointer held in a read-only section and the image keeps its final page permissions.
- [ ] Commit: `"kernel: pe_apply_relocations -- DIR64 delta patch, block walk, skip ABSOLUTE padding"`

## 6. Import Resolution

**Release:** 1

`pe_resolve_imports(base, data)`: parse DataDirectory[1] (IMPORT_TABLE). For each `IMAGE_IMPORT_DESCRIPTOR`, find matching built-in DLL stub table. For each `IMAGE_THUNK_DATA`: by name → name hash lookup; by ordinal → ordinal lookup. Write resolved function pointer to IAT. Fail with detailed klog on missing symbols.

**Files:** extend `src/kernel/pe.c`; `src/kernel/win32/dll_stubs.c` (new)

> [!NOTE]
> → XREF: `10-platform-services/TODO-08` -- Win32 API stubs (`CreateFile`, `ReadFile`, `CreateProcess`, `MessageBoxA`, etc.); §6 here wires the import resolver to find them; actual stub implementations live in TODO-08. For now: stubs return `PE_ERR_MISSING_IMPORT` with `klog_err("pe_import: unresolved: %s!%s", dll_name, func_name)` for any symbol not yet implemented. **Built-in DLL tables**: `typedef struct { const char *name; void *func; } dll_export_t`. Four tables: `kernel32_exports[]`, `user32_exports[]`, `gdi32_exports[]`, `ntdll_exports[]` -- each is a `{name, NULL}` stub array initially. `dll_find(name)` searches all four tables. **IAT write**: `pe_resolve_imports()`: read `DataDirectory[PE_DIR_IMPORT]` through `PE_FIELD` + `le32_at`; iterate `pe_import_descriptor_t` (stop at the first with `Name` and `FirstThunk` both zero; refuse one with exactly one of them zero, which the Windows loader would treat as the end; the image, not the declared size, bounds the list); `dll_name` at the descriptor's `Name` RVA; ILT/IAT walk: `thunk = le64_at(<entry>)`; if `thunk & PE_ORDINAL_FLAG64` → bits 62-16 must be zero (`PE_THUNK64_ORDINAL_RESERVED`, reject otherwise) → ordinal = low word → `dll_find_ordinal(dll, ordinal)`; else bits 62-31 must be zero (`PE_THUNK64_NAME_RESERVED`; reject the image otherwise, already enforced by `pe_walk_imports`) and the low 31 bits are the RVA of a `pe_import_by_name_t`, whose name starts `PE_IMPORT_HINT_SIZE` bytes in (`offsetof(pe_import_by_name_t, Name)`) → `dll_find_by_name(dll, name)` → if found: write `func_addr` with `pe_write_iat_entry()` (page-aware, spans two frames, honours final page permissions); else: `klog_err()` + `iat_entry = (uint64_t)pe_missing_import_stub` (stub that logs + calls `SYS_EXIT(1)`).

- [ ] `dll_export_t kernel32_exports[]` stub array (name=func_name, func=NULL for unimplemented); `user32_exports[]`, `gdi32_exports[]`, `ntdll_exports[]`
- [ ] `void *dll_find(const char *dll_name, const char *func_name)` -- case-insensitive DLL name match; scan export table
- [ ] `void *dll_find_ordinal(const char *dll_name, uint16_t ordinal)` -- ordinal lookup
- [ ] `pe_resolve_imports(uint8_t *base, const uint8_t *file_data)` -- ILT walk → IAT write
- [ ] `pe_missing_import_stub()` -- `klog_err("PE: missing import called")` + `syscall SYS_EXIT(1)` (in ASM or via C)
- [ ] Wire `pe_resolve_imports()` into `pe_load()` after relocations
- [x] Import RVA bounds never wrap: the shared walker (`pe_walk_imports`, `pe_validate.c`) checks by subtraction; tests refuse a DLL name RVA at 2^32 - 1 and a name record at the top of the 31-bit range.
- [ ] Commit: `"kernel: pe_resolve_imports -- IAT walk, dll_find name/ordinal, stub tables, missing import trap"`

## 7. PE Execution

**Release:** 1

`pe_exec(path)`: VFS load → `pe_load()` → TEB/PEB minimal setup (`PEB.ImageBaseAddress`, `TEB.StackBase/StackLimit`, `PEB.ProcessParameters.CommandLine`) → switch to ring-3 at PE entry point. Process exit via `SYS_EXITPROCESS` → kernel reclaims memory.

**Files:** extend `src/kernel/pe.c`, extend `src/kernel/sched/task.c`

> [!NOTE]
> `pe_exec(const char *path)`: VFS open → `vfs_stat()` for size → `pmm_alloc_contiguous(ceil(size/4096))` → `vfs_read()` → `pe_load_ex(data, size, &entry_va)` (returns `PE_OK` or a `PE_ERR_*` code; it maps the sections and resolves the imports itself, so `pe_exec` never walks the import table a second time; base relocations are the section 5 work and run inside the load, before import resolution). **User stack**: `stack_base = vmm_alloc_user(8192)`; set `RSP = stack_base + 8192 - 8` (align 16 - 8 for call convention). **TEB setup**: allocate 1 page at user VA; minimal `TEB { void *stack_base; void *stack_limit; void *TEB_self; }` at `FS`-relative base (set `FS_BASE` MSR to TEB VA). **PEB setup**: allocate 1 page; minimal `PEB { uint64_t image_base; void *process_parameters; }` at `TEB.PEB_ptr`. **`ProcessParameters`**: allocate 256 bytes; embed null-terminated command-line buffer at `cmd_line` field. **Ring-3 switch**: `task_create_user_with_entry(entry_va, name)` -- or direct: push user CS/SS/RFLAGS/RSP/entry on kernel stack + `iretq`. Set `RCX = entry_va` (SYSRET approach: not applicable here since we jump directly). Use `iretq` for initial launch: push `user_data|3`, `user_rsp`, `0x200` (RFLAGS IF), `user_code|3`, `entry_va`; `iretq`. **On exit**: `SYS_EXITPROCESS` or `SYS_EXIT` handler → `vmm_free_user(image_base, size_of_image)` + `vmm_free_user(stack_base, 8192)` + TEB/PEB free + `task_exit()`.

- [ ] `pe_exec(const char *path)` -- VFS load; `pmm_alloc_contiguous()`; one `pe_load_ex()` (it relocates and resolves imports)
- [ ] User stack: `vmm_alloc_user(8192)` + initial RSP setup
- [ ] TEB: 1-page user VA; `FS_BASE` MSR set to TEB VA; minimal `stack_base/stack_limit/self`
- [ ] PEB: 1-page user VA; `image_base` + `process_parameters` ptr; `CommandLine` buffer
- [ ] `iretq` ring-3 launch: kernel stack frame: `[user_data|3, user_rsp, 0x200, user_code|3, entry_va]` + `iretq`
- [ ] `SYS_EXITPROCESS` handler: `vmm_free_user(image_base, size)` + stack + TEB + PEB + `task_exit()`
- [ ] Owned PE image handle through `exec_load`/`task_exec`: call `pe_unload()` on exit, image replacement, and post-load exec failure with unwind-reader lifetime pinning before unmap (closes §4 review P2/P3)
- [ ] Per-process private PE image page tables (Spawned-by: §4 review): isolate PE hardware mappings across fork, exec replacement, and swap without shared `kernel_pml4` slots
- [ ] Test: ring-3 PE under per-process CR3 with deferred BSS crossing a 1 GiB PDPT boundary (valid touch, RO/NX protection exit `-11`, injected OOM exit `-12`, and launch/exit/relaunch at same base)
- [ ] Test: `pe_exec("C:\\Users\\Default\\hello.exe")` → serial log "Hello from ring 3!" + clean exit
- [ ] Commit: `"kernel: pe_exec -- TEB/PEB setup, iretq ring-3 launch, ExitProcess memory reclaim"`

## 8. EXE Format Precedence

**Release:** 1

`exec_load(path)`: try PE (first 2 bytes == `MZ` + valid PE signature) → if valid: `pe_exec(path)`. Else try ELF (`\x7FELF`) → `task_exec()` existing. Else error. `file_assoc_open` uses `exec_load` for `.exe` files.

**Files:** `src/kernel/exec.c` (new or extend `task.c`)

> [!NOTE]
> `exec_load(const char *path)`: read first 512 bytes (header probe) → if `*(uint16_t *)header == PE_DOS_MAGIC && valid_pe_sig(header)` → `pe_exec(path)`. Else if `*(uint32_t *)header == ELF_MAGIC` → `elf_exec(path)` (VFS load + `elf_load()` + ring-3 via existing path). Else `klog_err("exec_load: unknown format: %s", path)` + return error. **`valid_pe_sig`**: check `dos->e_lfanew < 512` && `*(uint32_t*)(header + e_lfanew) == PE_SIGNATURE`. **File association**: register `.exe` → `exec_load` in `file_assoc` default table (TODO-02 §1). The existing `task_exec()` called from shell commands continues to work for ELF binaries. **Format logging**: `klog(LOG_INFO, "exec", "Loading %s: format=%s", path, fmt_str)` for debuggability.

- [ ] `exec_load(const char *path)` -- 512-byte header probe; PE check first; ELF fallback; unknown = error
- [ ] `valid_pe_sig(const uint8_t *header512)` inline helper -- `e_magic + e_lfanew range + PE\0\0` check
- [ ] Shell `exec` command + `file_assoc_open(".exe", ...)` → route to `exec_load()`
- [ ] `klog(LOG_INFO, "exec", "format=PE32+/ELF/unknown")` for each launch
- [ ] Refresh stale exec comments: `src/kernel/exec.c:5` says only ELF is supported (ELF, EIF and PE32+ all register), `syscall.h:21` documents `SYS_EXEC(name, len)` (it takes path, argv, envp), `task.c` cites PE loading as future work
- [ ] Commit: `"kernel: exec_load -- PE32+ first, ELF fallback, format probe, .exe file assoc"`

## 9. Minimal User-Mode Runtime

**Release:** 1

`user/lib/crt0_pe.asm`: Windows `_start` entry (RCX=PEB ptr), sets up stack, calls `main(argc, argv)`, calls `ExitProcess(ret)`. `user/lib/kernel32_stub.c`: thin `CreateFile/ReadFile/WriteFile/ExitProcess/GetStdHandle` wrappers using `SYSCALL` instruction + Windows x64 calling convention. Compile to `user/lib/libcrt.a`.

**Files:** `user/lib/crt0_pe.asm` (new), `user/lib/kernel32_stub.c` (new), extend `user/include/windows.h` (new)

> [!NOTE]
> **`crt0_pe.asm`**: `section .text; global _start; extern main; extern ExitProcess`. `_start:` -- Windows PE entry point: `RCX = PEB ptr` on entry. Clear `RBP`. Parse `PEB->ProcessParameters->CommandLine` (UTF-16LE) → convert to `argc/argv` via `crt_parse_cmdline()`; push `argv`, `argc`; `call main`; `mov ecx, eax; call ExitProcess`. **`kernel32_stub.c`**: each function uses NASM-style inline asm or a `.asm` macro: `CreateFile(path, access, ...)` → `mov rax, SYS_CREATEFILE; mov rcx, path; syscall; ret`. Use `user/include/windows.h` type aliases (`HANDLE=uint64_t`, `DWORD=uint32_t`, `BOOL=int`, `LPCSTR=const char *`, `INVALID_HANDLE_VALUE=(HANDLE)(-1)`). **`GetStdHandle`**: return pre-assigned handles (stdin=0, stdout=1, stderr=2 -- same as kernel `SYS_WRITE` fd). **`WriteFile(handle, buf, n, written, NULL)`** → `mov rax, SYS_WRITEFILE; syscall`. **Build**: `Makefile` adds `user/lib/crt0_pe.asm` + `user/lib/kernel32_stub.c` to `libcrt.a`; PE user programs link with `-lcrt`.

- [ ] `user/include/windows.h`: `HANDLE`, `DWORD`, `BOOL`, `LPCSTR`, `LPVOID`, `INVALID_HANDLE_VALUE`, `GENERIC_READ/WRITE`, `OPEN_EXISTING/CREATE_ALWAYS`
- [ ] `user/lib/crt0_pe.asm`: `_start`; `RCX=PEB` entry; `crt_parse_cmdline()` stub; call `main(argc, argv)`; call `ExitProcess(ret)`
- [ ] `user/lib/kernel32_stub.c`: `CreateFile/ReadFile/WriteFile/CloseHandle/ExitProcess/GetStdHandle` using `SYSCALL` + Windows ABI
  - Also closes the callable-import gap. <- XREF: `02-kernel-core/TODO-17` §9 (item: "Make resolved imports CALLABLE")
- [ ] `crt_parse_cmdline()` in `crt0_pe.asm` or `kernel32_stub.c`: parse `argv[0]` from PEB CommandLine string
- [ ] Add `crt0_pe.o` + `kernel32_stub.o` to `user/lib/Makefile` → `libcrt.a`
- [ ] Update `user/hello.c` to use `#include <windows.h>` + `WriteFile(GetStdHandle(-11), "Hello\n", 6, NULL, NULL)`; compile as PE
- [ ] Commit: `"user: crt0_pe + kernel32_stub -- PE _start, ExitProcess, CreateFile/ReadFile/WriteFile stubs"`


## 10. Section 3's open findings

> **Spawned-by:** section 3 (review)

**Design:** n/a -- loader internals and review debt, nothing drawn

> **User impact:** section 4 fixed the import error for executables that share long hint/name records. This follow-up checks that each DLL supplies its own binding and closes the outstanding reviews.

Section 3 reached its then-current limit of 23 passes; what its last passes found and the passes it could not run are filed here.

- [x] Import thunks can share a long hint/name record across DLLs without exhausting a name budget.
  - Section 3's completion at `797c36ca1` found repeated reads rejected valid images. Section 4's `de454a559` (originally `321aeeef4`) cached shared records across DLLs but still charged cache misses.
  - `5d55ceb7d` replaced the budget and cache with a map of bytes scanned. Today `pe_check_func_name` uses pages supplied by `ops->name_seen_page`. The scan stops at an already checked suffix, while each DLL still resolves the name independently.
- [x] Retrospective plan review of section 3 and the follow-up at `7a2d14df8` (2026-12-12, `direct:20261212-183423-1770930`). The two coverage findings are addressed below.
- [x] Round `direct:20261212-184138-1906389` checked section 3's final-byte test and thunk budget in `3078a2ee8..797c36ca1` against the current walk. Both thunk kinds count toward the limit.
- [x] Reconciliation `direct:20261212-192011-2761538` closed section 3's completion finding at `797c36ca1` against `cc47375e4`, including shared-name scanning, DLL bindings and ordinal replay limits.
- [x] Check all eight 64-bit IAT slots and their zero terminators in `test_pe_walk_imports`. With one mock index for both DLLs the four kernelbase slots failed (66 instead of 323). With distinct indices all eight passed.
  - The shared name spans two pages. The one-page control gave nine checks instead of ten. With the name at `0xC00`, eight DLL checks and two name-page checks passed. Rescanning the name would revisit the first page.
- [x] Verify the section 3 checkpoint on `test_exec.c` blob `586eac1f1` (2026-12-12).
  - `PE: import table walk` 67/67, `PE: import table bounds` 63/63, `PE: struct sizes` 5/5, `PE: import struct sizes` 5/5 and `PE: reloc+thunk helpers` 12/12.
  - The exec run passed 3,055 kernel and 17 user-mode tests. The PE fuzz target passed 906,461 runs in 30 seconds.

**Test checkpoint:** `PE: import table walk` binds all eight slots to the correct alternating DLL exports from one long name, leaving each terminator intact. `PE: import table bounds` accepts two ordinal table replays and stops the third at 2,048 writes.

> **Test runner:** `bash scripts/test.sh SUITE=exec` for the import walk, bounds, layout and helper tests, then `FUZZ_SECONDS=30 bash tools/fuzz/run.sh pe`.

> **Notes:**
> - `src/kernel/test/test_exec.c` checks eight DLL-specific bindings and their terminators using one shared name across two pages.
> - The exec category runs the fixture through `pe_walk_imports` with mock lookup and write callbacks.
> - This covers section 3's shared-name finding against section 4's scanner.
> - [Win32 PE loader](../../docs/services/win32-pe-loader.md) describes the import walk.
> - Section 6 owns the built-in DLL export tables and runtime import resolution.

> **Verified:** 2026-12-12 | commit `cc47375e4` | 6/6 items | build OK | CI parity 42,281 kernel + 17 user-mode PASS | same test blob before plan rebase: KVM 42,303 + 17, matrix 50/50, WHPX DESKTOP_READY with two baselined timing misses
> **Quality reviewed:** 2026-12-12 | Codex 8x (plan, 4 rounds, performance, completion, reconciliation) | 5L fixed, 0 open | scope: kernel-code-quality

---

## 11. Native PE carries what EIF carried

**Release:** 1

> **Spawned-by:** root

**Design:** n/a -- loader internals, nothing drawn

PE32+ is the native program format and EIF is frozen (`todo/answers.md` Q163). EIF's strengths move here so an SDK program built once for Windows and Impossible OS loads as strictly as an EIF did. Already on the PE path and not repeated: canonical-range and overlap checks before a byte is copied (`pe_preflight`, `src/kernel/pe_validate.c`), per-section page protection (`src/kernel/pe.c`), module registration with the real image range, and a caller that runs on after a refused exec (section 4).

- [ ] An `.imos` section (a fixed header plus bounded key/value records) parsed by `pe_preflight`: absent on a Windows image, malformed refused before mapping; host fuzz target and seed in `tools/fuzz/`
- [ ] API version gate: a native image names the Impossible API version it needs in `.imos`; a newer one than the kernel's is refused with its own status and a klog naming both versions
- [ ] Metadata: name, version, publisher and icon resource name from `.imos`, kept with the loaded module and readable by the shell (replaces 02-kernel-core/TODO-20 section 5 for new programs)
- [ ] LZ4 sections: a section `.imos` marks compressed is decompressed with the vendored LZ4 into its mapped span before protection is applied; a size or bound mismatch refuses the image
- [ ] W^X: a native image (one carrying `.imos`) with a section both `IMAGE_SCN_MEM_WRITE` and `IMAGE_SCN_MEM_EXECUTE` is refused; a Windows image keeps loading and is logged once
- [ ] ASLR: an image with `IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE` and relocations loads at a CSPRNG-chosen 64 KiB-aligned base, with a measured entropy floor over many loads
  - Depends on section 5's relocations; the per-boot seed is 03-memory-concurrency/TODO-02's.
- [ ] Signing: an Authenticode-signed image is verified before mapping (Q165), through 02-kernel-core/TODO-19 section 4 (item: "PE: parse `WIN_CERTIFICATE`"); an unsigned image follows the code-integrity policy
- [ ] An SVG app icon in `.rsrc` as a custom resource type, read by 09-desktop-shell/TODO-02 section 9 (replaces 02-kernel-core/TODO-20 section 12)
- [ ] Commit: `"kernel: pe -- native images carry metadata, version gate, compression, W^X, ASLR and signing"`

**Test checkpoint:** `PE: native image` tests load an image with and without `.imos`, refuse a newer API version, a malformed record, a W+X section and a bad LZ4 span before mapping, read back the metadata, and load one relocatable image at many bases above the entropy floor; the PE fuzz target covers the `.imos` parser.

---

## OS Comparison


| ⭐  | Feature                                                              | 🪟 Win11                                                                         | 🐧 Linux                                                                   | 🚀 Impossible OS                                                              |
| --- | -------------------------------------------------------------------- | -------------------------------------------------------------------------------- | -------------------------------------------------------------------------- | ----------------------------------------------------------------------------- |
| ⭐  | Ring-3 execution via `SYSCALL`/`SYSRET` with correct STAR/LSTAR MSRs | ✅ `SYSCALL`/`SYSRET`; `KiSystemCall64` entry; `SWAPGS`; per-CPU                 | ✅ `SYSCALL`/`SYSRET`; `entry_SYSCALL_64`; per-CPU `rsp_scratch`; `swapgs` | ⬜ §1 -- `[Opus]` STAR reorder + `SWAPGS`                                     |
| ⭐  | Windows x64 syscall ABI                                              | ✅ `NtUserCall*`; `NtCreateFile`; HANDLE objects; kernel                         | ✅ `int 0x80`/`SYSCALL`; RDI/RSI/RDX/RCX; fd integers                      | ⬜ §2 -- `⭐` native Win32 ABI --                                             |
| 💎  | PE32+ header structures                                              | ✅ Native PE32+ format; ntdll `LdrLoadDll`;                                      | ⚠️ No native PE; Wine `pe_loader.c`;                                       | ✅ §3 -- `include/kernel/pe.h`; asserted layouts, byte loads                  |
| 💎  | PE loader                                                            | ✅ `ntdll!LdrpMapViewOfSection`; ASLR; NX sections; signed-image                 | ⚠️ Wine `pe_loader.c`; `ld-linux` for ELF;                                 | ⬜ §4 -- `pe_load_ex()`; preferred base, PTE collision check                  |
| 💎  | Base relocations                                                     | ✅ ASLR always randomizes; full reloc                                            | ⚠️ Wine handles PE relocs; ELF                                             | ⬜ §5 -- `pe_apply_relocations()` DIR64 walk; skip ABSOLUTE                   |
| 💎  | Import resolution                                                    | ✅ `LdrpResolveForwarders`; delay-load; ordinal + name;                          | ⚠️ Wine `LoadLibrary` emulation; ELF uses                                  | ⬜ §6 -- `pe_resolve_imports()` + built-in `kernel32/user32/gdi32/ntdll` stub |
| ⭐  | PE execution                                                         | ✅ `ntdll!LdrInitializeThunk`; full TEB/PEB; LdrpInitialize; KiUserApcDispatcher | ⚠️ No native PE exec; Wine                                                 | ⬜ §7 -- `⭐` native kernel TEB/PEB (no                                       |
| 💎  | Format precedence                                                    | ✅ PE only (no ELF); `NTDLL`                                                     | ✅ ELF only (no PE); `binfmt_misc`                                         | ⬜ §8 -- `⭐` both PE32+ and ELF                                              |
| ⭐  | User CRT                                                             | ✅ `msvcrt.dll`; `ucrt`; `vcruntime`; full CRT                                   | ✅ `glibc`/`musl` crt0; `ld-linux` dynamic linking;                        | ⬜ §9 -- `⭐` minimal `libcrt.a` maps Win32                                   |

> **After §1–§9:** Impossible OS executes native Win32 PE32+ binaries -- not via emulation, but because PE is the native format and Win32 is the native API. The `⭐` advantages: the ring-3 transition uses the same `SYSCALL`/`SYSRET` + `SWAPGS` + per-CPU GS approach as Windows NT; TEB/PEB are set up natively in the kernel (no WINE-style userspace setup); and `libcrt.a` maps `CreateFile/ReadFile/WriteFile` directly to kernel syscall numbers (zero DLL-load overhead at startup).

## Verification

- [ ] `bash scripts/build.sh clean` → `tail -1 build/build.log` → `=== BUILD OK ===`
- [ ] Minimal ring-3 test: `SYSRET` to stub calling `SYS_EXIT(0)` → serial log "ring3 test OK"; QEMU `-d int` shows no fault
- [ ] `pe_load_ex()` returns `PE_OK` on a hand-crafted minimal PE32+ binary → `entry_va_out` within image; all sections mapped
- [ ] Relocation test: load PE at non-preferred base → `pe_apply_relocations()` patches all DIR64 entries → no access violation
- [ ] `pe_resolve_imports()` on a binary importing `ExitProcess@kernel32` → IAT entry filled with stub address; missing import → `klog_err` + `pe_missing_import_stub` installed
- [ ] `pe_exec("C:\\hello.exe")` → runs in ring-3 → `WriteFile` output appears on serial → `ExitProcess(0)` → process cleaned up; no memory leak
- [ ] Open `hello.exe` (PE) via shell → `exec_load()` detects PE format; open `.elf` binary → ELF path taken
- [ ] `hello.c` compiled as PE32+ with `libcrt.a` → writes "Hello from Win32!" to stdout via `WriteFile`/`GetStdHandle`
- [ ] Commit: `"win32: ring3 fix, PE loader, IAT resolution, TEB/PEB, pe_exec, crt0_pe -- PE32+ execution complete"`
