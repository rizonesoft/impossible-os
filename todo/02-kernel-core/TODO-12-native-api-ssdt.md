---
schema_version: 1
id: native-api-ssdt
domain: 02-kernel-core
status: active
title: "TODO-12 -- Native API Layer (Nt/Zw)"
---

# TODO-12 -- Native API Layer (Nt/Zw)

> **Validated:** 2026-06-28 | validate-todo-file clean (structure / IO table / XREF / test wiring); added 29 missing inter-section `---` separators
> **Gap-audited:** 2026-06-28 | parity-research-analyst (sonnet, todo-plan) 35-feature inventory + 13 gaps; codex-gap-audit red-team (needs-attention, 4 valid). Filed: G4 GUI-thread conversion (§4, XREF D08 T15/T16), G9 RtlNtStatusToDosError broad coverage (§11 false-completeness, 12->classes), G12 NtGetNextProcess/Thread 0x0202/0x0203 (§7, XREF T21 §4), G13 ProcessMitigationPolicy classes (§7, hands SystemCallDisablePolicy to §25). Already-owned (Branch C, not filed): G5 Win32k-lockdown->§25 filter, G6 KUSD-time->D02 T08 §12 / T11 §9, G8 KPTI->D02 T10 KPTI/TODO-33, G12/G13 cross-owned T21. Rejected: G2 Win11-internal SSDT byte-format minutiae.

> **Goal:** Replace the ad-hoc INT 0x80 / POSIX-numbered `SYS_*` dispatch table with a complete NT native API layer: `NTSTATUS` return values, `NtXxx`/`ZwXxx` naming, a `SYSCALL`/`SYSRET` fast path, a numbered System Service Descriptor Table (SSDT) with 475 service entries, and the `NtCurrentTeb()` / `NtCurrentPeb()` inline contract. This is the exact interface that `ntdll.dll`, CSRSS, Win32k, and every driver framework use to talk to the kernel. This TODO is the **master registry** for all NT syscall endpoints -- some are implemented here, others are implemented by domain-specific TODOs but get their SSDT slots reserved and documented here.

> [!IMPORTANT]
> **Current state:** `syscall.c` dispatches via `INT 0x80` with Linux-style `SYS_WRITE=1`, `SYS_READ=2`, … `SYS_MUNMAP=38`. Return value is a plain `int64_t`. No `NTSTATUS`, no `NtXxx`/`ZwXxx` entry points, no `SYSCALL`/`SYSRET` MSR setup, no SSDT. The existing 22 syscalls are the migration starting point; none are deleted here.

> **Moved numbers:** 38 (its items are in section 36)

## Inputs

- [`include/kernel/sched/syscall.h`](../../include/kernel/sched/syscall.h)
- [`src/kernel/sched/syscall.c`](../../src/kernel/sched/syscall.c)
- [`src/kernel/sched/task.c`](../../src/kernel/sched/task.c) -- `task_exec`, ring-3 entry frame
- [`src/kernel/smp/smp.c`](../../src/kernel/smp/smp.c) -- MSR_GS_BASE, per-CPU data
- [`include/kernel/msr.h`](../../include/kernel/msr.h) -- MSR_IA32_STAR, MSR_IA32_LSTAR, MSR_IA32_FMASK already defined
- [`include/kernel/gdt.h`](../../include/kernel/gdt.h) -- GDT_KERNEL_CODE, GDT_USER_CODE selectors
- → XREF: `TODO-05-object-manager.md` -- Ob-routed NtXxx functions (NtClose, NtDuplicateObject, NtQueryObject, NtOpenDirectoryObject, NtQueryDirectoryObject already implemented); SSDT entries for file/process/sync depend on TODO-05 §2–§10
- → XREF: `TODO-11-peb-teb-user-abi.md §5–§8` -- `swapgs` in syscall entry/exit uses the TEB GS contract; KERNEL_GS_BASE per-task
- → XREF: `TODO-01-kernel-init-sequencing.md §5` -- syscall/SSDT fast path init runs in Phase 3 (`boot_desktop.c`, after scheduler, alongside `ssdt_init`); Phase-3 ownership accepted in TODO-01 §5 (consistent with §4 `ssdt_init` Phase-3)
- → XREF: `TODO-08-time-filetime-management.md §8–§9` -- NtSetTimerResolution/NtQueryTimerResolution (§8), NtQuerySystemTime/NtSetSystemTime/NtQueryPerformanceCounter (§9); service numbers reserved in §2
- → XREF: `TODO-23-exception-dispatch-seh.md §5` -- NtRaiseException and NtContinue; SSDT indices reserved in §4
- → XREF: `TODO-15-security-reference-monitor.md §8,§12` -- §8 SeAccessCheck bypasses for kernel-mode (ZwXxx) callers; §12 wires NtAccessCheck, NtOpenProcessToken, etc. to SSDT
- → XREF: `TODO-24-alpc-message-ports.md §8-§9` -- ALPC port syscalls (NtCreatePort, NtAlpcSendWaitReceivePort, etc.); SSDT indices reserved in §4
- → XREF: `TODO-14-registry-completion.md §5` -- Registry syscalls (NtCreateKey, NtOpenKey, NtSetValueKey, etc.); SSDT indices reserved in §5
- → XREF: `TODO-26-power-management.md §12` -- NtSetSystemPowerState, NtInitiatePowerAction; SSDT indices reserved in §4
- → XREF: `TODO-02-kernel-configuration-policy.md §8` -- `SystemKernelConfigInformation`, `NtQuerySystemConfiguration`, and `NtSetSystemConfiguration` extend the system-information/config ABI
- → XREF: `TODO-29-kernel-debugger-kd-protocol.md §13` -- NtDebugActiveProcess, NtWaitForDebugEvent; SSDT indices reserved in §4
- → XREF: `TODO-23-exception-dispatch-seh.md §13` -- ProbeForRead/ProbeForWrite safe probing used by §12 and all NtXxx handlers
- → XREF: `TODO-10-kernel-security-hardening.md` -- SSDT integrity protection (§27) complements KASLR and SMEP/SMAP
- → XREF: `08-graphics-ui/TODO-15-win32k-shadow-ssdt.md §7` -- Win32k user-mode callback dispatch via §26 KeUserModeCallback; shadow SSDT stub registered in §5
- → XREF: `08-graphics-ui/TODO-A-Win32k-Shadow-SSDT-Master-Table.md` -- canonical 1300-row Table 1 slot map (`0x1000+`); keep `WIN32K_SSDT_*` constants aligned here when Win32k grows
- → XREF: `08-graphics-ui/TODO-16-win32k-shadow-native-api.md` -- Table 1 routing, bounds, and NTSTATUS contract (companion to this file for shadow SSDT only)
- → XREF: `TODO-07-irql-model-dpcs.md §11,§12` -- KAPC object type and APC delivery mechanism; NtQueueApcThread (SSDT 0x0043) and NtQueueApcThreadEx (SSDT 0x0380) consume KeInitializeApc/KeInsertQueueApc
- → XREF: `TODO-21-process-model-extensions.md §4,§5,§8,§10,§11,§13` -- §4 priority class, §5 scheduling policy, §8 accounting fields, §10 CPU affinity, §11 mitigation policy all flow through `NtSetInformationProcess`/`NtQueryInformationProcess` (§10 of this TODO); §13 wires Job Object SSDT entries 0x0160–0x0167; §12 pledge check integrates into the SSDT dispatcher alongside §25 syscall filter
- → XREF: `TODO-31-kernel-bulletproofing.md` §7 -- SSDT_MAIN_COUNT / last-index static asserts keep this TODO's syscall table in sync with `service_numbers.h`
- → XREF: `TODO-20-eif-full-implementation.md` §4-§7 -- EIF API version and import dispatch (including optional stubs) depend on SSDT layout and bounds enforced in this TODO
- → XREF: `00-infrastructure/TODO-04-usermode-test-framework.md §10` -- user-mode `test_win32.exe` tracks Win32 stubs delivered from this TODO §5

## Outcome

- All syscalls return `NTSTATUS`; `STATUS_SUCCESS = 0`, `STATUS_FAILURE` codes for errors.
- `NtXxx` entry points are the user-mode callable names; `ZwXxx` are the kernel-mode aliases.
- `SYSCALL`/`SYSRET` fast path replaces `INT 0x80`; `INT 0x2E` kept as compatibility fallback.
- A numbered SSDT table with 477 entries (`SSDT_MAIN_COUNT`) maps service indices to kernel functions; `ntdll` stubs call by index.
- The existing 22 `SYS_*` calls are migrated to `Nt`-named equivalents at stable indices.
- `NtCurrentTeb()` (`mov rax, gs:[0x30]`) and `NtCurrentPeb()` (`mov rax, gs:[0x60]`) return correct values per TODO-11.
- All endpoint categories covered: file I/O, process/thread, memory, sync, registry, security/token, sections, timers, ALPC ports, debug, power, namespace, system info, atoms.
- Per-process syscall filtering allows processes to restrict which syscalls their children can invoke -- parity with Win11 SystemCallDisablePolicy and Linux seccomp-bpf.
- `KeUserModeCallback()` enables the kernel to call user-mode functions (window procedures, hooks) and await their return via `NtCallbackReturn`.
- SSDT pages are hardware write-protected after init -- simpler and more secure than PatchGuard periodic checksums.

## Implementation Order

| ⭐  | Order | Deliverable                                                                                                                | Depends On                              | Status |
| --- | :---: | -------------------------------------------------------------------------------------------------------------------------- | --------------------------------------- | :----: |
| 💎  |   1   | NTSTATUS type and canonical status codes                                                                                   | --                                      |  [x]   |
| 💎  |   2   | SYSCALL/SYSRET fast path (IA32_LSTAR)                                                                                      | TODO-11 §5–§8                           |  [x]   |
| 💎  |   3   | INT 0x2E compatibility path                                                                                                | §2                                      |  [ ]   |
| 💎  |   4   | System Service Descriptor Table (SSDT) -- 477 entries                                                                      | §1                                      |  [/]   |
| 💎  |   5   | Nt/Zw naming and existing syscall migration                                                                                | §1, §4                                  |  [x]   |
| 💎  |   6   | NtCreateFile / NtOpenFile / NtClose / NtReadFile / NtWriteFile                                                             | §5, TODO-05 §2                          |  [ ]   |
| 💎  |   7   | NtCreateProcess / NtCreateThread / process-thread lifecycle                                                                | §5, TODO-05 §2                          |  [ ]   |
| 💎  |   8   | Sync objects + NtWaitForMultipleObjects                                                                                    | §5, TODO-05 §6                          |  [x]   |
| 💎  |   9   | Virtual memory (alloc, free, protect, lock)                                                                                | §5                                      |  [/]   |
| 💎  |  10   | NtQuerySystemInformation / NtQueryInformationProcess                                                                       | §5                                      |  [ ]   |
| ⭐  |  11   | Extended error information (IOSB + TEB LastError)                                                                          | §5, TODO-11 §1                          |  [x]   |
| ⭐  |  12   | ZwXxx kernel-mode alias layer with privilege assertion                                                                     | §4, §5                                  |  [x]   |
| 💎  |  13   | File metadata and device control                                                                                           | §6                                      |  [x]   |
| 💎  |  14   | Registry syscalls (core CRUD)                                                                                              | §5                                      |  [x]   |
| 💎  |  15   | Registry syscalls (advanced: flush/notify/save/hive)                                                                       | §14, TODO-14 §4                         |  [ ]   |
| 💎  |  16   | Token open/query/adjust syscalls                                                                                           | §5, TODO-15 §7                          |  [ ]   |
| 💎  |  17   | Directory and symbolic link object syscalls                                                                                | §5, TODO-05 §3                          |  [ ]   |
| 💎  |  18   | Section and memory-mapped file syscalls                                                                                    | §5, TODO-05 §7                          |  [ ]   |
| 💎  |  19   | Timer control syscalls                                                                                                     | §5, TODO-08 §8,§9                       |  [ ]   |
| 💎  |  20   | Legacy LPC port syscalls (stubs; engine TODO-09 §7)                                                                        | §5, TODO-09 §7                          |  [/]   |
| 💎  |  21   | Exception and debug syscalls                                                                                               | §5, TODO-23 §5                          |  [/]   |
| 💎  |  22   | Power and system control                                                                                                   | §5, TODO-26 §20                         |  [/]   |
| 💎  |  23   | Atom, locale, and miscellaneous                                                                                            | §5                                      |  [x]   |
| ⭐  |  24   | Syscall audit and tracing hook                                                                                             | §4                                      |  [ ]   |
| 💎  |  25   | Per-process syscall filtering (seccomp / SystemCallDisable)                                                                | §4, §7                                  |  [x]   |
| 💎  |  26   | Kernel-to-user mode callback dispatch (KeUserModeCallback)                                                                 | §2, TODO-11 §9                          |  [/]   |
| ⭐  |  27   | SSDT integrity protection (hardware write-protect)                                                                         | §4                                      |  [/]   |
| 💎  |  28   | Extended directory enumeration classes                                                                                     | §6, §13                                 |  [x]   |
| 💎  |  29   | Token lifecycle + SRM access check syscalls                                                                                | §16, TODO-15 §7,§8                      |  [ ]   |
| 💎  |  30   | Generic object management (make-temp/perm, set-info, compare)                                                              | §17, TODO-05 §1,§9                      |  [/]   |
| 💎  |  31   | Modern ALPC port syscalls                                                                                                  | §20, TODO-24 §8-§9                      |  [x]   |
| 💎  |  32   | Post-ship follow-up backfill (2026-07-31 cohort)                                                                           | --                                      |  [ ]   |
| 💎  |  33   | Legacy `SYS_*` number allocation across roadmaps                                                                           | §4                                      |  [ ]   |
| 💎  |  34   | Per-service SSDT argument counts                                                                                           | §4                                      |  [x]   |
| 💎  |  35   | Review follow-up: Native signatures of the file services                                                                   | §34                                     |  [x]   |
| 💎  |  36   | Review follow-up: NT service options, ALPC waits and timers                                                                | §34                                     |  [ ]   |
| 💎  |  37   | Review follow-up: Thread lifetime                                                                                          | §34                                     |  [ ]   |
| 💎  |  39   | Review follow-up: Costs of a native call and ring-3 checks                                                                 | §34                                     |  [ ]   |
| 💎  |  40   | Review follow-up: Costs of a registry query                                                                                | §34                                     |  [ ]   |
| 💎  |  41   | Review follow-up: Native signatures of thread and process creation                                                         | §35                                     |  [ ]   |
| 💎  |  42   | Review follow-up: Handle widths and the remaining native signatures                                                        | §41                                     |  [ ]   |
| 💎  |  43   | Review follow-up 2: Native signatures of the file services -- 6 left when its review chain stopped                         | §35                                     |  [x]   |
| 💎  |  44   | Review follow-up 3: Native signatures of the file services                                                                 | §43, 05-storage-filesystems/TODO-04 §17 |  [x]   |
| 💎  |  45   | FAT32 chain trust: one repair rule and checked successors                                                                  | §44                                     |  [ ]   |
| 💎  |  46   | FAT32 write-path performance: growth, gaps and first clusters                                                              | §45                                     |  [ ]   |
| 💎  |  47   | Review follow-up 4: Native signatures of the file services -- 6 left when its review chain stopped                         | §44                                     |  [x]   |
| 💎  |  48   | File names in every script through the native calls                                                                        | 05-storage-filesystems/TODO-04 §25      |  [x]   |
| 💎  |  49   | Volume facts from the volume: serial, sizes and file system name                                                           | §48                                     |  [x]   |
| 💎  |  50   | Native file paths the Windows way: NtDeleteFile and handle-relative names                                                  | §48                                     |  [ ]   |
| 💎  |  51   | Review follow-up: Volume facts from the volume: serial, sizes and file system name -- 3 left when its review chain stopped | §49                                     |  [x]   |
| 💎  |  52   | Review follow-up: The mount check trusts one read, and power off waits for a running hive save                             | §51                                     |  [x]   |
| 💎  |  53   | Review follow-up 5: Native signatures of the file services -- 3 left when its review chain stopped                         | §47                                     |  [ ]   |

> 💎 = parity -- Windows NT and Linux both have equivalents for these categories.
> ⭐ = exclusive -- the ZwXxx privilege layer, the audit hook, SSDT integrity protection, and the IOSB/LastError unified path go beyond what Linux offers.

> [!IMPORTANT]
> **Self-contained execution model:** §1 through §5 (NTSTATUS, SYSCALL/SYSRET, INT 0x2E, SSDT, migration) are fully self-contained, no external blockers. §9 through §12, §24 through §28 are also unblocked. Sections §6 through §8, §13 through §23 wire domain-specific syscalls through the SSDT and depend on their respective domain TODOs (Object Manager, Registry, SRM, ALPC, etc.). This is by design: this TODO is the **master registry** for all NT syscall endpoints. Domain TODOs implement the logic; this TODO provides the SSDT wiring. The unblocked core (§1 through §5 + §9 through §12 + §24 through §28) delivers a fully functional SYSCALL/SYSRET fast path with 475 SSDT slots, NTSTATUS return values, and the audit/filter/integrity infrastructure. Domain-specific NtXxx wrappers activate as their domain TODOs complete.

---

## 1. NTSTATUS Type and Canonical Status Codes
Define the NT status type and the full set of codes needed across all 200+ syscall endpoints.

- [x] Create `include/kernel/nt/ntstatus.h`:
  - `typedef int32_t NTSTATUS` (Windows `LONG`; sign bit distinguishes success from error)
  - Severity macros: `NT_SUCCESS(s)` = `((NTSTATUS)(s)) >= 0` (canonical Win form), `NT_INFORMATION(s)` = `((uint32_t)(s) >> 30) == 1`, `NT_WARNING(s)` = `((uint32_t)(s) >> 30) == 2`, `NT_ERROR(s)` = `((uint32_t)(s) >> 30) == 3`
  - **Success / informational:**
    - `STATUS_SUCCESS                    0x00000000`
    - `STATUS_PENDING                    0x00000103`
    - `STATUS_BUFFER_OVERFLOW            0x80000005` -- data truncated; partial result returned
    - `STATUS_NO_MORE_FILES              0x80000006` -- directory enumeration exhausted
    - `STATUS_NO_MORE_ENTRIES            0x8000001A` -- registry/object enumeration exhausted
    - `STATUS_ALERTED                    0x00000101` -- thread was alerted during wait
    - `STATUS_TIMEOUT                    0x00000102` -- wait timed out (not an error)
  - **Error codes -- object / handle:**
    - `STATUS_UNSUCCESSFUL               0xC0000001`
    - `STATUS_NOT_IMPLEMENTED            0xC0000002`
    - `STATUS_INVALID_INFO_CLASS         0xC0000003`
    - `STATUS_ACCESS_VIOLATION           0xC0000005` -- user-buffer probe failed
    - `STATUS_INVALID_HANDLE             0xC0000008`
    - `STATUS_INVALID_PARAMETER          0xC000000D`
    - `STATUS_NO_MEMORY                  0xC0000017`
    - `STATUS_ACCESS_DENIED              0xC0000022`
    - `STATUS_BUFFER_TOO_SMALL           0xC0000023`
    - `STATUS_OBJECT_TYPE_MISMATCH       0xC0000024`
    - `STATUS_OBJECT_NAME_NOT_FOUND      0xC0000034`
    - `STATUS_OBJECT_NAME_COLLISION      0xC0000035`
    - `STATUS_PORT_DISCONNECTED          0xC0000037`
    - `STATUS_OBJECT_PATH_NOT_FOUND      0xC000003A`
    - `STATUS_PORT_CONNECTION_REFUSED    0xC0000041`
  - **Error codes -- sync:**
    - `STATUS_SEMAPHORE_LIMIT_EXCEEDED   0xC0000047`
    - `STATUS_MUTANT_NOT_OWNED           0xC0000046`
  - **Error codes -- file I/O:**
    - `STATUS_END_OF_FILE                0xC0000011`
    - `STATUS_FILE_LOCK_CONFLICT         0xC0000054`
    - `STATUS_RANGE_NOT_LOCKED           0xC000007E`
    - `STATUS_DELETE_PENDING             0xC0000056`
    - `STATUS_CANNOT_DELETE              0xC0000121`
    - `STATUS_DIRECTORY_NOT_EMPTY        0xC0000101`
    - `STATUS_NOT_A_DIRECTORY            0xC0000103`
    - `STATUS_FILE_IS_A_DIRECTORY        0xC00000BA`
  - **Error codes -- process / thread:**
    - `STATUS_PROCESS_IS_TERMINATING     0xC000010A`
    - `STATUS_THREAD_IS_TERMINATING      0xC000004B`
    - `STATUS_THREAD_NOT_IN_PROCESS      0xC000012A`
    - `STATUS_SUSPEND_COUNT_EXCEEDED     0xC000004A`
  - **Error codes -- memory:**
    - `STATUS_CONFLICTING_ADDRESSES      0xC0000018`
    - `STATUS_SECTION_NOT_EXTENDED       0xC0000087`
    - `STATUS_INVALID_PAGE_PROTECTION    0xC0000045`
    - `STATUS_ALREADY_COMMITTED          0xC0000021`
    - `STATUS_MEMORY_NOT_ALLOCATED       0xC00000A0`
  - **Error codes -- registry:**
    - `STATUS_KEY_DELETED                0xC000017C`
    - `STATUS_KEY_HAS_CHILDREN           0xC0000180`
    - `STATUS_CHILD_MUST_BE_VOLATILE     0xC0000181`
  - **Error codes -- security:**
    - `STATUS_PRIVILEGE_NOT_HELD         0xC0000061`
    - `STATUS_BAD_IMPERSONATION_LEVEL    0xC00000A5`
  - **Error codes -- debug:**
    - `STATUS_DEBUGGER_INACTIVE          0xC0000354`
    - `STATUS_PORT_NOT_SET               0xC0000353`
  - **Error codes -- power / misc:**
    - `STATUS_NOT_SUPPORTED              0xC00000BB`
    - `STATUS_INVALID_DEVICE_REQUEST     0xC0000010`
    - `STATUS_DEVICE_NOT_READY           0xC00000A3`
- [x] Create `include/kernel/nt/nt_types.h` with foundational NT types:
  - `HANDLE` -- already `typedef int32_t HANDLE` in `include/kernel/ob/handle_table.h`; re-export, do not redefine
  - `IO_STATUS_BLOCK` -- `NTSTATUS Status`, `uint64_t Information`
  - `UNICODE_STRING` -- re-export from `include/kernel/ob/peb.h` (already defined per TODO-11)
  - `OBJECT_ATTRIBUTES` -- `uint64_t Length`, `HANDLE RootDirectory`, `UNICODE_STRING *ObjectName`, `uint32_t Attributes` (`OBJ_CASE_INSENSITIVE = 0x40`, `OBJ_KERNEL_HANDLE = 0x200`, `OBJ_INHERIT = 0x02`, `OBJ_OPENIF = 0x80`)
  - `LARGE_INTEGER` -- re-export from `include/kernel/ob/peb.h` (already defined per TODO-11)
  - `ACCESS_MASK` = `uint32_t`; `GENERIC_READ = 0x80000000`, `GENERIC_WRITE = 0x40000000`, `GENERIC_EXECUTE = 0x20000000`, `GENERIC_ALL = 0x10000000`
  - `CLIENT_ID` -- `uint64_t UniqueProcess`, `uint64_t UniqueThread`
  - `CONTEXT` -- forward-declare; full definition in TODO-23
- [x] Annotate each `NTSTATUS` code with inline comment describing trigger condition
- [x] uefi_vars.h updated to forward-include from canonical `kernel/nt/ntstatus.h`
- [x] 6 unit tests: NT_SUCCESS, NT_ERROR, NT_WARNING, NT_INFORMATION, type sizes, OBJECT_ATTRIBUTES size
- [x] Commit: `"kernel: nt -- NTSTATUS type and canonical status codes"`

**Test checkpoint:** `bash scripts/build.sh` → `=== BUILD OK ===`. `NT_SUCCESS(0)` == true, `NT_ERROR(0xC0000001)` == true, `NT_WARNING(0x80000005)` == true, `NT_INFORMATION(0x00000101)` == true verified by unit test.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 346 kernel + 16 user tests, 0 failures

> **Notes:**
> - `NTSTATUS = int32_t` (Windows `LONG`); 66 canonical `STATUS_*` codes in `include/kernel/nt/ntstatus.h` with byte-for-byte Win32-ABI values.
> - Severity classified by `NT_SUCCESS` (sign-bit `>= 0`) + `NT_INFORMATION/WARNING/ERROR` (bits 31:30 via uint32 cast); the macros are header-inlined and hit on every syscall return.
> - Review fixed 2 ABI-value drifts (`STATUS_REPLY_MESSAGE_MISMATCH` 0xC000025E->0xC000021F, `STATUS_SEMAPHORE_LIMIT_EXCEEDED` 0xC0000044->0xC0000047) and moved `STATUS_DATATYPE_MISALIGNMENT` (0x80000002) into the warning band.
> - Consumed by every `NtXxx` handler + `RtlNtStatusToDosError` (§11); `test_nt_types.c` (`TEST_CAT_ABI`) asserts the four severity macros.
> - re-adversarial skipped: fixes were constant-value/placement corrections in a pure header (no locking/ISR/lifecycle, ~5 lines).

> **Verified:** 2026-06-28 | 1/1 items | build OK | tests 346+16 PASS
> **Quality reviewed:** 2026-06-28 | Codex 3x (adversarial, consistency, perf) | 2H+1M fixed | scope: kernel-code-quality (constants/macro header)

---

## 2. SYSCALL/SYSRET Fast Path

> [!WARNING]
> **High-risk section.** Writing wrong values to IA32_STAR, IA32_LSTAR, IA32_FMASK, or EFER will triple-fault on the next `syscall` instruction with no diagnostic output. A bug in the assembly entry point (`swapgs` sequence, stack switch, callee-save frame) corrupts every subsequent syscall. **Rollback:** If this breaks, revert the MSR writes and keep the existing `INT 0x80` handler -- it remains registered until §3 completes. Test each MSR write individually before enabling EFER_SCE.

Replace `INT 0x80` with the x86-64 `SYSCALL`/`SYSRET` instruction pair. On `SYSCALL`: CPU saves RIP→RCX, RFLAGS→R11; jumps to `IA32_LSTAR`. On `SYSRET`: restores RIP from RCX, RFLAGS from R11; returns to ring 3.

- [x] MSR constants verified in `include/kernel/msr.h`: STAR, LSTAR, FMASK, EFER_SCE all present
- [x] `syscall_entry` written in `src/kernel/sched/syscall_entry.asm` -- swapgs, per-CPU scratch for user RSP, callee-save frame, calls `syscall_dispatch_fast()`
- [x] `syscall_init_fast()` in `src/kernel/sched/syscall_fast.c` -- detects GDT order incompatibility and safely defers activation
- [x] GDT reordered: UDATA=0x18, UCODE=0x20 (SYSRET-compatible). All code uses macros, no hardcoded selectors. MSRs written, EFER_SCE enabled.
- [x] `syscall_dispatch_fast()` -- C dispatcher routing to SSDT via `ssdt_dispatch()`
- [x] `per_cpu_data.syscall_rsp0` + `user_rsp_scratch` fields added; updated in scheduler context switch
- [x] INT 0x80 remains active as fallback (syscall_init() still called)
- [x] Commit: `"kernel: nt -- SYSCALL/SYSRET fast path init"` + GDT swap commit

**Test checkpoint:** Serial log: `"syscall: fast path (SYSCALL/SYSRET) enabled"` during Phase 3 (init runs in `boot_desktop.c`; see TODO-01 §5). `POST16(0xDA00)` entry, `POST16(0xDA01)` exit. Ring-3 `syscall` instruction reaches `syscall_dispatch` without GPF. Verify on QEMU WHPX, TCG, VirtualBox, bare metal. (Note: 0xD200/0xD201 are taken by `gdt.c`.)

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 346 kernel + 16 user tests, 0 failures; smoke boots to C:\>

> **Notes:**
> - SYSCALL/SYSRET via IA32_STAR/LSTAR/FMASK + EFER.SCE (`syscall_fast.c`); asm entry (`syscall_entry.asm`) does swapgs + per-CPU stack switch + 9-push callee-save + `cld`, calls `syscall_dispatch_fast` -> `ssdt_dispatch`.
> - GDT reordered UDATA=0x18/UCODE=0x20 (SYSRET-compatible, `_Static_assert`-pinned); STAR[63:48]=0x10 is correct (SYSRET forces RPL=3 -> CS=0x23/SS=0x1B).
> - MSR-readback canary disables EFER.SCE and falls back to INT 0x80 on any mismatch; INT 0x80 + INT 0x2E stay registered.
> - Review hardened FMASK 0x200 -> `SYSCALL_FMASK` 0x47700 (TF|IF|DF|IOPL|NT|AC) + defensive `cld`: blocks user TF single-stepping kernel entry + DF breaking the C ABI. FMASK masks only the in-kernel RFLAGS; SYSRET restores user RFLAGS from r11.
> - Per-CPU `syscall_rsp0`/`user_rsp_scratch` (gs:24/gs:32, `_Static_assert`-pinned), updated at both scheduler switch sites.

> **Verified:** 2026-06-28 | 7/7 items | build OK | smoke PASS (TCG 2.51s), tests 346+16 PASS
> **Deferred:** [H] syscall-path `transition_ring_record` forensic overhead (2x TSC+CR3+2 RDMSR per syscall) should be gated behind a runtime knob -> XREF: 02-kernel-core/TODO-12 §24 (item: "Gate syscall-path `transition_ring_record()` behind a runtime static-key/debug knob" at line 232)
> **Deferred:** [M] `ssdt_dispatch` bound uses hardcoded `SSDT_MAIN_MAX` for both tables; OOB if `SSDT_SHADOW_MAX` ever shrinks -> XREF: 02-kernel-core/TODO-12 §4 (item: "Bound `ssdt_dispatch` per-table, not by hardcoded `SSDT_MAIN_MAX`" at line 233)
> **Quality reviewed:** 2026-06-28 | Codex 4x (adversarial, consistency, perf, re-adversarial) | 1Crit fixed (FMASK), 2 deferred (1H+1M), 1Crit rejected (STAR false-positive) | scope: kernel-code-quality

---

## 3. INT 0x2E Compatibility Path

**Release:** later

Windows NT's original software-interrupt syscall vector. Required for early ntdll and any code that does not use `SYSCALL`.

- [x] IDT vector 0x2E set to DPL=3 (type_attr 0xEE) in `idt.c` -- user-mode `int 0x2E` works
- [x] `syscall_handler_2e()` registered in `syscall.c` -- reads RAX as service number, R10/RDX/R8/R9 as args (Windows x64 ABI), dispatches via `ssdt_dispatch()`
- [x] Uses existing `irq14` stub which has full register save/restore + swapgs + iretq
- [x] INT 0x80 kept active alongside INT 0x2E (both paths coexist)
- [x] Commit: `"kernel: nt -- INT 0x2E syscall compatibility path"`
- [ ] **Extend INT 0x2E + SYSCALL entry to read stack arguments 5-6+**: Windows x64 ABI passes the first 4 args in `R10`/`RDX`/`R8`/`R9` and args 5+ on the user stack at `[RSP+0x28]`, `[RSP+0x30]`, ... Today `syscall_handler_2e()` in `src/kernel/sched/syscall.c` and `syscall_entry` in `src/kernel/sched/syscall_entry.asm` only populate the first 4 register slots plus whatever the dispatcher already has in `a5`/`a6`, so any `NtXxx` with more than 4 parameters has to kludge the rest through an extended-args struct at `a5` (e.g. `NT_MAPVIEW_ARGS` in `include/kernel/nt/nt_section.h`). Retrofit both entry paths to probe `[RSP+0x28..]` for the user stack frame with `ProbeForReadIfUser` and populate `a5`/`a6` directly (and any future `a7..a10` via an on-stack `SSDT_ARGS` struct passed to `ssdt_dispatch()`). Then delete `NT_MAPVIEW_ARGS` and the `NtCreateSection` packed-flags kludge at `nt_section.c:93-94`. This auto-closes TODO-12 §18 Accepted #1 (10-parameter `NtMapViewOfSection` stack ABI).
  - §34 (2026-12-11) built the entry half: both entries read the fifth argument onward by the service's count. Left here: the packed section arguments, the memory round trip and the firmware-variable round trip below.
  - Test from ring 3, through each entry: `NtAllocateVirtualMemory` reserves, commits, is written to and releases; read-only memory is reported so and refuses a write.
  - Also waits on this: 01-boot-platform/TODO-07 §11 (item: "Live-boot `bootcfg` native binary"). `NtSetSystemEnvironmentValueEx` takes Attributes as arg5, so a ring-3 write arrives with 0 and UEFI deletes the variable; add a ring-3 set-then-query round trip to this item's tests.

- [ ] [M] syscall IRQL wrap pays a redundant LAPIC TPR write per INT 0x2E/0x80: `syscall_lower_entry_irql`->`KeLowerIrql` reprograms TPR the IDT raise never set. Use a software-IRQL helper setting `pcpu->current_irql` without TPR. (§3)

**Test checkpoint:** Ring-3 `int 0x2E` with RAX=0x0015 reaches `NtClose` handler. Same register mapping as SYSCALL path. `POST16(0xD300)` entry, `POST16(0xD301)` exit. Verify on all 4 platforms.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 346 kernel + 16 user tests, 0 failures; smoke boots to C:\>

> **Notes:**
> - IDT `idt[0x2E].type_attr=0xEE` (DPL=3 gate, `idt.c:572`); `syscall_handler_2e` (`syscall.c:660`) reads RAX=service + R10/RDX/R8/R9 args (Windows x64 ABI) and dispatches via `ssdt_dispatch`, mirroring the SYSCALL fast path.
> - Reuses the standard ISR stub (register save/restore + swapgs + iretq); IRQL-wrapped to PASSIVE so NT paths don't run at DISPATCH; INT 0x80 + INT 0x2E coexist.
> - NTSTATUS zero-extension fix at `syscall.c:704` matches the SYSCALL path's `mov eax` behavior (fuzz-found int2e/SYSCALL divergence).
> - Open: >4-register-arg syscalls still kludge via extended-args struct (stack-arg retrofit deferred); legacy/compat path, cold relative to §2.
> - re-adversarial skipped: §3 review made no §3-scope code change (the [Critical] handler-probe gap is owned by §6; the perf TPR-write fix is deferred).

> **Verified:** 2026-06-28 | 4/6 items | build OK | tests 346+16 PASS (tree unchanged; §3 findings out-of-scope/deferred)
> **Accepted:** [Critical] file-I/O handlers deref raw user iosb/buf pointers with no ProbeFor*IfUser = ring-3 arbitrary kernel R/W; §3 entry path exposes it but §6 owns the handlers (design-reviewed into 4 items) -> XREF: 02-kernel-core/TODO-12 §6 (item: "Add `nt_write_iosb(iosb,status,info)` helper" at line 366)
> **Notes:** Reopened 2026-11-07, was Deferred: [M] syscall IRQL entry wrap pays a redundant LAPIC TPR write per INT 0x2E/0x80
> **Notes:** Reopened 2026-11-07, was Deferred: [L] INT 0x2E + SYSCALL entry read only 4 register args; >4-arg syscalls kludge via extended-args struct
> **Quality reviewed:** 2026-06-28 | Codex 3x (adversarial, consistency, perf) | 0 fixed, 1Crit accepted-XREF + 1M+1L deferred | scope: kernel-code-quality

---

## 4. System Service Descriptor Table (SSDT)

The SSDT is a flat array of function pointers indexed by the 12-bit service number in RAX. `ntdll` stubs do `mov rax, <service_number>; syscall`. This section defines the complete service number allocation for all 475 NT API endpoints. Numbers are stable -- changing them is an ABI break.

- [x] Define `SSDT_HANDLER` and `SSDT_TABLE` in `include/kernel/nt/ssdt.h` -- handler takes 6 uint64_t args, returns NTSTATUS; table has handlers array + count + implemented count + name
- [x] Shadow SSDT (table 1) allocated as empty placeholder -- indices 0x1000+, filled by Win32k later
- [x] 475 service index assignments in `include/kernel/nt/service_numbers.h` -- `SSDT_NtXxx` defines for every entry, `SSDT_MAIN_COUNT = 475` at ship (477 today)
- [x] `ssdt_dispatch()` -- selects table from bits 13:12, index from bits 11:0, calls handler
- [x] `ssdt_register()` -- replaces stub with real handler, tracks implemented count
- [x] Unimplemented slots return `STATUS_NOT_IMPLEMENTED` via `ssdt_stub_not_implemented()`
- [x] `ssdt_init()` called in Phase 3 before `syscall_init()`
- [x] 4 unit tests: unimplemented stub, invalid table, `table->count >= SSDT_MAIN_COUNT` (lower bound, grows as handlers register), register+dispatch
- [/] GUI-thread conversion: on a Table-1 call from a thread without GUI state, run a KiConvertGuiThread-equivalent init (larger kernel stack, GUI state) after the audit and filter checks, before the handler
  - Blocked: no shadow handler or `win32k_init` exists to convert for. Owner: `08-graphics-ui/TODO-15` s1 (item: "GUI-thread conversion").
- [x] Bound `ssdt_dispatch`/`ssdt_register` per-table via new `SSDT_TABLE.max` (capacity) field instead of hardcoded `SSDT_MAIN_MAX`; drops the dead `count` term. Closes the §2-review OOB-if-shadow-shrinks finding. (§4 review)
- [x] Commit: `"kernel: nt -- SSDT and service number table"`

**Test checkpoint:** `ssdt_init` logs "SSDT initialized: N main slots"; ring-3 syscall with a valid service number reaches its handler; an out-of-range service number returns `STATUS_NOT_IMPLEMENTED`. 4 unit tests (stub, invalid table, main count, register+dispatch) pass.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 346 kernel + 16 user tests, 0 failures; smoke boots to C:\>

> **Notes:**
> - SSDT is a flat function-pointer array; `ssdt_dispatch` (`ssdt.c`) splits table-id (bits 13:12) + index (bits 11:0), bounds-checks, indirect-calls; `ssdt_init` stub-fills all slots before Phase-3 syscall enable.
> - Review hardened the dispatch + register bound to a per-table `SSDT_TABLE.max` capacity field instead of the hardcoded `SSDT_MAIN_MAX`, closing the §2-review OOB-if-shadow-shrinks finding (both tables 1024 today).
> - Consistency fixes: bound the `SSDT_MAIN_COUNT`/`SSDT_LAST_MAIN_INDEX` static-asserts to the real `SSDT_MAIN_MAX` in `ssdt.c`; documented count(extent)/max(capacity)/implemented(live) as distinct fields.
> - 475 main service numbers allocated in `service_numbers.h` at ship (477 today); shadow (Win32k) table stays empty until filled by D08 T15.
> - re-adversarial skipped: the only behavioral change (the `table->max` bound) was adversarial+perf-approved in round 1; the consistency fixes are compile-time asserts + a doc comment.

> **Verified:** 2026-06-28 | 9/10 items | build OK | smoke PASS (TCG 2.50s), tests 346+16 PASS
> **Deferred:** [M] GUI-thread conversion (KiConvertGuiThread-equivalent) on the first Table-1 shadow-SSDT call -- blocked on Win32k shadow-SSDT fill + per-thread GUI state -> XREF: 08-graphics-ui/TODO-15-win32k-shadow-ssdt.md §1 (item: "GUI-thread conversion")
> **Quality reviewed:** 2026-06-28 | Codex 3x (adversarial, consistency, perf) | 2M fixed | scope: kernel-code-quality

---

## 5. Nt/Zw Naming and Existing Syscall Migration
Rename / wrap the existing 22 `SYS_*` implementations to their `NtXxx` equivalents, change return types to `NTSTATUS`, and register them in the SSDT at the indices defined in §4.

- [x] Add `NtWriteFile` wrapping `SYS_WRITE` logic → SSDT 0x0013 (its nine native arguments since section 35)
- [x] Add `NtReadFile` wrapping `SYS_READ` logic → SSDT 0x0012 (its nine native arguments since section 35)
- [x] Add `NtTerminateProcess(HANDLE, NTSTATUS)` replacing `SYS_EXIT` → SSDT 0x0033
- [x] Add `NtYieldExecution()` replacing `SYS_YIELD` → SSDT 0x0044; returns `STATUS_SUCCESS`
- [x] Add `NtCreateProcess`/`NtCreateThread` wrapping task/thread create paths → SSDT 0x0030/0x0036 (§7)
- [x] Add `NtWaitForSingleObject(HANDLE, timeout)` replacing `SYS_WAITPID` → SSDT 0x0006
- [x] Add `NtQueryDirectoryFile` wrapping `SYS_READDIR` → SSDT 0x0017
- [x] Add `NtQuerySystemInformation(SystemProcessInformation)` wrapping `SYS_GETPROCS` → SSDT 0x00D0
- [x] Add `NtTerminateProcess` for kill → SSDT 0x0033
- [x] Add `NtQuerySystemInformation(SystemTimeOfDayInformation)` for uptime → SSDT 0x00D0
- [x] Add `NtShutdownSystem(ShutdownReboot / ShutdownPowerOff)` → SSDT 0x00D7
- [x] Add `NtCreateNamedPipeFile` / `NtReadFile` / `NtWriteFile` wrapping pipe → SSDT 0x001B
- [x] Add `NtCreateSection` / `NtMapViewOfSection` wrapping shmem → SSDT 0x005C/0x005E (→ XREF TODO-05 §7)
- [x] `SYS_NT_*` macros (in `syscall.h`/`abi_numbers.h`) are the compile-time aliases equal to the `SSDT_NtXxx` indices; legacy `SYS_*` keep their INT 0x80 numbers (separate number space -- not SSDT aliases) for backward compat
- [x] Change all `sys_*` implementations to return `NTSTATUS`; convert error paths to `STATUS_*` codes
- [x] Add `Nt_Close` SSDT wrapper at 0x0000 bridging to OB NtClose
- [x] 12 NtXxx handlers registered in SSDT via `nt_syscall_register_ssdt()` in `src/kernel/nt/nt_syscall.c`
- [x] 2 unit tests: SSDT registration verification (9 handler callability checks) + SYS_NT_* alias value validation (12 aliases)
- [x] Commit: `"kernel: nt -- migrate existing syscalls to NtXxx naming and NTSTATUS"`

**Test checkpoint:** All 22 existing syscalls still work via old `SYS_*` macros (backward compat). `NtWriteFile` returns `STATUS_SUCCESS` on valid write. Serial: existing boot/desktop tests pass without regression. Verify on QEMU WHPX, TCG, VirtualBox, bare metal -- this is the most dangerous migration; a return-type mismatch silently corrupts all user-mode callers.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 346 kernel + 16 user tests, 0 failures

> **Notes:**
> - Migrated the legacy SYS_* syscalls to NtXxx handlers returning NTSTATUS, registered in the SSDT via `nt_syscall_register_ssdt()` (`nt_syscall.c`); the INT 0x2E + SYSCALL paths dispatch them by service number.
> - `SYS_NT_*` macros equal the `SSDT_NtXxx` indices (compile-time aliases); legacy `SYS_*` keep their INT 0x80 number space for backward compat -- corrected the §5 contract wording (they are NOT SSDT aliases).
> - Review found the migrated handlers do not yet enforce the ring-3 trust boundary (privilege/handle-rights/user-pointer probes) -- a systemic dev-stage gap (no tokens, SMAP off, shared frames); filed 3 [Critical] §29 items + the §6 file-I/O probe item.
> - re-adversarial skipped: §5 review made no §5-scope code change (migration is correct; trust-boundary criticals Accepted to §29; the alias [M] is a TODO-contract fix).

> **Verified:** 2026-06-28 | 18/18 items | build OK | tests 346+16 PASS (tree unchanged; findings Accepted to §29)
> **Accepted:** [Critical] NtShutdownSystem (+ legacy SYS_SHUTDOWN) lets any ring-3 caller power off the machine with no SeShutdownPrivilege gate -> XREF: 02-kernel-core/TODO-12 §29 (item: "NtShutdownSystem + legacy SYS_SHUTDOWN: require SeShutdownPrivilege" at line 1274)
> **Accepted:** [Critical] NtTerminateProcess kills any process by raw PID with no handle/PROCESS_TERMINATE check -> XREF: 02-kernel-core/TODO-12 §29 (item: "NtTerminateProcess: resolve through the handle table + require PROCESS_TERMINATE" at line 1276)
> **Accepted:** [Critical] SystemProcessInformation writes through unprobed user pointers (kernel-write primitive) -> XREF: 02-kernel-core/TODO-12 §29 (item: "SystemProcessInformation: ProbeForWriteIfUser + copy_to_user" at line 1278)
> **Quality reviewed:** 2026-06-28 | Codex 3x (adversarial, consistency, perf) | 1M fixed, 3Crit accepted-XREF | scope: kernel-code-quality

---

## 6. NtCreateFile / NtOpenFile / NtClose / NtReadFile / NtWriteFile

**Release:** 1

Core file I/O entry points routed through the Object Manager (→ XREF TODO-05).

- [x] `NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, AllocationSize, FileAttributes, ShareAccess, CreateDisposition, CreateOptions, EaBuffer, EaLength)`:
  - Parse `ObjectAttributes->ObjectName` via `oa_extract_path()` (strips `\??\` prefix)
  - Map `CreateDisposition` (`FILE_OPEN`, `FILE_CREATE`, `FILE_SUPERSEDE`, `FILE_OPEN_IF`, `FILE_OVERWRITE`, `FILE_OVERWRITE_IF`) to VFS flags via `disposition_to_vfs()`
  - Call `ob_create_file_handle()` → allocates FILE_OBJECT + HANDLE via ObpAllocateHandle
  - Populate `IoStatusBlock->Status` and `IoStatusBlock->Information` (`FILE_CREATED` / `FILE_OPENED` / `FILE_OVERWRITTEN` / `FILE_SUPERSEDED`)
  - SSDT 0x0010: the eleven native arguments (FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, AllocationSize, FileAttributes, ShareAccess, CreateDisposition, CreateOptions, EaBuffer, EaLength), section 35
- [x] `NtOpenFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, ShareAccess, OpenOptions)`:
  - Delegates to NtCreateFile_handler with `CreateDisposition = FILE_OPEN`
  - SSDT 0x0011: a1=HANDLE* out, a2=ACCESS_MASK, a3=OBJECT_ATTRIBUTES*, a4=IO_STATUS_BLOCK*, a5=ShareAccess, a6=OpenOptions
- [x] `NtClose(Handle)`: already done in §5 -- calls `ObpFreeHandle` via `NtClose()` in ob.c
- [x] `NtReadFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, Length, ByteOffset, Key)`: upgraded from §5 -- ByteOffset (eighth argument since section 35), FILE_OBJECT lookup, STATUS_END_OF_FILE
- [x] `NtWriteFile(...)`: upgraded from §5 -- now supports ByteOffset (the eighth argument since section 35), direct FILE_OBJECT lookup, advances file offset after write
- [x] `NtCreateNamedPipeFile(...)`: already done in §5
- [x] `include/kernel/nt/nt_file.h` created: CreateDisposition (FILE_OPEN..FILE_OVERWRITE_IF), CreateOptions (FILE_DELETE_ON_CLOSE etc.), FileAttributes, IOSB Information values
- [x] 4 unit tests: NtCreateFile/NtOpenFile SSDT registration (2 checks), file I/O constant values (16 checks)
- [ ] `FileRenameInformation` with `ReplaceIfExists` replaces the file in the way, on FAT32 and IXFS, and the renamed handle still reads, writes and closes the right file
- [x] [Critical] Add `nt_write_iosb(iosb,status,info)` helper (ProbeForWriteIfUser+copy_to_user every write-back, STATUS_ACCESS_VIOLATION on fail); replace all raw `iosb->` stores in the file-I/O handlers. (§6 design)
  - Fixed: section 35's `nt_iosb` writes every status block by previous mode through `nt_put`, probed before any effect.
- [x] [Critical] NtReadFile/NtQueryDirectoryFile output via a kmalloc'd kernel bounce buffer, then copy_to_user only the bytes produced -- ProbeForWriteIfUser alone is a range check, not a TOCTOU-safe guarded copy-out. (§6 design)
  - Fixed: section 35, read, write and the directory query move caller bytes through `nt_io_buf_get` buffers of at most 64 KiB a chunk, by previous mode.
  - NtWriteFile needs the same capture inbound (done in section 35; this note records the state before it): both passed the user pointer through vfs_read/vfs_write to the block driver, which checks it against the kernel root, not the process's, so a span over a process guard page passes and faults in kernel mode (found by `02-kernel-core/TODO-33` section 3 review, 2026-12-09). The block layer's refusal of user-range buffers lands after this: `02-kernel-core/TODO-33-higher-half-kernel-relocation.md` section 20 (item: "The block layer refuses a buffer outside the kernel half").
- [x] [Critical] NtCreateFile: snapshot OBJECT_ATTRIBUTES + embedded UNICODE_STRING + bounded ObjectName->Buffer via copy_from_user into a kernel NUL-terminated path before `oa_extract_path`; write FileHandle/IOSB via copy_to_user. (§6 design)
  - Fixed: section 35, `oa_extract_path` copies the attributes, the name and its bytes once by previous mode; the handle and status block go out through `nt_put`.
- [x] [H] NtReadFile/NtWriteFile ByteOffset (the eighth argument since section 35, a5 before): ProbeForReadIfUser + copy_from_user into a local uint64_t and use the local -- never deref a5 directly. (§6 design)
- [ ] Length failures on Nt*Information{Process,Thread,JobObject} should return `STATUS_INFO_LENGTH_MISMATCH`, not `STATUS_BUFFER_TOO_SMALL` (NT convention); repo-wide sweep. -> XREF: `TODO-25-kernel-resource-accounting-quotas.md §8`
- [ ] [Critical] Probe + bounce the INFORMATION-class handlers too: `job_memcpy` is a ring-3-addressed kernel write (§34 did every ReturnLength). -> XREF: `TODO-25-kernel-resource-accounting-quotas.md §8`
- [x] Commit: `"kernel: nt -- NtCreateFile, NtOpenFile, NtClose, NtReadFile, NtWriteFile"`

**Test checkpoint:** `NtCreateFile` on `X:\Logs\kernel.log` returns `STATUS_SUCCESS` + valid HANDLE. `NtClose(handle)` returns `STATUS_SUCCESS`; second `NtClose` returns `STATUS_INVALID_HANDLE`. `NtReadFile` populates IOSB correctly.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 346 kernel + 16 user tests, 0 failures

> **Notes:**
> - Core file I/O is shipped + working: NtCreateFile/NtOpenFile (OB-backed FILE_OBJECT + handle), NtReadFile/NtWriteFile (ByteOffset, EOF), NtClose, NtCreateNamedPipeFile, routed through the Object Manager + VFS.
> - Trust boundary: the 4 design-reviewed [Critical]/[H] items (status block, bounce buffers, OBJECT_ATTRIBUTES snapshot, ByteOffset capture) are done, the first three by section 35.

> **Notes:** Reopened 2026-11-07, was Deferred: [Critical] §6 file-I/O user-pointer hardening (nt_write_iosb + kernel bounce buffers + OBJECT_ATTRIBUTES copy_from_user snapshot + ByteOffset capture) is a design-reviewed ~300-line security refactor; core file I/O ships, trust-boundary enforcement deferred

---

## 7. NtCreateProcess / NtCreateThread / Process-Thread Lifecycle

**Release:** 1

Process and thread creation, suspension, termination, and thread context access through the Ob-managed process model (→ XREF TODO-05 §2).

- [x] `NtCreateProcess(0x0030)`: wraps task_create + ob_handle_table_inherit; returns HANDLE
- [/] Wire `env_copy()` fail-closed into every constructor (`task_fork`, `task_create`=NtCreateProcess+boot/desktop, `task_create_user`) before `num_tasks++` publish (→ XREF `03-memory-concurrency/TODO-07-smp-phase2.md` §3)
  - Waits on the two publication items below (`task.c:2899-2908` records why a naive copy races job termination).
- [/] That env_copy pre-publish wiring also needs the atomic unpublished-slot reservation (concurrent creators must not claim the same `num_tasks` pid) -> XREF `03-memory-concurrency/TODO-06-scheduler-enhancement.md` §13
  - Owner: `03-memory-concurrency/TODO-06` s13 (item: "Atomic task-slot CLAIM"), section open.
- [ ] Make job membership and `num_tasks++` publication atomic w.r.t. job TERMINATION, or revalidate the inherited job's
      terminated state under the job lock immediately before publication and unwind on failure. A concurrent terminate snapshots the member pid, fails to resolve it (`pid >= num_tasks`), skips it, and `task_fork` then publishes a live child into a terminated job. Pre-existing; `TODO-04` §21 widened the window by moving the child PML4 allocation into it. UNREACHABLE TODAY FOR ONE INCIDENTAL, UNDOCUMENTED REASON: `SYS_FORK` arrives through INT 0x80, installed as a 64-bit INTERRUPT gate (`0xEE`, `src/kernel/idt.c`), so IF is clear for the whole call and nothing in the window yields. It is NOT the parked APs that save it. Routing fork through the SYSCALL fast path (which does `sti`) or adding any sleeping call to this window makes it immediately reachable, so fix it before either. -> XREF: `00-infrastructure/TODO-04-usermode-test-framework.md` §21 (item: "`FAULT_SITE_FORK_CHILD_PML4` (id 4, pmm-owned)")
- [/] The env_copy child snapshot must take cwd + environ TOGETHER under the parent `chdir_lock` (§12 made cwd + `=X:` one txn; a split snapshot or `task_create` cwd=root reset yields a child whose cwd + `=X:` never coexisted)
  - Waits on the `env_copy()` wiring item above.
- [/] When wired `env_copy()` gives an elevated child (IL > parent) the parent env, call `env_sanitize_for_elevation(child)` before publish so blocklisted vars aren't inherited -> XREF: 02-kernel-core/TODO-22 §16 ("env_sanitize_for_elevation")
  - Waits on the `env_copy()` wiring item above. `env_sanitize_for_elevation` itself ships at `env.c:799`.
- [x] `NtCreateProcessEx(0x0031)`: nine arguments of its own; a section, debug or exception port is STATUS_NOT_SUPPORTED (TODO-21 owns them)
- [/] `NtCreateUserProcess(0x0045)`: stub returning STATUS_NOT_IMPLEMENTED (see below)
  - Blocker was stale: `src/kernel/pe.c` ships. It now waits on the real OB PROCESS/THREAD objects item in this section.
- [x] `NtCreateThread(0x0036)`: wraps thread_create; supports CreateSuspended via suspend_count
- [x] `NtCreateThreadEx(0x0037)`: eleven arguments of its own, suspended start included; an attribute list is STATUS_NOT_SUPPORTED
- [x] `NtOpenProcess(0x0032)`: lookup by CLIENT_ID.UniqueProcess; returns HANDLE
- [x] `NtOpenThread(0x0038)`: lookup by CLIENT_ID.UniqueProcess + UniqueThread
- [x] `NtTerminateProcess(0x0033)`: upgraded from §5 with proper handle lookup, ob_process_mark_dead
- [x] `NtTerminateThread(0x0039)`: set TASK_DEAD, ob_thread_mark_dead
- [x] `NtResumeThread(0x003A)`: decrement suspend_count; TASK_READY if 0
- [x] `NtSuspendThread(0x003B)`: increment suspend_count; TASK_BLOCKED; STATUS_SUSPEND_COUNT_EXCEEDED at 127
- [ ] `NtGetContextThread(0x003C)`: stub returning STATUS_NOT_IMPLEMENTED (`CONTEXT` ships in `kernel/except.h`)
- [ ] `NtSetContextThread(0x003D)`: stub returning STATUS_NOT_IMPLEMENTED (`CONTEXT` ships in `kernel/except.h`; validate like `NtContinue`)
- [x] `NtQueryInformationThread(0x003E)`: ThreadBasicInformation (TEB, client ID, priority), ThreadPriority, ThreadBasePriority
- [x] `NtSetInformationThread(0x003F)`: ThreadPriority, ThreadBasePriority (via thread_set_priority), ThreadAffinityMask, ThreadIdealProcessor (accepted, enforcement deferred)
- [x] `NtQueryInformationProcess(0x0034)`: ProcessBasicInformation (PEB, affinity, parent PID), ProcessPriorityClass
- [x] `NtSetInformationProcess(0x0035)`: ProcessPriorityClass, ProcessDefaultHardErrorMode (accepted)
- [ ] `NtSetInformationProcess(0x0035)` ProcessHandleQuota: call `ob_handle_table_set_limit`; gate raise-above-default on `SeSinglePrivilegeCheck(SeIncreaseQuotaPrivilege)`, reject a 0 quota -> XREF: `02-kernel-core/TODO-05-object-manager.md §14`
- [x] `NtAlertThread(0x0040)`: returns SUCCESS (APC delivery deferred to T07 §12 KiDeliverApc)
- [x] `NtAlertResumeThread(0x0041)`: alert + NtResumeThread
- [x] `NtTestAlert(0x0046)`: returns SUCCESS (APC check deferred to T07 §12 KeTestAlertThread)
- [/] `NtQueueApcThread(0x0043)`/`NtQueueApcThreadEx`/`NtQueueApcThreadEx2`: stub returning STATUS_NOT_IMPLEMENTED; Ex/Ex2 carry the special-user-APC flag -> XREF: T07 §11/§12 (KeInsertQueueApc + SpecialUserApcPending)
  - `KeInsertQueueApc` ships (`apc.c:79`), but ring-3 delivery does not (`apc.c:267`). Owner: `02-kernel-core/TODO-07-irql-model-dpcs` s12 (item: "User-mode APC delivery").
- [ ] `NtImpersonateThread(0x0042)`: stub returning STATUS_NOT_IMPLEMENTED (impersonation ships in `ps_token.c`; cross-thread is this item)
- [x] `NtDelayExecution(0x0047)`: yield-loop sleep with uptime tick counter; negative 100-ns interval
- [x] Added `suspend_count` field to `struct thread` in task.h
- [x] New file: `include/kernel/nt/nt_process.h` with THREAD_BASIC_INFORMATION, PROCESS_BASIC_INFORMATION, info class constants
- [x] New file: `src/kernel/nt/nt_process.c` with 23 SSDT handlers
- [x] 2 unit tests: SSDT registration (7 handler checks), info class constants (7 value checks)
- [/] NtGetNextProcess (0x0202) + NtGetNextThread (0x0203): modern enumeration -- restart from a previous handle with rights checks, no leaked references (slots reserved in `TODO-A-SSDT-Master-Table` / `service_numbers.h`; XREF `T21 §4`)
  - Waits on the real OB PROCESS/THREAD objects item in this section: it hands out handles to them.
- [ ] NtSet/QueryInformationProcess mitigation carriers (ChildProcessPolicy + Signature + ImageLoad); SystemCallDisablePolicy -> §25. T21 §11 dispatch wired but both handlers DEFER (NOT_SUPPORTED) pending usercopy (TODO-23 §13)
  - `TODO-23` s13 shipped `try_copy_*`, so the set path can read its buffer. Judge the query path separately: `nt_process.c:752` records that the kernel heap sits inside the probe window.
- [ ] [Critical] NtCreateProcess/NtOpenProcess/NtOpenThread return raw PID/TID/task-struct, not OB PROCESS/THREAD objects (`nt_process.c`) -- corrupts OB metadata, no type/access check. Use real OB objects + rights -> XREF `D02 T05 §2`. (§7)
- [ ] [Critical] NtCreateProcess leaves a runnable NULL-entry task (`nt_process.c:70` task_create entry=0) + no teardown on post-create alloc fail; create non-runnable until exec + add teardown. (§7)
- [ ] [H] Process-handle waits reap and require parentage: `wait_on_body` (nt_sync.c) uses parent-only reaping `task_waitpid`; NT waits are neither -- add a non-reaping process exit event for any handle holder. (§7)
- [ ] `exec` in a program with several threads ends the others, as on Linux; today `task_exec` refuses it while one lives
  - -> XREF: `02-kernel-core/TODO-33-higher-half-kernel-relocation.md §6`
- [x] Commit: `"kernel: nt -- NtCreateProcess, NtCreateThread, full process-thread lifecycle"`

**Test checkpoint:** `NtCreateProcess` returns valid HANDLE; PID visible in `\KernelObjects\`. `NtCreateThread` with `CreateSuspended=TRUE` doesn't run until `NtResumeThread`. `NtGetContextThread`/`NtSetContextThread` currently return `STATUS_NOT_IMPLEMENTED` until TODO-23 provides `CONTEXT`. `NtDelayExecution` sleeps for the correct interval.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 346 kernel + 16 user tests, 0 failures

> **Notes:**
> - 23 process/thread lifecycle handlers shipped in `nt_process.c` (create/open/terminate/suspend/resume, query/set info, delay), registered in the SSDT.
> - Adversarial review: handle model is a PID/TID-as-handle shortcut (not OB objects), NtCreateProcess leaves a runnable NULL-entry task, info syscalls unprobed -- 3 [Critical] filed (2 §7 -> D02 T05 §2, 1 -> §29).
> - Most other open items are blocked on external prerequisites (env-copy child-inheritance wiring gated on the D03 T07 §3 publication lock + D03 T06 §13 slot-reservation (the two §7 prereq items), NtCreateUserProcess D02 T21, Context D02 T23, ApcThread D02 T07, Impersonate D02 T15) and defer with their existing XREFs.

> **Notes:** Reopened 2026-11-07. The stamp named this section's own item, so it could never clear. The publication race, the process model and the stubs with stale blockers are free work here; items with a real owner are parked one by one.

---

## 8. Synchronisation Objects + NtWaitForMultipleObjects
Synchronisation objects through Ob-managed named types (→ XREF TODO-05 §6). Includes multi-wait and keyed event support.

- [x] `NtCreateEvent(0x0070)`: wraps NtCreateEvent in ob_event.c; SSDT handler parses OBJECT_ATTRIBUTES for named events
- [x] `NtOpenEvent(0x0071)`: ObLookupObjectByName + ObpAllocateHandle
- [x] `NtSetEvent(0x0072)`: event_set, returns PreviousState
- [x] `NtResetEvent(0x0073)`: event_reset, returns PreviousState
- [x] `NtPulseEvent(0x0074)`: set + immediate reset (wakes waiting threads)
- [x] `NtQueryEvent(0x0075)`: returns EVENT_BASIC_INFORMATION (EventType + EventState)
- [x] `NtWaitForSingleObject(0x0006)`: body pinned (`ObReferenceObjectSafe`) for the wait; timeout=0 is a consuming poll; finite timeouts honored on all types via `wait_on_body()`
- [x] `NtWaitForMultipleObjects(0x0007)`: two-phase -- resolve+pin all handles once, then poll-acquire; WaitAll is all-or-none with rollback and rejects duplicate bodies
- [x] `NtSignalAndWaitForSingleObject(0x0008)`: signal-then-wait; mutant signal enforces ownership and unwinds one recursion level
- [x] `NtCreateMutant(0x0076)`: wraps NtCreateMutex in ob_mutex.c; InitialOwner support
- [x] `NtOpenMutant(0x0077)`: ObLookupObjectByName for ObpMutexType
- [x] `NtReleaseMutant(0x0078)`: ownership check (STATUS_MUTANT_NOT_OWNED); recursive holds unwind before mutex_unlock; PreviousCount = 1 - depth
- [x] `NtQueryMutant(0x0079)`: MUTANT_BASIC_INFORMATION; CurrentCount reflects recursion depth (1 free, 0 held, negative recursive)
- [x] `NtCreateSemaphore(0x007A)`: wraps NtCreateSemaphore in ob_semaphore.c; validates initial <= max
- [x] `NtOpenSemaphore(0x007B)`: ObLookupObjectByName for ObpSemaphoreType
- [x] `NtReleaseSemaphore(0x007C)`: via `sem_release_checked()` -- 64-bit max-count guard, PreviousCount after validation, batched `sem_signal_n()` (O(waiters), not O(count))
- [x] `NtQuerySemaphore(0x007D)`: returns SEMAPHORE_BASIC_INFORMATION
- [/] `NtCreateKeyedEvent(0x0084)`: stub STATUS_NOT_IMPLEMENTED -> XREF: 03-memory-concurrency/TODO-08 §10 (item: "NtCreateKeyedEvent" at line 252)
- [/] `NtOpenKeyedEvent(0x0085)`: stub -> XREF: 03-memory-concurrency/TODO-08 §10 (item: "NtOpenKeyedEvent" at line 253)
- [/] `NtWaitForKeyedEvent(0x0086)`: stub -> XREF: 03-memory-concurrency/TODO-08 §10 (item: "NtWaitForKeyedEvent" at line 254)
- [/] `NtReleaseKeyedEvent(0x0087)`: stub -> XREF: 03-memory-concurrency/TODO-08 §10 (item: "NtReleaseKeyedEvent" at line 255)
- [x] New file: `include/kernel/nt/nt_sync.h` with wait constants, info structs
- [x] New file: `src/kernel/nt/nt_sync.c` with 21 SSDT handlers
- [x] STATUS_WAIT_0, STATUS_ABANDONED, STATUS_MUTANT_LIMIT_EXCEEDED canonical in ntstatus.h (nt_sync.h includes it, no duplication)
- [x] Unit tests in `test_nt_sync.c` (TEST_CAT_ABI): registration, constants, semaphore overflow guard, WaitAll rollback, duplicate/alias rejection, WaitAny consume, mutant recursion + ceiling, SignalAndWait, absolute-deadline handling
- [x] [H] NtWaitForMultipleObjects WaitAll made all-or-none: two-phase resolve+pin, readiness prepass, poll-acquire with reverse rollback; failed/timed-out WaitAll consumes nothing
- [x] [H] NtReleaseSemaphore + NtSignalAndWait share `sem_release_checked()`: 64-bit MaximumCount guard, PreviousCount written only after validation
- [x] `event_try_consume()` (sched/event.c): read-before-CAS consuming poll; event_wait/event_wait_timeout also CAS-consume; timeout=0 paths consume per NT semantics
- [x] Mutant recursion: `MUTEX_OBJECT.recursion` + `MUTANT_MAX_RECURSION` cap (STATUS_MUTANT_LIMIT_EXCEEDED, no wrap); MUTANT_BASIC_INFORMATION matches Windows 8-byte ABI
- [x] `nt_timeout_to_ms` on `ke_delay_interval_to_ms`: absolute deadlines gated on `wall_clock_time_sourced()`, expired/unsourced resolve to poll (no infinite hang)
- [x] Commit: `"kernel: nt -- sync objects, NtWaitForMultipleObjects, keyed events"`

**Test checkpoint:** `NtCreateEvent` + `NtSetEvent` + `NtWaitForSingleObject` round-trip succeeds. `NtWaitForMultipleObjects(WaitAny)` returns correct index and consumes the satisfying auto-reset signal; a partial `WaitAll` rolls back and consumes nothing. `NtCreateMutant` with `InitialOwner=TRUE` is owned by caller and recursively re-acquirable. Named objects visible in `\BaseNamedObjects\`. Keyed event APIs (0x0084-0x0087) return `STATUS_NOT_IMPLEMENTED` pending 03-memory-concurrency/TODO-08 §10.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 405 kernel + 16 user tests, 0 failures

> **Notes:**
> - **What shipped:** `nt_sync.c` wait-path rewrite: all-or-none WaitAll (prepass + rollback), consuming polls via `event_try_consume()`, per-wait pinning, shared `sem_release_checked()`, wrap-safe mutant recursion, source-gated timeouts.
> - **How it runs:** all 21 handlers dispatch through the SSDT unchanged; waits resolve the handle once, pin the body, and operate on the pinned body until return.
> - **Downstream effects:** WaitAny/WaitAll match Win32 `WaitForMultipleObjects`; MUTANT_BASIC_INFORMATION matches the Windows 8-byte ABI; Codex adoption evidence lives in the commit messages.
> - **Scope boundary:** keyed events owned by 03-memory-concurrency/TODO-08 §10; primitive wait-queue/auto-reset-handoff SMP atomicity by 03-memory-concurrency/TODO-08 §11; process-wait parent/timeout hardening by §7.
> **Verified:** 2026-07-02 | commit `31899c0d` | 27/31 items | build OK | abi 405/405 PASS
> **Accepted:** [Critical] handle lookup-then-ObReferenceObjectSafe pin has a freed-header window a concurrent NtClose can hit -> XREF: 02-kernel-core/TODO-05 §3 (item: "Add `ObpReferenceObjectByHandle(...)` primitive" at line 148 -- retrofit list names nt_sync.c)
> **Accepted:** [H] auto-reset event_set publishes state before waking a queued waiter, so a timeout=0 poll on another CPU can steal the wake -> XREF: 03-memory-concurrency/TODO-08 §11 (item: "Semaphore + event atomicity" at line 281 -- names the direct-handoff-to-queued-waiter requirement)
> **Accepted:** [M] sem_release_checked check-then-signal + WaitAll rollback are not serialized against a concurrent NtReleaseSemaphore -> XREF: 03-memory-concurrency/TODO-08 §11 (item: "Semaphore + event atomicity" at line 281 -- serialize max-guard + rollback)
> **Accepted:** [M] multi-wait polls stay READY with no backoff (interim poll design; blocking waitable not built) -> XREF: 03-memory-concurrency/TODO-08 §8 (item: "`wait_any(waitable_t *handles[], count, timeout_ms)`" at line 220 -- the blocking waitable_t multi-wait that replaces the poll)
> **Accepted:** [M] sync SSDT handlers deref ring-3 handle-array/timeout/out pointers without probe/copy (systemic NT trust-boundary gap) -> XREF: 02-kernel-core/TODO-12 §29 (item: "Sync syscalls deref raw user pointers (`nt_sync.c`)" at line 1280)
> **Quality reviewed:** 2026-07-02 | Codex 4x (adversarial, consistency, perf, re-adversarial) | 5H+2M fixed, 5 accepted-XREF | scope: kernel-code-quality

---

## 9. Virtual Memory (Alloc, Free, Protect, Lock, Cross-Process)

**Release:** 1

Virtual memory management entry points -- covers the full NT virtual memory API surface.

The pages behind them became each process's own in -> XREF: `02-kernel-core/TODO-33-higher-half-kernel-relocation.md §23`.

- [x] `NtAllocateVirtualMemory(0x0050)`: PMM contiguous allocation + VMM page mapping; PAGE_* to VMM flag conversion; zero-fills committed pages
- [x] `NtFreeVirtualMemory(0x0051)`: vmm_unmap_page + pmm_free_frame for each page in range
- [x] `NtProtectVirtualMemory(0x0052)`: re-maps pages with new VMM flags; returns OldProtect
- [x] `NtQueryVirtualMemory(0x0053)`: MemoryBasicInformation -- base, state (committed/free), protect, type
- [x] `NtLockVirtualMemory(0x0054)`: no-op STATUS_SUCCESS (no swap yet -- all pages pinned)
- [x] `NtUnlockVirtualMemory(0x0055)`: no-op STATUS_SUCCESS
- [x] `NtFlushVirtualMemory(0x0056)`: no-op STATUS_SUCCESS (no backing store yet)
- [x] `NtReadVirtualMemory(0x0057)`: identity-mapped memcpy from source address; cross-process via CR3 deferred
- [x] `NtWriteVirtualMemory(0x0058)`: identity-mapped memcpy to target address
- [x] Checked page-range guard `nt_vm_pages()` on Alloc/Free/Protect (rejects zero and wrapping sizes; MEM_RELEASE with size 0 frees the whole allocation)
- [/] `NtAllocateUserPhysicalPages(0x0059)`: AWE stub STATUS_NOT_IMPLEMENTED -> XREF: 03-memory-concurrency/TODO-05-advanced-virtual-memory.md §11 (item: "NtAllocateUserPhysicalPages(0x0059)" at line 242)
- [/] `NtFreeUserPhysicalPages(0x005A)`: AWE stub -> XREF: 03-memory-concurrency/TODO-05-advanced-virtual-memory.md §11 (item: "NtFreeUserPhysicalPages(0x005A)" at line 243)
- [/] `NtMapUserPhysicalPages(0x005B)`: AWE stub -> XREF: 03-memory-concurrency/TODO-05-advanced-virtual-memory.md §11 (item: "NtMapUserPhysicalPages(0x005B)" at line 244)
- [x] New file: `include/kernel/nt/nt_memory.h` -- MEM_COMMIT/RESERVE/RELEASE, PAGE_* flags, MEMORY_BASIC_INFORMATION
- [x] New file: `src/kernel/nt/nt_memory.c` -- 12 SSDT handlers (9 implemented + 3 AWE stubs deferred to advanced-VM §11)
- [x] 2 unit tests: SSDT registration (5 handler checks), constant verification (12 checks) -- test_nt_types.c TEST_CAT_ABI
- [x] Commit: `"kernel: nt -- NtAllocate/Free/Protect/Lock/Read/WriteVirtualMemory"`

**Test checkpoint:** `NtAllocateVirtualMemory` with `MEM_COMMIT | PAGE_READWRITE` returns usable address; write+read round-trip. `NtProtectVirtualMemory` changes RW→RO; write attempt faults. `NtFreeVirtualMemory` with `MEM_RELEASE` returns `STATUS_SUCCESS`. `NtReadVirtualMemory` from kernel to user address space succeeds. AWE APIs (0x0059-0x005B) currently return `STATUS_NOT_IMPLEMENTED`.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 405 kernel + 16 user tests, 0 failures

> **Notes:**
> - **What shipped:** `nt_memory.c` -- 9 VM SSDT handlers (Alloc/Free/Protect/Query/Lock/Unlock/Flush/Read/Write) over VMM+PMM, PAGE_*<->VMM-flag conversion, MEMORY_BASIC_INFORMATION; 3 AWE handlers are STATUS_NOT_IMPLEMENTED stubs.
> - **How it runs:** all 12 handlers dispatch through the SSDT; alloc uses PMM contiguous + VMM mapping, protect re-maps with new flags, read/write are identity-mapped memcpy (cross-process via CR3 deferred).
> - **Downstream effects:** the 9 core VM syscalls back user-mode VirtualAlloc/VirtualProtect/VirtualFree; AWE deferral filed with a concrete owner.
> - **Scope boundary:** AWE (0x0059-0x005B, physical page windows) owned by 03-memory-concurrency/TODO-05-advanced-virtual-memory §11; cross-process read/write via CR3 + per-process isolation owned by the Win32 PE loader work.
> - **Since 2026-12-10:** the memory calls run on `src/kernel/mm/user_vm.c`: private pages, enforced protection, whole-allocation release, rollback, locking and TLB shootdown, so the four deferrals recorded here are closed.

---

## 10. NtQuerySystemInformation / NtQueryInformationProcess

**Release:** 1

Provides OS version, process list, performance counters, and detailed process info to ntdll and user-mode tools.

- [/] `NtQuerySystemInformation(SystemInformationClass, SystemInformation, Length, ReturnLength)`:
  - [x] `SystemBasicInformation (0)`: page size, CPU count, min/max user address, allocation granularity
  - [x] `SystemProcessorInformation (1)`: AMD64 architecture, level, max CPUs
  - [x] `SystemPerformanceInformation (2)`: PMM free/used/total pages
  - [x] `SystemTimeOfDayInformation (3)`: uptime seconds (from §5)
  - [x] `SystemProcessInformation (5)`: PID, state, name list (from §5)
  - [/] `SystemProcessorPerformanceInformation (8)`: deferred -- needs per-CPU time accounting (see Deferred Class Completion Checklist below)
  - [/] `SystemModuleInformation (11)`: deferred -- needs module loader (see Deferred Class Completion Checklist below)
  - [/] `SystemHandleInformation (16)`: deferred -- needs system-wide handle snapshot (see Deferred Class Completion Checklist below)
  - [ ] `SystemObjectInformation (17)`: OB type-stats marshalling (see Deferred Class Completion Checklist below)
  - [ ] `SystemInterruptInformation (23)`: needs per-CPU interrupt counters (see Deferred Class Completion Checklist below)
  - [ ] `SystemExceptionInformation (33)`: needs exception counters (see Deferred Class Completion Checklist below)
  - [/] `SystemRegistryQuotaInformation (37)`: deferred -- needs registry quota model (see Deferred Class Completion Checklist below)
  - [/] `SystemBootPerformanceInformation (custom)`: deferred (→ XREF: `TODO-01-kernel-init-sequencing.md §12`)
  - [x] Unimplemented classes return `STATUS_NOT_IMPLEMENTED` via default case
- [ ] `NtSetSystemInformation(0x00D1)`: stub returning STATUS_NOT_IMPLEMENTED -> XREF: 02-kernel-core/TODO-15-security-reference-monitor.md (SeSystemtimePrivilege / SeSystemEnvironmentPrivilege enforcement)
  - Checked 2026-11-07: `TODO-15` s8 shipped `SeSinglePrivilegeCheck`, and `wall_clock.c:888` already gates on it. `nt_syscall.c:1560` is still the stub.
- [ ] [H] Fixed-size query handlers probe the raw user `Length`, not the derived output size -- §13's full-range `ProbeForWrite` touch makes that an O(pages) DoS. Probe the selected struct size (e.g. NtQueryTimer) -> XREF: `TODO-23 §13`
- [x] `NtQueryInformationProcess` extended with 7 new info classes:
  - `ProcessBasicInformation (0)`: PEB, PID, parent PID, affinity (done in §7)
  - `ProcessTimes (4)`: creation, exit, kernel, user times (zeroed -- the per-task fields exist (TODO-21 §8) but the ring-3 output copy is gated on PTE-aware usercopy; wire here when that lands)
  - `ProcessDebugPort (7)`: 0 (not debugged)
  - `ProcessPriorityClass (18)`: base priority (done in §7)
  - `ProcessHandleCount (20)`: handle_table.count
  - `ProcessSessionInformation (24)`: session 0
  - `ProcessWow64Information (26)`: 0 (native 64-bit)
  - `ProcessImageFileName (27)`: task name string
- [x] 2 unit tests: SystemInfo classes (5 checks incl. PageSize==4096), ProcessInfo classes (4 checks incl. DebugPort==0)
- [x] Commit: `"kernel: nt -- NtQuerySystemInformation and NtQueryInformationProcess"`

**Test checkpoint:** `NtQuerySystemInformation(SystemBasicInformation)` returns correct page size (4096) and processor count. `NtQueryInformationProcess(ProcessBasicInformation)` returns valid PEB address (0x7FFDE000). `SystemProcessInformation` enumerates all running processes.

### Deferred Class Completion Checklist

- [/] `SystemProcessorPerformanceInformation (8)`: add real CPU time accounting first (scheduler tick attribution), then expose per-CPU idle/kernel/user times via `NtQuerySystemInformation`. The accounting groundwork is still pending in `todo/02-kernel-core/TODO-21-process-model-extensions.md` (line 188).
- [/] `SystemModuleInformation (11)`: implement module registry/loader list (`exec_register_module`, lookup/enumeration), then serialize that list in `NtQuerySystemInformation`. Module list work is still planned in `todo/02-kernel-core/TODO-17-binary-system.md` (line 165).
- [/] `SystemHandleInformation (16)`: add a safe system-wide handle table snapshot across all processes (PID + handle + access + object/type), then expose it through class 16. Current implementation has per-process tables only.
- [ ] `SystemObjectInformation (17)`: wire `NtQuerySystemInformation` to OB type stats aggregation. Most raw stats already exist in `src/kernel/ob/ob.c` (line 363), but class 17 marshalling is not implemented.
- [ ] `SystemInterruptInformation (23)`: add per-CPU interrupt counters and return them. You currently have per-vector global IRQ counts in `src/kernel/irq.c` (line 23), but no per-CPU increment path is wired.
- [ ] `SystemExceptionInformation (33)`: add exception counters in the IDT exception path, then expose those totals. Exception handling exists, but exception stats tracking does not.
- [/] `SystemRegistryQuotaInformation (37)`: implement registry quota accounting/enforcement (limit, used, peak) in registry write paths, then query output. Current registry code has no quota model.
- [/] `SystemBootPerformanceInformation (custom)`: boot perf NVRAM read/write is already present in `src/kernel/boot_timing.c` (line 333), but you still need a kernel accessor/API and a class serializer in `NtQuerySystemInformation` for user-mode consumption.
- [/] For all deferred classes: add ABI structs + buffer-size handling + unit tests in `src/kernel/test/test_nt_types.c`, then update TODO-12 §10 checklist states.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 405 kernel + 16 user tests, 0 failures

> **Notes:**
> - **What shipped:** `NtQuerySystemInformation` (5 SystemInfo classes) + `NtQueryInformationProcess` (8 process info classes) through the SSDT; unimplemented classes return STATUS_NOT_IMPLEMENTED via the default case.
> - **How it runs:** each info class marshals kernel state (PMM counts, CPU count, PID/name list, PEB/handle-count) into the caller buffer with length/ReturnLength handling.
> - **Downstream effects:** backs user-mode GetSystemInfo / NtQuerySystemInformation for the implemented classes; the 8 deferred SystemInfo classes are each owner-tracked in the Deferred Class Completion Checklist above.
> - **Scope boundary:** deferred classes need CPU-time accounting (TODO-21), module loader (TODO-17), per-CPU/exception counters, registry quota, boot-perf serialization; NtSetSystemInformation needs SRM privilege enforcement (TODO-15).
> **Notes:** Reopened 2026-11-07, was Deferred: [M] 8 SystemInformation classes (8/11/16/17/23/33/37/custom) return STATUS_NOT_IMPLEMENTED pending their data-source infrastructure (reason: infra) -> XREF: 02-kernel-core/TODO-21-process-model-extensions.md (CPU-time accounting at line 188) + 02-kernel-core/TODO-17-binary-system.md (module list at line 165)
> **Notes:** Reopened 2026-11-07, was Deferred: [M] `NtSetSystemInformation(0x00D1)` stub pending privilege enforcement (reason: infra) -> XREF: 02-kernel-core/TODO-15-security-reference-monitor.md (SeSystemtimePrivilege / SeSystemEnvironmentPrivilege access check)

---

## 11. Extended Error Information (IOSB + LastError)
NT propagates detailed error info through two channels: `IO_STATUS_BLOCK` (async I/O) and `TEB->LastErrorValue` (Win32 `GetLastError`). Both must be populated correctly.

- [x] All file I/O `NtXxx` functions write final `NTSTATUS` into `IoStatusBlock->Status` and byte count / disposition into `IoStatusBlock->Information` (already implemented in §6: NtCreateFile, NtOpenFile, NtReadFile, NtWriteFile, NtQueryDirectoryFile all populate IOSB)
- [x] On every `NTSTATUS` return from a syscall: if `NT_ERROR(status)`, write the Win32 error translation into `TEB->LastErrorValue` (at `gs:[0x68]`) via `RtlNtStatusToDosError`. Wired in both SYSCALL (`syscall_fast.c`) and INT 0x2E (`syscall.c`) return paths.
- [x] `RtlNtStatusToDosError` 12-entry table in `ssdt.c`: SUCCESS->0, ACCESS_DENIED->5, NO_MEMORY->8, INVALID_HANDLE->6, NAME_NOT_FOUND->2, NOT_IMPLEMENTED->50, INVALID_PARAMETER->87, BUFFER_TOO_SMALL->122, ACCESS_VIOLATION->998, PRIVILEGE_NOT_HELD->1314, UNSUCCESSFUL->1, NAME_COLLISION->183. Unknown->317.
- [x] Kernel writes `TEB->LastErrorValue` only in the syscall return path; user-mode `SetLastError` writes `gs:[0x68]` directly without a syscall.
- [x] RtlNtStatusToDosError broad coverage: `s_nt_to_dos` expanded to ~40 rows across the common NTSTATUS classes + success-severity codes, with lookup before the NT_SUCCESS fallback; broad-coverage tests added
- [x] Commit: `"kernel: nt -- IOSB and TEB LastErrorValue propagation"` (607eb38b)

**Test checkpoint:** After a failing `NtOpenFile` (non-existent path), `gs:[0x68]` == Win32 error code (2 = FILE_NOT_FOUND). After `NtReadFile`, IOSB `Status == STATUS_SUCCESS`, `Information == bytes_read`.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 419 kernel + 16 user tests, 0 failures

> **Notes:**
> - **What shipped:** IOSB propagation on all file NtXxx, TEB->LastErrorValue written on NT_ERROR syscall returns, and a ~40-row NTSTATUS->Win32 error table (`s_nt_to_dos` in ssdt.c) over the common status classes + success-severity codes.
> - **How it runs:** SYSCALL + INT 0x2E return paths call RtlNtStatusToDosError; the table lookup runs before the NT_SUCCESS fallback so mapped success codes (TIMEOUT/PENDING/ABANDONED) are not masked to ERROR_SUCCESS.
> - **Downstream effects:** user-mode GetLastError returns Windows-correct codes for the common classes; mappings verified against Microsoft's system-error-code tables.
> - **Scope boundary:** the table covers common classes, not the full ntdll table; per-CPU previous-mode SMP hardening is §12; async IOSB pending completion is owned by the IRP/async I/O work.
> **Verified:** 2026-07-02 | commit `a25b7dbb` | 6/6 items | build OK | abi 419/419 PASS
> **Accepted:** [H] user-mode GetLastError/SetLastError not implemented, so the kernel's TEB->LastErrorValue write is not yet observable through the Win32 API -> XREF: 10-platform-services/TODO-08-win32-api-surface.md §8 (item: "`GetLastError()` -> read `TEB.LastErrorValue`" at line 225)
> **Accepted:** [M] NT_WARNING statuses (e.g. STATUS_BUFFER_OVERFLOW) do not update TEB->LastErrorValue (the syscall return path is NT_ERROR-only); the Win32 error API defines the warning-code policy -> XREF: 10-platform-services/TODO-08-win32-api-surface.md §8 (item: "`SetLastError(code)` -> write `TEB.LastErrorValue`" at line 226)
> **Quality reviewed:** 2026-07-02 | Codex 4x (adversarial, consistency, perf, re-adversarial) | 1H+1M fixed, 1H+1M accepted-XREF | scope: kernel-code-quality

---

## 12. ZwXxx Kernel-Mode Alias Layer

`ZwXxx` names are identical to `NtXxx` in user mode. In kernel mode (`CPL=0`), `ZwXxx` calls bypass the user-mode probe and use kernel-mode access rights directly. This is the convention all of Windows' own drivers and executive components use.

- [x] Add a `ZwXxx` header `include/kernel/nt/zw.h` that declares each `ZwXxx` as a static inline calling `ssdt_dispatch()` directly (15 aliases: ZwClose, ZwCreateFile, ZwOpenFile, ZwReadFile, ZwWriteFile, ZwQueryInformationFile, ZwQueryDirectoryFile, ZwCreateEvent, ZwCreateMutant, ZwCreateSemaphore, ZwQuerySystemInformation, ZwYieldExecution, ZwDuplicateObject, ZwQueryObject, ZwWaitForSingleObject)
- [x] NOTE: 13 of 15 aliases resolve to registered handlers; `ZwDuplicateObject`/`ZwQueryObject` target SSDT 0x0001/0x0002, unregistered (fail closed) until the NT-ABI wrappers land in §30.
- [x] Previous-mode tracking via `ssdt_set_previous_mode()`/`ssdt_previous_mode()`: syscall entry paths (SYSCALL + INT 0x2E) set UserMode before dispatch, restore KernelMode after. ZwXxx callers leave mode at KernelMode. Handlers use `ProbeForReadIfUser()`/`ProbeForWriteIfUser()` convenience wrappers.
- [x] Add `ProbeForRead(Address, Length, Alignment)` and `ProbeForWrite(Address, Length, Alignment)` in `ssdt.c`: validate NULL, overflow, range below `MM_USER_PROBE_ADDRESS` (0x7FFF0000), alignment (power of 2). Returns `STATUS_ACCESS_VIOLATION` or `STATUS_DATATYPE_MISALIGNMENT`.
- [x] Add `ASSERT_KERNEL_CALLER()` macro in `zw.h`: returns `STATUS_PRIVILEGE_NOT_HELD` if previous mode is UserMode.
- [x] Convention documented in `zw.h` header comment: kernel calls Zw (no probe), user calls Nt via SYSCALL (probed). Both resolve to the same SSDT handler.
- [/] Previous-mode moved to per-thread (`struct thread.previous_mode` via `thread_current()`); cross-CPU closure needs per-CPU `thread_current()` -> XREF: 03-memory-concurrency/TODO-07-smp-phase2.md §3 (item: "Per-CPU current-thread cursor")
- [x] Commit: `"kernel: nt -- ZwXxx kernel-mode alias layer with CPL probe bypass"` (638568e8)

**Test checkpoint:** `ZwClose` from CPL=0 succeeds without user-buffer probe. CPL=3 call with kernel-space pointer returns `STATUS_ACCESS_VIOLATION`. `ASSERT_KERNEL_CALLER()` fires `STATUS_PRIVILEGE_NOT_HELD` from ring 3.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 423 kernel + 16 user tests, 0 failures
> **Notes:**
> - Shipped: ZwXxx CPL-bypass alias layer (15 static-inline aliases), ProbeForRead/Write user-buffer validation, ASSERT_KERNEL_CALLER, per-thread NT previous-mode.
> - Integrates: syscall entry (SYSCALL + INT 0x2E) sets UserMode before dispatch; handlers gate probes via ProbeFor*IfUser() on ssdt_previous_mode().
> - Downstream: previous_mode moved from a global to struct thread; reset to KernelMode on every slot-reuse and reap path (before the THREAD_FREE publish).
> - Scope boundary: 13/15 aliases live; ZwDuplicateObject/ZwQueryObject slots + full cross-CPU cursor deferred.
> - Canonical: zw.h header comment + ssdt.c SMP-closure note.
> **Verified:** 2026-07-02 | commit `777ca1de` | 6/7 items | build OK | abi 423/423 + sched 296 PASS
> **Accepted:** [H] `thread_reap_kernel_slot` publishes THREAD_FREE before APC rundown + field cleanup finish (pre-existing SMP reap race; a lockless kthread_create scan can claim the slot mid-reap) -> XREF: 03-memory-concurrency/TODO-07-smp-phase2.md §3 (item: "`thread_reap_kernel_slot` publishes `THREAD_FREE`" at line 132)
> **Accepted:** [M] cross-CPU probe-gating: `ssdt_previous_mode()` resolves via `thread_current()`, which reads the global current-thread cursor, not per-CPU state -> XREF: 03-memory-concurrency/TODO-07-smp-phase2.md §3 (item: "Per-CPU current-thread cursor" at line 123)
> **Deferred:** [M] `ZwDuplicateObject`/`ZwQueryObject` dispatch to unregistered SSDT 0x0001/0x0002 (fail closed) -> XREF: 02-kernel-core/TODO-12 §30 (item: "Register `NtDuplicateObject` → SSDT 0x0001" at line 1084; item: "Expose `NtQueryObject` at SSDT 0x0002" at line 1089)
> **Quality reviewed:** 2026-07-02 | Codex 8x (adversarial x2, consistency x2, perf x2, re-adversarial x2) | 2H+4M+1L fixed, 1H+2M deferred/accepted-XREF | scope: kernel-code-quality

---

## 13. File Metadata and Device Control
Extended file operations: metadata queries, attribute modification, device I/O control, file locking, I/O completion ports. These are the Win32 `GetFileAttributes`, `SetFileTime`, `DeviceIoControl`, `LockFile` foundation.

- [x] `NtQueryInformationFile` (SSDT 0x0015): FileBasicInformation (4), FileStandardInformation (5), FileNameInformation (9), FilePositionInformation (14), FileNetworkOpenInformation (34). Uses VFS stat + FILE_OBJECT offset. FileAllInformation (18) deferred (compound query).
- [x] `NtSetInformationFile` (SSDT 0x0016): FileBasicInformation (set times/attrs), FileDispositionInformation (delete-on-close), FileRenameInformation (UTF-16 rename), FilePositionInformation (seek), FileEndOfFileInformation (truncate), FileAllocationInformation (pre-allocate).
- [x] `NtDeleteFile` (SSDT 0x0014): delete by path via OBJECT_ATTRIBUTES -> vfs_unlink.
- [x] `NtQueryDirectoryFile`: extended info classes (FileDirectoryInformation, FileBothDirectoryInformation, FileIdBothDirectoryInformation) implemented in §28 with per-entry vfs_stat metadata, 8-byte-aligned packing, ReturnSingleEntry/RestartScan, and FILE_OBJECT cursor state.
- [x] `NtDeviceIoControlFile` (SSDT 0x0019): registered, returns STATUS_INVALID_DEVICE_REQUEST until IRP framework (driver model prerequisite). METHOD_* constants defined.
- [x] `NtFsControlFile` (SSDT 0x001A): registered, returns STATUS_INVALID_DEVICE_REQUEST (requires FS-specific control codes).
- [x] `NtFlushBuffersFile` (SSDT 0x0018): calls VFS flush op on the file's vfs_node.
- [x] `NtLockFile` (SSDT 0x001D): calls vfs_lock_file(), shared or exclusive by its ExclusiveLock argument (section 35).
- [x] `NtUnlockFile` (SSDT 0x001E): calls vfs_unlock_file().
- [x] `NtNotifyChangeDirectoryFile` (SSDT 0x001F): registered, returns STATUS_INVALID_DEVICE_REQUEST (requires async I/O / IRP pending infrastructure).
- [x] `NtQueryVolumeInformationFile` (SSDT 0x0020): size, full-size, volume and attribute classes; every field the volume's own since section 49 (first shipped with fixed values).
- [x] `NtQueryAttributesFile` (SSDT 0x0028): lightweight stat by path via OBJECT_ATTRIBUTES -> vfs_stat -> FILE_BASIC_INFORMATION.
- [x] `NtCancelIoFile` (SSDT 0x0026) / `NtCancelIoFileEx` (SSDT 0x0027): no-op success (all I/O is synchronous; nothing to cancel).
- [x] `NtCreateIoCompletion` (SSDT 0x0088) / `NtSetIoCompletion` (SSDT 0x0089) / `NtRemoveIoCompletion` (SSDT 0x008A): 16-port pool, 64-entry ring buffer per port, post/dequeue round-trip functional.
- [x] `NtCreateMailslotFile` (SSDT 0x001C): registered, returns STATUS_INVALID_DEVICE_REQUEST (one-way IPC deferred).
- [x] `NtReadFileScatter` (SSDT 0x0024) / `NtWriteFileGather` (SSDT 0x0025): registered, returns STATUS_INVALID_DEVICE_REQUEST (requires page-aligned buffer segments).
- [x] Commit: `"kernel: nt -- file metadata, device control, I/O completion ports"` (928051e4)

**Test checkpoint:** `NtQueryInformationFile(FileBasicInformation)` returns valid timestamps. `NtSetInformationFile(FileDispositionInformation)` marks file for delete; file removed after close. `NtDeviceIoControlFile` reaches driver dispatch. I/O completion port post + dequeue round-trip succeeds.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 426 kernel + 16 user tests, 0 failures
> **Notes:**
> - Shipped: 18 NtXxx file-metadata/device-control/IO-completion handlers in nt_file.c; IRP-dependent ops are honest STATUS_INVALID_DEVICE_REQUEST stubs.
> - Integrates: SSDT 0x0014-0x0028 + 0x0088-0x008A; ALPC posts completion packets into the same IOCP ports via io_completion_post.
> - Hardened this review: rename length validation, lazy stat (no query-loop DoS), FileNameInformation overflow contract + bounded copy, volume-info offset-18 ABI (details in commit).
> - Scope boundary: user-buffer probes, IOCP OB-isolation, IXFS long-name rejection deferred to owners; & 0x7F narrowing + size-hint omission are known Lows.
> - Test gap: security-path negative tests need a live VFS file-handle fixture; registration checks cover all handlers.
> **Verified:** 2026-07-02 | commit `24c110fb` | 16/16 items | build OK | abi 426/426 PASS
> **Accepted:** [Critical] IOCP `idx+0x10000` pseudo-handles are globally guessable (cross-task inject/drain), no per-process OB isolation -> XREF: 02-kernel-core/TODO-05 §9 (item: "Migrate IO completion ports to OB handles" at line 372)
> **Accepted:** [M] IXFS silently truncates names > 252 bytes on rename/create, so a 252-259 char op resolves to a different entry -> XREF: 05-storage-filesystems/TODO-06 §12 (item: "Reject over-length names" at line 297)
> **Quality reviewed:** 2026-07-02 | Codex 8x (adversarial x2, consistency x2, perf x2, re-adversarial x2) | 4H+4M fixed, 1Crit+1M accepted-XREF | scope: kernel-code-quality

---

## 14. Registry Syscalls (Core CRUD)

> [!NOTE]
> Full registry engine implemented in TODO-14-registry-completion.md. This section wires the core registry CRUD operations into the SSDT with NT-compatible signatures and NTSTATUS return values. Advanced operations (flush, notify, save/restore, hive load/unload) are in §15.

- [x] `NtCreateKey(KeyHandle, DesiredAccess, ObjectAttributes, TitleIndex, Class, CreateOptions, Disposition)` → SSDT 0x0090
- [x] `NtOpenKey(KeyHandle, DesiredAccess, ObjectAttributes)` → SSDT 0x0092
- [x] `NtOpenKeyEx(KeyHandle, DesiredAccess, ObjectAttributes, OpenOptions)` → SSDT 0x0094
- [x] `NtDeleteKey(KeyHandle)` → SSDT 0x0095
- [x] `NtSetValueKey(KeyHandle, ValueName, TitleIndex, Type, Data, DataSize)` → SSDT 0x0096
- [x] `NtQueryValueKey(KeyHandle, ValueName, KeyValueInformationClass, KeyValueInformation, Length, ResultLength)` → SSDT 0x0097
- [x] `NtDeleteValueKey(KeyHandle, ValueName)` → SSDT 0x0098
- [x] `NtEnumerateKey(KeyHandle, Index, KeyInformationClass, KeyInformation, Length, ResultLength)` → SSDT 0x0099
- [x] `NtEnumerateValueKey(KeyHandle, Index, KeyValueInformationClass, KeyValueInformation, Length, ResultLength)` → SSDT 0x009A
- [x] `NtQueryKey(KeyHandle, KeyInformationClass, KeyInformation, Length, ResultLength)` → SSDT 0x009B
- [x] Registry syscalls with 5+ args (NtSetValueKey, NtQueryValueKey, NtEnumerate*, NtQueryKey, NtCreateKey Disposition) drop a5/a6 on real ring-3 calls until the entry paths load user-stack args.
  - §34 delivers them all since 2026-12-11, the Disposition output of NtCreateKey included.
- [x] `NtEnumerateKey(KeyFullInformation)` opens a transient child HKEY per entry (128-slot pool, fails under handle pressure). Add a `RegQueryInfoKeyDirect(reg_key_t*)` metadata helper to fill KEY_FULL_INFORMATION without a handle.
  - Done: `reg_query_child_full_info` reads it under the parent's right with no handle; the second lookup by name is section 40
- [x] Commit: `"kernel: nt -- core registry syscalls wired to SSDT (create/open/query/set/delete/enumerate)"` (6d6535d5)

**Test checkpoint:** `NtCreateKey` under `\Registry\Machine\Software\Test` returns `STATUS_SUCCESS`. `NtSetValueKey` + `NtQueryValueKey` round-trip succeeds. `NtDeleteKey` removes the key. `NtEnumerateKey` iterates subkeys correctly.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 426 kernel + 16 user tests, 0 failures
> **Notes:**
> - Shipped: 10 NtXxx core-CRUD registry handlers in nt_registry.c wired to SSDT 0x0090-0x009B via registry.c Win32 helpers.
> - Integrates: paths resolve via nt_reg_resolve_path (\Registry\Machine|User|CurrentConfig); handles are HKEY pseudo-handles, not OB table.
> - Hardened this review: root-name exact-match boundary (no MachineXYZ->HKLM aliasing), sizeof-1->__builtin_offsetof header math across 12 sites (details in commit).
> - Scope boundary: HKEY-not-OB and UTF-16 decode stay with TODO-14 §4, registry SMP locking with TODO-14 §14.
> - Test gap: STATUS_KEY_HAS_CHILDREN has no test; the ring-3 checks of a wide call are section 39's.
> **Verified:** 2026-07-02 | commit `1d898565` | 13/13 items (10 at this commit) | build OK | abi 426/426 PASS
> **Notes:** Reopened 2026-11-07 for two items, both built since: arguments 5 and up arrive (section 34, reviewed there), and a full key record is read without a handle (02-kernel-core/TODO-14 §1, reviewed there). Closed 2026-12-19.
> **Accepted:** [M] exact-root match + resolver treat UNICODE_STRING as NUL-terminated ASCII (counted contract) -> XREF: 02-kernel-core/TODO-14 §4 (item: "UTF-16 decode for `UNICODE_STRING` inputs (kernel-wide)")
> **Quality reviewed:** 2026-07-02 | Codex 4x (adversarial, consistency, perf, re-adversarial) | 1H+1M fixed, 1H+2M deferred/accepted-XREF | scope: kernel-code-quality


---

## 15. Registry Syscalls (Advanced)

**Release:** 1

> [!NOTE]
> Persistence, notification, and hive management operations. Depends on §14 (core CRUD) and TODO-14 hive infrastructure.

- [x] `NtFlushKey(KeyHandle)` → SSDT 0x009C: delegates to `registry_flush()`
- [/] `NtNotifyChangeKey(KeyHandle, Event, ..., CompletionFilter, WatchTree, Asynchronous)` → SSDT 0x009D (STATUS_NOT_IMPLEMENTED; §3 shipped the watcher engine, syscall wiring pending -> XREF: 02-kernel-core/TODO-14 §4)
- [x] `NtRenameKey(KeyHandle, NewName)` → SSDT 0x009F (uses `RegRenameKey` helper)
- [x] `NtSaveKey(KeyHandle, FileHandle)` / `NtSaveKeyEx(...)` → SSDT 0x00A0/0x00A1 (resolves FileHandle via `vfs_get_path_from_node`, then `hive_save`)
- [x] `NtRestoreKey(KeyHandle, FileHandle, Flags)` → SSDT 0x00A2 (same path resolution, then `hive_load`)
- [x] `NtLoadKey(ObjectAttributes, ObjectAttributes)` / `NtLoadKeyEx(...)` → SSDT 0x00A3/0x00A4 (creates registry mountpoint, loads hive file by path)
- [x] `NtUnloadKey(ObjectAttributes)` / `NtUnloadKeyEx(...)` → SSDT 0x00A5/0x00A6 (uses `RegUnloadHive` helper)
- [ ] **NtUnloadKey provenance guard**: NtUnloadKey unloads ANY resolved subkey (no loaded-by-NtLoadKey check), so a caller can destroy \Registry\Machine\SYSTEM. Record loaded-hive roots in NtLoadKey; NtUnloadKey must match before RegUnloadHive.
- [x] Commit: `"kernel: nt -- advanced registry syscalls (flush/notify/save/restore/hive load)"` (dd22e696)

**Test checkpoint:** `NtFlushKey` completes without error. `NtNotifyChangeKey` fires callback after `NtSetValueKey` on watched key. `NtSaveKey` + `NtRestoreKey` round-trip succeeds.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 426 kernel + 16 user tests, 0 failures
> **Notes:**
> - Shipped: 9 advanced registry handlers (flush/rename/save/restore/load/unload hive) in nt_registry.c wired to SSDT 0x009C-0x00A6 via registry.c helpers; NtNotifyChangeKey is a tracked STATUS_NOT_IMPLEMENTED stub.
> - Integrates: NtSaveKey/Restore resolve FileHandle via resolve_file_handle_path (ObpFileType check) -> hive_save/hive_load; NtLoadKey creates a mountpoint + rolls back a newly-created key on hive_load failure.
> - Reviewed this pass: handler wiring correct; hive-parse robustness bugs are registry.c engine scope (TODO-14 §8), and NtUnloadKey lacks a loaded-hive provenance guard (filed Critical).
> - Scope boundary: hive_load bounds/transactionality + journal validation -> TODO-14 §8; change notifications -> TODO-14 §3; registry SMP locking -> TODO-31 §14; UTF-16 decode -> TODO-14 §5.
> - Test gap: NtSaveKey/RestoreKey/LoadKey functional paths + NtUnloadKey provenance rejection are untested (registration-only).
> **Verified:** 2026-07-02 | commit `422113c1` | 6/8 items | build OK | abi 426/426 PASS
> **Notes:** Reopened 2026-11-07, was Deferred: [Critical] NtUnloadKey unloads any resolved subkey with no loaded-hive provenance check (can destroy \Registry\Machine\SYSTEM)
> **Notes:** Reopened 2026-11-07, was Deferred: [M] NtNotifyChangeKey returns STATUS_NOT_IMPLEMENTED (§3 shipped the watcher engine; the syscall wiring is §4) -> XREF: 02-kernel-core/TODO-14 §4 (item: "NtNotifyChangeKey" at line 297)
> **Accepted:** [H] hive_load apply pass mutates the live tree with no rollback (closed 2026-12-19: a load counts its room in the hold that fills the tree) -> XREF: 02-kernel-core/TODO-14 §14 (item: "A hive load is one hold from looking up its path to its last value")
> **Quality reviewed:** 2026-07-02 | Codex 3x (adversarial, consistency, perf) | 0 fixed, 1Crit+1M deferred, 2H+1M accepted-XREF | scope: kernel-code-quality


---

## 16. Token Open, Query, and Adjust Syscalls

**Release:** 1

> [!NOTE]
> Token implementation exists in `src/kernel/security/token.c` (→ XREF TODO-15 §7). This section wires the "operate on an existing token" surface (open, query, set, adjust) plus `NtAllocateLocallyUniqueId` into the SSDT. Token creation/derivation and SRM access check are in §29.

- [x] `NtOpenProcessToken(ProcessHandle, DesiredAccess, TokenHandle)` → SSDT 0x00B0 (resolves process handle, returns task->token via `NtOpenProcessToken` library)
- [x] `NtOpenProcessTokenEx(ProcessHandle, DesiredAccess, HandleAttributes, TokenHandle)` → SSDT 0x00B1 (HandleAttributes currently ignored; inherit/audit flags tracked in TODO-05 §2)
- [x] `NtOpenThreadToken(ThreadHandle, DesiredAccess, OpenAsSelf, TokenHandle)` → SSDT 0x00B2 (falls back to owning task's primary token; thread impersonation slot pending → XREF: 02-kernel-core/TODO-15 §2)
- [x] `NtOpenThreadTokenEx(ThreadHandle, DesiredAccess, OpenAsSelf, HandleAttributes, TokenHandle)` → SSDT 0x00B3
- [x] `NtQueryInformationToken(TokenHandle, Class, Buffer, Length, ReturnLength)` → SSDT 0x00B4 (13 info classes via library; TokenSource is enum-defined but not yet wired -- falls to STATUS_INVALID_INFO_CLASS)
- [x] `NtSetInformationToken(TokenHandle, Class, Buffer, Length)` → SSDT 0x00B5 (all classes currently return STATUS_INVALID_INFO_CLASS; TokenIntegrityLevel + ownership-transfer setters deferred → XREF: 02-kernel-core/TODO-15 §7)
- [x] `NtAdjustPrivilegesToken(TokenHandle, DisableAllPrivileges, NewState, BufferLength, PreviousState, ReturnLength)` → SSDT 0x00B6 (unpacks TOKEN_PRIVILEGES, delegates to library)
- [x] `NtAdjustGroupsToken(TokenHandle, ResetToDefault, NewState, BufferLength, PreviousState, ReturnLength)` → SSDT 0x00B7 (unpacks TOKEN_GROUPS, delegates to library)
- [x] `NtAllocateLocallyUniqueId(Luid)` → SSDT 0x00C3 (SSDT wrapper around `NtAllocateLocallyUniqueId` in luid.c)
- [ ] NtAdjustPrivileges/GroupsToken mutate the token before proving PreviousState holds the required old-state entries, so an undersized buffer loses rollback state. Pre-scan the required count and return STATUS_BUFFER_TOO_SMALL without mutating.
- [x] Commit: `"kernel: nt -- token open/query/adjust syscalls"` (d692c058)

**Test checkpoint:** `NtOpenProcessToken` returns valid token handle. `NtQueryInformationToken(TokenUser)` returns correct SID. `NtAdjustPrivilegesToken` enables/disables a privilege. `NtAllocateLocallyUniqueId` returns monotonically increasing LUIDs.

> **Test runner:** `scripts\debug\kernel\run-security-tests.bat` (SUITE=security) | 1010 kernel + 16 user tests, 0 failures
> **Notes:**
> - Shipped: 9 token syscall handlers in nt_token.c wired to SSDT 0x00B0-0x00B7 + 0x00C3; thin wrappers over the token.c library + luid.c.
> - Hardened this review: fixed a Critical PreviousState capacity over-count + the count-field overwrite (offsetof sizing), added a NULL-output guard in NtQueryInformationToken, corrected stale claims (13 classes; NtSetInformationToken rejects all).
> - Scope boundary: query marshalling -> TODO-15 §4; deep-copy setters/per-token lock -> TODO-15; PID/TID handles -> TODO-05 §9; granted_access -> TODO-15 §8; HandleAttributes -> TODO-05 §2; probes -> §6/§29.
> - Test gap: token-adjust success paths + PreviousState size edge cases (0/header-only/one-entry) + valid-class query positive paths are untested.
> **Verified:** 2026-07-02 | commit `7183b1bd` | 9/10 items | build OK | security 1010/1010 PASS
> **Notes:** Reopened 2026-11-07, was Deferred: [H] NtAdjustPrivileges/GroupsToken mutate the token before proving PreviousState can hold the old-state entries, so an undersized buffer loses rollback state
> **Accepted:** [H] token queries return kernel-owned SID pointers + TokenGroups uses the wrong header offset (unusable ABI / kernel-layout leak) -> XREF: 02-kernel-core/TODO-15 §4 (item: "TokenXxx query marshalling" at line 335)
> **Quality reviewed:** 2026-07-02 | Codex 4x (adversarial, consistency, perf, re-adversarial) | 1Crit+2H fixed, 1H accepted-XREF, 1H deferred | scope: kernel-code-quality


---

## 17. Directory and Symbolic Link Object Syscalls

**Release:** 1

Namespace manipulation -- create, open, and query Ob directory objects and symbolic links from user mode.

- [x] `NtCreateDirectoryObject(DirectoryHandle, DesiredAccess, ObjectAttributes)` → SSDT 0x0120 (nt_namespace.c -- ob_ns_create_directory + ObInsertObject + ObpAllocateHandle; rejects duplicate via ObLookupObjectByName)
- [x] `NtOpenDirectoryObject(DirectoryHandle, DesiredAccess, ObjectAttributes)` → SSDT 0x0121 (nt_namespace.c -- thin wrapper around library NtOpenDirectoryObject in ob.c)
- [x] `NtQueryDirectoryObject(DirHandle, Buffer, Length, SingleEntry, Restart, Context, ReturnLength)` → SSDT 0x0122 (nt_namespace.c -- its seven native arguments since section 35: a4=ReturnSingleEntry, a5=RestartScan, a6=Context*, a7=ReturnLength*)
- [x] `NtCreateSymbolicLinkObject(LinkHandle, DesiredAccess, ObjectAttributes, LinkTarget)` → SSDT 0x0123 (nt_namespace.c -- ob_ns_create_symlink + ObInsertObject; bounded target length)
- [x] `NtOpenSymbolicLinkObject(LinkHandle, DesiredAccess, ObjectAttributes)` → SSDT 0x0124 (nt_namespace.c -- ObLookupObjectByName with ObpSymlinkType to stop at the link itself)
- [x] `NtQuerySymbolicLinkObject(LinkHandle, LinkTarget, ReturnedLength)` → SSDT 0x0125 (nt_namespace.c -- ObpLookupHandle + type-check against ObpSymlinkType + bounded copy of target string)
- [ ] `NtQueryDirectoryObject` returns the legacy 96-byte ASCII OBJECT_DIRECTORY_INFORMATION row, not the native UNICODE_STRING ABI; ntdll callers get bogus data. Define the native struct + byte ReturnLength. XREF: TODO-14 §5.
- [ ] `oa_name` (nt_namespace.c) ignores OBJECT_ATTRIBUTES.RootDirectory, so relative object names resolve as absolute/wrong namespace. Honor RootDirectory: reference the dir handle + resolve ObjectName relative to it.
- [x] Commit: `"kernel: nt -- directory and symbolic link object syscalls"` (6052c7aa)

**Test checkpoint:** `NtCreateDirectoryObject` creates `\Test`; `NtOpenDirectoryObject` opens it. `NtCreateSymbolicLinkObject` creates `\TestLink → \Test`; `NtQuerySymbolicLinkObject` returns `\Test`.

> **Test runner:** `scripts\debug\kernel\run-ob-tests.bat` (SUITE=ob) | 426 kernel + 16 user tests, 0 failures
> **Notes:**
> - Shipped: 6 namespace handlers (create/open/query directory + symbolic link) in nt_namespace.c wired to SSDT 0x0120-0x0125 via the OB namespace library.
> - Integrates: atomic create-rollback (handle-alloc-before-insert, OB_FLAG_PERMANENT clear); query handlers ObpLookupHandle + type-check; symlink depth guard OB_SYMLINK_DEPTH=8.
> - Reviewed this pass: handler wiring correct; the trust-boundary + UAF + native-ABI gaps are systemic/infrastructure, filed to their owners; corrected the stale a6-packing doc.
> - Scope boundary: missing probes -> §29 probe list; lookup-then-ref UAF -> TODO-05 §3; native directory ABI + RootDirectory -> §17; UTF-16 decode -> TODO-14 §5.
> - Test gap: ReturnSingleEntry/RestartScan packed-flag paths + relative-name (RootDirectory) create/open are untested.
> **Verified:** 2026-07-02 | commit `517cb921` | 6/8 items | build OK | ob 426/426 PASS
> **Accepted:** [Critical] handlers deref raw user pointers with no ProbeFor*IfUser (systemic NT trust boundary) -> XREF: 02-kernel-core/TODO-12 §29 (item: "Namespace + token syscalls deref raw user pointers" at line 1281)
> **Accepted:** [Critical] NtQuerySymbolicLinkObject reads an unpinned ObpLookupHandle object (concurrent NtClose UAF) -> XREF: 02-kernel-core/TODO-05 §3 (item: "Add `ObpReferenceObjectByHandle(table, handle, required_type, required_access, out_body, out_granted)` primitive" at line 153)
> **Accepted:** [H] UNICODE_STRING.Buffer cast to const char* (ASCII assumption) -> XREF: 02-kernel-core/TODO-14 §5 (item: "UTF-16 decode for `UNICODE_STRING` inputs (kernel-wide)" at line 273)
> **Notes:** Reopened 2026-11-07, was Deferred: [H] NtQueryDirectoryObject returns the legacy 96-byte ASCII row, not the native UNICODE_STRING ABI
> **Notes:** Reopened 2026-11-07, was Deferred: [H] oa_name ignores OBJECT_ATTRIBUTES.RootDirectory (relative names resolve as absolute)
> **Quality reviewed:** 2026-07-02 | Codex 3x (adversarial, consistency, perf) | 0 fixed, 2Crit+1H accepted-XREF, 2H deferred | scope: kernel-code-quality


---

## 18. Section and Memory-Mapped File Syscalls

**Release:** 1

> [!NOTE]
> Section (shared memory) object type implemented in TODO-05 §7 (`ob_section.c`). SSDT wiring lives in `src/kernel/nt/nt_section.c` (registers 0x005C-0x0062 after `nt_memory_register_ssdt()`). `NtCreateSection` packs `SectionPageProtection` (low 32) and `AllocationAttributes` (high 32) in SSDT arg `a5`; optional `NT_MAPVIEW_ARGS` at `a5` extends `NtMapViewOfSection` beyond the first four register slots.

- [x] `NtCreateSection(SectionHandle, DesiredAccess, ObjectAttributes, MaximumSize, SectionPageProtection, AllocationAttributes, FileHandle)` → SSDT 0x005C:
  - `AllocationAttributes`: `SEC_COMMIT = 0x8000000`, `SEC_RESERVE = 0x4000000`, `SEC_IMAGE = 0x1000000`, `SEC_NOCACHE = 0x10000000`
  - If `FileHandle` non-NULL: file-backed section; otherwise page-file-backed
- [x] `NtOpenSection(SectionHandle, DesiredAccess, ObjectAttributes)` → SSDT 0x005D
- [x] `NtMapViewOfSection(SectionHandle, ProcessHandle, BaseAddress, ZeroBits, CommitSize, SectionOffset, ViewSize, InheritDisposition, AllocationType, Win32Protect)` → SSDT 0x005E
- [x] `NtUnmapViewOfSection(ProcessHandle, BaseAddress)` → SSDT 0x005F
- [x] `NtExtendSection(SectionHandle, NewMaximumSize)` → SSDT 0x0060
- [x] `NtQuerySection(SectionHandle, SectionInformationClass, Buffer, Length, ReturnLength)` → SSDT 0x0061:
  - `SectionBasicInformation (0)`: base address, size, attributes
  - `SectionImageInformation (1)`: entry point, image base, stack info (for PE sections)
- [x] `NtAreMappedFilesTheSame(File1MappedAsAnImage, File2MappedAsFile)` → SSDT 0x0062
- [ ] `ObUnmapViewOfSectionByBase` scans only live section handles, so closing the section handle before `NtUnmapViewOfSection` leaks the view/pages. Add a handle-independent per-task view index ((pid,base) -> referenced SECTION_OBJECT).
- [ ] `NtMapViewOfSection` parses `Win32Protect` but `map_user_page_impl` (vmm.c) hardcodes RW+User PTE flags, so PAGE_READONLY sections map writable (no W^X). Pass section protection into `vmm_map_user_range`.
- [ ] `ObMapViewOfSectionFull` holds the irqsave section lock across the `vmm_map_user_range` call (interrupts off, O(pages)). Snapshot view state under the lock, drop it for VMM work, reacquire to publish/rollback.
- [x] Commit: `"kernel: nt -- section and memory-mapped file syscalls"`

**Test checkpoint:** `NtCreateSection` with `SEC_COMMIT` creates pagefile-backed section. `NtMapViewOfSection` maps into current process; write/read round-trip. `NtUnmapViewOfSection` unmaps. File-backed section maps file contents correctly.

> **Test runner:** `scripts\debug\kernel\run-ob-tests.bat` (SUITE=ob) | 426 kernel + 16 user tests, 0 failures
> **Notes:**
> - Shipped: 7 section/mmap handlers (create/open/map/unmap/extend/query/same) in nt_section.c wired to SSDT 0x005C-0x0062; anon + file-backed sections, per-PID view tracking, 11 ProbeFor sites.
> - Reviewed this pass: probing/sizing solid; mmap lifetime + protection gaps need per-process page tables + a handle-independent view index (infrastructure); OS Comparison row downgraded to in-progress.
> - Scope boundary: Win32Protect + section-lock + unmap-after-close -> new §18 items; the 7 pre-existing accepts (10-param ABI, cross-proc, SEC_RESERVE, SectionImageInfo, ObpLookupHandle UAF, granted_access, O(n) scans) stay valid below.
> - Test gap: Win32Protect enforcement + unmap-after-close + NtAreMappedFilesTheSame untested.

> **Codex (2026-04-14):** Fixed page-count overflow (64-bit math + `section_page_count_from_size`), per-section `spinlock_t` for views/size/phys, `oa_probe_ascii_name` for user `OBJECT_ATTRIBUTES`, NULL buffer guard in `ObQuerySectionObject`, file-backed create uses single validated `FILE_OBJECT` for `vfs_read` (no second lookup), `ObExtendSection` double-checked backing swap under lock.
> **Verified:** 2026-07-02 | commit `b82c51de` | 7/10 items | build OK | ob 426/426 PASS
> **Notes:** Reopened 2026-11-07, was Deferred: [H] Win32Protect parsed but never applied; map_user_page_impl hardcodes RW+User so PAGE_READONLY sections map writable (no W^X)
> **Notes:** Reopened 2026-11-07, was Deferred: [H] closing the section handle makes its view un-unmappable (ObUnmapViewOfSectionByBase scans only live handles), leaking view/pages/VA
> **Notes:** Reopened 2026-11-07, was Deferred: [H] ObMapViewOfSectionFull holds the irqsave section lock across the per-page VMM loop (interrupts off)
> **Quality reviewed:** 2026-07-02 | Codex 3x (adversarial, consistency, perf) | 0 fixed (OS Comparison row reconciled), 3H deferred, 7+1 accepted-XREF | scope: kernel-code-quality
> **Accepted:** (1) `NtMapViewOfSection` full 10-parameter Windows stack ABI not wired on INT 0x2E / fast syscall (only 4-5 GPR slots today); extended fields use optional `NT_MAPVIEW_ARGS*` at `a5` when non-NULL -> XREF: 02-kernel-core/TODO-12 §4 (item: "Extend INT 0x2E + SYSCALL entry to read stack arguments 5-6+", names `syscall_handler_2e`/`syscall_entry.asm` to retrofit, deletes `NT_MAPVIEW_ARGS` + `NtCreateSection` packed-flags kludge at `nt_section.c:93-94`). (2) Cross-process map / other-process `NtUnmapViewOfSection` -> XREF: 03-memory-concurrency/TODO-04 §5 (item: "Retrofit `src/kernel/nt/nt_section.c` once per-process page tables exist", names both guards at `nt_section.c:182`/`235` to remove). (3) `SEC_RESERVE`-only sparse pagefile sections without physical pages -> XREF: 03-memory-concurrency/TODO-04 §5 (item: "Implement `SEC_RESERVE` sparse pagefile-backed sections", names `ObCreateSectionEx` pre-alloc behavior to convert to zero-page PTEs + demand fault). (4) `SectionImageInformation` full Windows layout + PE parse (entry point, stack) -> XREF: 02-kernel-core/TODO-08 §8 (item: `NtQuerySection(..., SectionImageInformation)` PE persist at line 210 -- names backing `SECTION_OBJECT`/`ob_section.c`/`nt_section.c` retrofit list). (5) Initial `ObpLookupHandle` UAF race in `nt_section.c` (body could be freed by concurrent `NtClose` on another thread of the same task between lookup and use) -> XREF: 02-kernel-core/TODO-05 §2 (item: "Add `ObpReferenceObjectByHandle(...)` primitive", explicitly names retrofit list including all of `nt_section.c` and `ObUnmapViewOfSectionByBase` at `ob_section.c:414`). (6) Section handle `granted_access` not enforced per Windows rights model (`SECTION_MAP_READ/WRITE/EXECUTE`, `SECTION_EXTEND_SIZE`, `SECTION_QUERY`) -> XREF: 02-kernel-core/TODO-15 §8 (item: "Enforce per-handle `granted_access` on section syscalls", names required masks per handler and the `test_ob.c` negative test to add). (7) `ObUnmapViewOfSectionByBase` and `ObAreMappedFilesTheSame` O(handle_capacity × SECTION_MAX_VIEWS) scans on every call -> XREF: 02-kernel-core/TODO-05 §2 (item: "Add per-task view-base index", names both functions and `(task_pid, base_addr)` key to add to `struct task`).


---

## 19. Timer Control Syscalls

**Release:** 1

> [!NOTE]
> Timer object type implemented in TODO-05 (`ob_timer.c`). Time source APIs (NtQuerySystemTime, etc.) implemented in TODO-08 §9; timer resolution APIs in TODO-08 §8. This section provides the full timer control surface and SSDT wiring. SSDT handlers live in `src/kernel/nt/nt_timer.c`. The armed-timer queue is a singly-linked list of `TIMER_OBJECT` bodies; `nt_timer_tick()` walks it from both `lapic_timer_handler` (LAPIC path) and `pit_tick_increment` (PIT/TCG path) on every tick under an irqsave spinlock, calling `event_set()` on any timer whose `due_ns` has been reached. Periodic timers self-rearm. `wait_on_handle` in `src/kernel/nt/nt_sync.c` dispatches `ObpTimerType` through the same event so `NtWaitForSingleObject(timer)` works. `NtSetTimer` takes 7 params; `Period` (low 32) and `ResumeTimer` (high 32) are packed into `a5` via `NT_SETTIMER_PACK()` until TODO-12 §4 extends the entry to read stack args.

- [x] `NtCreateTimer(TimerHandle, DesiredAccess, ObjectAttributes, TimerType)` → SSDT 0x007E:
  - `TimerType`: `NotificationTimer (0)` = manual-reset, `SynchronizationTimer (1)` = auto-reset
- [x] `NtOpenTimer(TimerHandle, DesiredAccess, ObjectAttributes)` → SSDT 0x007F
- [x] `NtSetTimer(TimerHandle, DueTime, TimerApcRoutine, TimerContext, ResumeTimer, Period, PreviousState)` → SSDT 0x0080:
  - `DueTime`: negative = relative (100ns units), positive = absolute FILETIME
  - `Period`: 0 = one-shot, >0 = periodic (milliseconds)
- [x] `NtCancelTimer(TimerHandle, CurrentState)` → SSDT 0x0081
- [x] `NtQueryTimer(TimerHandle, TimerInformationClass, Buffer, Length, ReturnLength)` → SSDT 0x0082
- [x] `NtSetTimerEx(TimerHandle, TimerSetInformationClass, Buffer, Length)` → SSDT 0x0083
- [x] `NtQuerySystemTime(SystemTime)` → SSDT 0x00F0 (→ XREF TODO-08 §9)
- [x] `NtSetSystemTime(SystemTime, PreviousTime)` → SSDT 0x00F1 (→ XREF TODO-08 §9)
- [x] `NtQueryPerformanceCounter(PerformanceCounter, PerformanceFrequency)` → SSDT 0x00F2 (→ XREF TODO-08 §9)
- [x] `NtQueryTimerResolution(MaximumTime, MinimumTime, CurrentTime)` → SSDT 0x00F3 (→ XREF TODO-08 §8)
- [x] `NtSetTimerResolution(DesiredTime, SetResolution, ActualTime)` → SSDT 0x00F4 (→ XREF TODO-08 §8)
- [ ] `nt_timer_tick` drops `s_armed_lock` before `event_set`, so a concurrent `NtSetTimer` re-arm in the gap lets the stale one-shot signal fire the new arm early. Add a per-arm generation captured before the signal-chain move.
- [ ] `compute_due_ns` treats positive absolute-FILETIME `DueTime` as fire-now; convert against `wall_clock_time_sourced`/KeQuerySystemTime with overflow-safe interval math so future deadlines delay.
  - The "time-subsystem XREF" in `nt_timer.c:224` is over: `wall_clock_time_sourced` ships (`wall_clock.c:340`).
- [ ] `NtSetTimerEx(TimerSetCoalescableTimer)` returns SUCCESS without reading DueTime/Period or calling `nt_timer_arm`, so the timer never fires. Parse the info struct + arm (ignore only the coalescing tolerance).
- [ ] Timer PreviousState/CurrentState/TimerState derive from `active` (armed) not the event signal state, so a fired one-shot / consumed sync timer reports wrong state. Base state on the event signal state.
- [x] `NtQueryTimer` ReturnLength is `uint64_t*` (probes 8 bytes) but the Win ABI is `PULONG` (uint32_t); a 4-byte-ULONG caller can fault or overwrite the adjacent stack slot. Change to `uint32_t*` + 4-byte probe/write.
- [ ] `nt_timer_tick` walks EVERY armed timer per tick under `s_armed_lock` irqsave (O(total armed), not O(expired)) and signals periodic timers under the lock. Add a timing wheel/heap + move periodic signalling to the unlocked phase.
- [ ] `nt_timer_tick` Phase B calls `ObDereferenceObject` from the tick ISR; the final one-shot deref can run `timer_on_delete` -> `kfree` from ISR context (IRQL violation). Queue the final deref to DPC/thread context.
- [x] Commit: `"kernel: nt -- timer control and time query syscalls"`

**Test checkpoint:** `NtCreateTimer` + `NtSetTimer` with relative 100ms due time fires. `NtCancelTimer` cancels before fire returns `STATUS_SUCCESS`. `NtQueryPerformanceCounter` returns monotonically increasing value. `NtQueryTimerResolution` reports correct LAPIC timer resolution.

> **Test runner:** `scripts\debug\kernel\run-ob-tests.bat` (SUITE=ob) | 426 kernel + 16 user tests, 0 failures
> **Notes:**
> - Shipped: 6 timer handlers (create/open/set/cancel/query/setEx) in nt_timer.c wired to SSDT 0x007E-0x0083; two-phase tick, 11 ProbeFor sites; 5 time-query syscalls are TODO-08-owned.
> - Reviewed this pass: probing solid; the timer state machine is under-hardened -- 6 new blockers (rearm race, absolute-FILETIME, SetTimerEx no-op, state-from-signal, ReturnLength ABI, ISR-free IRQL) filed as §18-style items.
> - Scope boundary: 6 new blockers -> §19 items 870-876; flat-list timing-wheel -> TODO-05 §6; ObpLookupHandle UAF -> TODO-05 §2; oa NUL-term -> TODO-31 §14; args 5+ ring-3 -> §3.
> - Test gap: no deterministic fire-via-tick test; NtSetTimerEx + absolute-time + rearm-race + state-of-fired-timer untested.

> **Codex adversarial (2026-04-14):** Fixed `compute_due_ns` integer overflow with saturating 100-ns->ns conversion + saturated `now + rel_ns` add (cap `0x7FFFFFFFFFFFFFFF`); fixed `nt_timer_arm` missed-fire race by moving `event_reset()` BEFORE the armed-list insert (inside `s_armed_lock`) so any post-arm `event_set()` survives until consumed.
> **Verified:** 2026-07-02 | commit `91ce552c` | 11/18 items | build OK | ob 426/426 PASS
> **Notes:** Reopened 2026-11-07, was Deferred: [H] nt_timer_tick drops s_armed_lock before event_set, so a concurrent NtSetTimer re-arm lets the stale one-shot signal fire the new arm early
> **Notes:** Reopened 2026-11-07, was Deferred: [H] compute_due_ns treats positive absolute-FILETIME DueTime as fire-now (immediate signal for future deadlines)
> **Notes:** Reopened 2026-11-07, was Deferred: [H] NtSetTimerEx(TimerSetCoalescableTimer) returns SUCCESS without arming the timer, so it never fires
> **Notes:** Reopened 2026-11-07, was Deferred: [H] nt_timer_tick Phase B calls ObDereferenceObject from the tick ISR; the final one-shot deref can run kfree from ISR context (IRQL violation)
> **Quality reviewed:** 2026-07-02 | Codex 3x (adversarial, consistency, perf) | 0 fixed (OS Comparison row reconciled), 6H+1M deferred, 3 accepted-XREF | scope: kernel-code-quality
> **Accepted:** (1) `UNICODE_STRING.Buffer` in `oa_probe_ascii_name` is returned as a raw pointer and consumed via `snprintf("%s", name)` in `ObCreateTimerEx`/`ObOpenTimer`, risking an overread if the buffer has no NUL within probed bytes (same codebase-wide pattern as `nt_section.c`/`nt_namespace.c`) -> XREF: 02-kernel-core/TODO-31 §14 (item: "UTF-16 decode for `UNICODE_STRING` inputs (kernel-wide)" at line 246 -- retrofit list explicitly names `nt_timer.c::oa_probe_ascii_name` and the ASCII path construction in `ObCreateTimerEx`/`ObOpenTimer`). (2) Initial `ObpLookupHandle` UAF race in `nt_timer.c::resolve_timer_handle` (body could be freed by concurrent `NtClose` on another thread of the same task between lookup and use) -> XREF: 02-kernel-core/TODO-05 §2 (item: "Add `ObpReferenceObjectByHandle(...)` primitive" at line 112 -- retrofit list now explicitly names `nt_timer.c` and enumerates the four consumer handlers). (3) Flat armed-list linear scan per tick (tens of timers OK today, O(N * ticks) at scale) -> XREF: 02-kernel-core/TODO-05 §6 (item: "Replace the flat NT timer armed list with an ordered structure (min-heap or timing wheel)" -- names `nt_timer.c::s_armed_head`, suggests min-heap or timing wheel, requires 1024-timer stress test).

---

## 20. Legacy LPC Port Syscalls

> [!NOTE]
> Legacy LPC (NT 3.x-5.x) syscall surface. Reserves SSDT indices 0x0100-0x010E (15 slots) and wires NT-compatible signatures so user-mode callers get `STATUS_NOT_IMPLEMENTED` (rather than an empty SSDT slot) until the LPC engine lands. All 15 handlers are deliberate stubs (`LPC_STUB_BODY`); the functional retrofit is TODO-09 §7 (item "Retrofit the 15 LPC SSDT stubs"). Full port infrastructure -- `ALPC_PORT` object, message queue, connection state machine, send/receive engine -- is implemented in `02-kernel-core/TODO-24-alpc-message-ports.md`. Modern ALPC (Vista+) syscalls split to §31. LPC and ALPC share the same underlying kernel object type (`ObpAlpcPortType`); LPC is a thin compatibility adapter over ALPC in Windows and will be the same here.

- [x] `NtCreatePort(PortHandle, ObjectAttributes, MaxConnectionInfoLength, MaxMessageLength, MaxPoolUsage)` → SSDT 0x0100
- [x] `NtCreateWaitablePort(...)` → SSDT 0x0101
- [x] `NtConnectPort(PortHandle, PortName, SecurityQos, ClientView, ServerView, MaxMessageLength, ConnectionInformation, ConnectionInformationLength)` → SSDT 0x0102
- [x] `NtSecureConnectPort(...)` → SSDT 0x0103: with SID validation
- [x] `NtAcceptConnectPort(PortHandle, PortContext, ConnectionRequest, AcceptConnection, ServerView, ClientView)` → SSDT 0x0104
- [x] `NtCompleteConnectPort(PortHandle)` → SSDT 0x0105
- [x] `NtListenPort(PortHandle, ConnectionRequest)` → SSDT 0x0106
- [x] `NtReplyPort(PortHandle, ReplyMessage)` → SSDT 0x0107
- [x] `NtReplyWaitReceivePort(PortHandle, PortContext, ReplyMessage, ReceiveMessage)` → SSDT 0x0108
- [x] `NtReplyWaitReceivePortEx(PortHandle, PortContext, ReplyMessage, ReceiveMessage, Timeout)` → SSDT 0x0109
- [x] `NtRequestPort(PortHandle, RequestMessage)` → SSDT 0x010A
- [x] `NtRequestWaitReplyPort(PortHandle, RequestMessage, ReplyMessage)` → SSDT 0x010B
- [x] `NtImpersonateClientOfPort(PortHandle, Message)` → SSDT 0x010C
- [x] `NtReadRequestData(PortHandle, Message, DataEntryIndex, Buffer, BufferSize, BytesRead)` → SSDT 0x010D
- [x] `NtWriteRequestData(PortHandle, Message, DataEntryIndex, Buffer, BufferSize, BytesWritten)` → SSDT 0x010E
- [x] Commit: `"kernel: nt -- legacy LPC port syscalls wired to SSDT"`

**Test checkpoint:** All 15 LPC SSDT slots resolve to the registered handler (not the default `ssdt_stub_not_implemented`). Each handler returns `STATUS_NOT_IMPLEMENTED` until TODO-24 §8 LPC engine lands; functional round-trip (`NtCreatePort` + `NtConnectPort` + `NtRequestWaitReplyPort`) is exercised by TODO-24 §8 tests and TODO-24 §8-§9 tests.

> **Test runner:** `scripts\debug\kernel\run-ob-tests.bat` (SUITE=ob) | 426 kernel + 16 user tests, 0 failures
> **Notes:**
> - Shipped: 15 legacy LPC SSDT stubs (0x0100-0x010E) in nt_lpc.c via LPC_STUB_BODY (returns STATUS_NOT_IMPLEMENTED); registration is bounds-checked + boot-fatal.
> - Reviewed this pass: all 15 are honest deferred stubs (adversarial found no exploitable surface, perf approved); the engine retrofit is a concrete owner item enumerating every slot.
> - Scope boundary: the whole LPC engine (port objects, connection state machine, request/reply, SeAccessCheck, impersonation, Read/WriteRequestData) -> TODO-09 §7; IO + Master Table rows are [/] (stub-wired, not functional).
> - Test gap: none for stubs -- test_nt_lpc_pending_features (TEST_PENDING) asserts all 15 return NOT_IMPLEMENTED. Metadata follow-up: TODO-A owner cells + service_numbers next-avail still name stale T17.

> **Verified:** 2026-07-02 | commit `645afa47` | 15/15 items | build OK | ob 426/426 PASS (stub-wired)
> **Deferred:** [M] all 15 LPC syscalls are deliberate stubs (STATUS_NOT_IMPLEMENTED); the whole port/message engine + SeAccessCheck/impersonation is deferred -> XREF: 03-memory-concurrency/TODO-09 §7 (item: "Retrofit the 15 LPC SSDT stubs in `src/kernel/nt/nt_lpc.c`" at line 186)
> **Quality reviewed:** 2026-07-02 | Codex 3x (adversarial, consistency, perf) | 0 fixed (note range + IO/status + owner XREF reconciled), 1M deferred | scope: kernel-code-quality

---

## 21. Exception and Debug Syscalls

> [!NOTE]
> Exception dispatch implemented in TODO-23-exception-dispatch-seh.md §5. Debug infrastructure in TODO-29-kernel-debugger-kd-protocol.md §13. This section reserves SSDT indices and defines the NT-compatible signatures.

- [/] `NtRaiseException(ExceptionRecord, ContextRecord, FirstChance)` → SSDT 0x0130 (→ XREF TODO-23 §5):
  - Owner: `02-kernel-core/TODO-23` s5, parked there on the per-CPU current-thread cursor (`03-memory-concurrency/TODO-07` s3).
  - Delivers exception to the structured exception handler chain
- [/] `NtContinue(ContextRecord, RaiseAlert)` → SSDT 0x0131 (→ XREF TODO-23 §5):
  - Owner: `02-kernel-core/TODO-23` s5, parked there on the per-CPU current-thread cursor (`03-memory-concurrency/TODO-07` s3).
  - Resume execution from exception with modified context
- [/] `NtCreateDebugObject(DebugObjectHandle, DesiredAccess, ObjectAttributes, Flags)` → SSDT 0x0135
  - Owner: `02-kernel-core/TODO-29` s14, section open.
- [/] `NtDebugActiveProcess(ProcessHandle, DebugObjectHandle)` → SSDT 0x0132:
  - Owner: `02-kernel-core/TODO-29` s14, section open.
  - Attach debug object to process; all exceptions route to debugger first
- [/] `NtRemoveProcessDebug(ProcessHandle, DebugObjectHandle)` → SSDT 0x0134:
  - Owner: `02-kernel-core/TODO-29` s14, section open.
  - Detach debugger from process
- [/] `NtWaitForDebugEvent(DebugObjectHandle, Alertable, Timeout, WaitStateChange)` → SSDT 0x0136:
  - Owner: `02-kernel-core/TODO-29` s14, section open.
  - Wait for next debug event (breakpoint, exception, thread create/exit, process exit, module load)
- [/] `NtDebugContinue(DebugObjectHandle, ClientId, ContinueStatus)` → SSDT 0x0133:
  - Owner: `02-kernel-core/TODO-29` s14, section open.
  - Continue after debug event with `DBG_CONTINUE` or `DBG_EXCEPTION_NOT_HANDLED`
- [/] `NtSetInformationDebugObject(DebugObjectHandle, DebugObjectInformationClass, Buffer, Length, ReturnLength)` → SSDT 0x0137
  - Owner: `02-kernel-core/TODO-29` s14, section open.
- [/] Commit: `"kernel: nt -- exception and debug syscalls"` Waits on: the items above.

**Test checkpoint:** `NtRaiseException` with `STATUS_BREAKPOINT` reaches SEH handler. `NtCreateDebugObject` + `NtDebugActiveProcess` on a child process captures breakpoint events via `NtWaitForDebugEvent`. `NtDebugContinue(DBG_CONTINUE)` resumes the debuggee.

> **Test runner:** N/A (reservation-only section -- no handler code) | validation: owner sections TODO-23 §5 + TODO-29 §13 carry the functional tests

> **Notes:**
> - Reservation-only section: reserves SSDT indices 0x0130-0x0137 and pins the NT-compatible signatures; no handler code lands here by design (see section NOTE callout).
> - Indices reserved in `include/kernel/nt/service_numbers.h:279-286` (`SSDT_NtRaiseException` through `SSDT_NtSetInformationDebugObject`).
> - Exception delivery (`NtRaiseException`/`NtContinue`) is owned by TODO-23 §5; the six debug-object syscalls are owned by TODO-29 §13.
> - Scope boundary: functional handlers, registration, and unit tests belong to the two owner sections, not here.
> **Deferred:** [M] `NtRaiseException`/`NtContinue` handlers unimplemented; §21 reserves the SSDT slots + signatures only -> XREF: 02-kernel-core/TODO-23-exception-dispatch-seh.md §5 (items: "`NtRaiseException` SSDT entry -- calls `ki_dispatch_exception()`" at line 213, "`NtContinue` SSDT entry -- restore CONTEXT, resume user-mode" at line 214)
> **Deferred:** [M] Six debug-object syscalls unimplemented (NtCreateDebugObject/NtDebugActiveProcess/NtRemoveProcessDebug/NtWaitForDebugEvent/NtDebugContinue/NtSetInformationDebugObject) -> XREF: 02-kernel-core/TODO-29-kernel-debugger-kd-protocol.md §14 (items: "`NtCreateDebugObject`" through "`NtSetInformationDebugObject`")

---

## 22. Power and System Control

> [!NOTE]
> Power management implementation in TODO-26-power-management.md. This section provides the SSDT wiring for power and system control syscalls.

- [/] `NtShutdownSystem(Action)` → SSDT 0x00D7:
  - Reboot and PowerOff ship with the privilege gate (`nt_syscall.c:1572`). `ShutdownNoReboot (0)` still returns `STATUS_INVALID_PARAMETER`. Owner: `02-kernel-core/TODO-26` s20.
  - `ShutdownNoReboot (0)`, `ShutdownReboot (1)`, `ShutdownPowerOff (2)`
  - Requires `SeShutdownPrivilege`
- [/] `NtSetSystemPowerState(SystemAction, LightestSystemState, Flags)` → SSDT 0x0140:
  - Owner: `02-kernel-core/TODO-26` s20, section open.
  - `SystemAction`: `PowerActionSleep`, `PowerActionHibernate`, `PowerActionShutdown`
  - Routes through ACPI power management (→ XREF TODO-26)
- [/] `NtInitiatePowerAction(SystemAction, LightestSystemState, Flags, Asynchronous)` → SSDT 0x0141
  - Owner: `02-kernel-core/TODO-26` s20, section open.
- [/] `NtPowerInformation(InformationLevel, InputBuffer, InputBufferLength, OutputBuffer, OutputBufferLength)` → SSDT 0x0142:
  - Owner: `02-kernel-core/TODO-26` s20, section open.
  - `SystemBatteryState (5)`: battery level, AC power
  - `ProcessorInformation (11)`: frequency, max frequency
  - `SystemPowerCapabilities (4)`: S-state support, lid switch
- [/] `NtGetDevicePowerState(Device, State)` → SSDT 0x0143
  - Owner: `02-kernel-core/TODO-26` s20, section open.
- [/] `NtSetThreadExecutionState(NewFlags, PreviousFlags)` → SSDT 0x0144:
  - Owner: `02-kernel-core/TODO-26` s20, section open.
  - `ES_SYSTEM_REQUIRED`, `ES_DISPLAY_REQUIRED`, `ES_CONTINUOUS`
  - Prevents sleep/screen-off while active
- [/] Commit: `"kernel: nt -- power and system control syscalls"` Waits on: the items above.

**Test checkpoint:** `NtShutdownSystem(ShutdownReboot)` triggers ACPI reset. `NtPowerInformation(SystemPowerCapabilities)` returns valid S-state support mask. `NtSetThreadExecutionState` prevents idle sleep during long operation.

> **Test runner:** N/A (SSDT-wiring section gated on TODO-26) | validation: `NtShutdownSystem` reboot path verified via serial log; remaining surface tested by TODO-26 §20

> **Notes:**
> - SSDT-wiring section: the ACPI power subsystem (S-state transitions, battery/thermal state, device D-states, idle governor) is owned by TODO-26; this section only wires the NtXxx entry points once that infrastructure lands.
> - Self-contained piece already shipped: `NtShutdownSystem` (SSDT 0x00D7) is implemented + registered in `src/kernel/nt/nt_syscall.c:1188` (reboot/power-off via SYS_REBOOT/SYS_SHUTDOWN).
> - Remaining 6 syscalls (NtSetSystemPowerState/NtInitiatePowerAction/NtPowerInformation/NtGetDevicePowerState/NtSetThreadExecutionState/NtRequestWakeupLatency) all route through `pm_*` helpers + ACPI S-state code that does not exist yet.
> - Scope boundary: the power handlers, their `pm_*` backends, and unit tests belong to TODO-26 §20, not here.
> **Deferred:** [M] Six power-management syscalls unimplemented; the ACPI S-state/battery/device-power backend they call is owned elsewhere (`NtShutdownSystem` ships Reboot and PowerOff; `ShutdownNoReboot` is the same owner) -> XREF: 02-kernel-core/TODO-26-power-management.md §20 (items: "`NtSetSystemPowerState`" through "`NtRequestWakeupLatency`")

---

## 23. Atom, Locale, and Miscellaneous Syscalls
Catch-all for global atom table, locale management, environment variables, and display/error APIs.

- [x] `NtAddAtom` → SSDT 0x00DF: `nt_atom_add` in `nt_misc.c`; refcounted global string atom, ID from 0xC000; integer atoms (name ptr < 0xC000) pass through
- [x] `NtFindAtom` → SSDT 0x00E0: `nt_atom_find`; case-insensitive lookup, no refcount change; `STATUS_OBJECT_NAME_NOT_FOUND` when absent
- [x] `NtDeleteAtom` → SSDT 0x00E1: `nt_atom_delete`; decrements refcount, frees slot at zero; no-op success for integer atoms
- [x] `NtQueryInformationAtom` → SSDT 0x00E2: `AtomBasicInformation` fills `ATOM_BASIC_INFORMATION` (usage/flags/name) with `ReturnLength` + `STATUS_BUFFER_TOO_SMALL`
- [x] `NtQueryDefaultLocale(UserProfile, DefaultLocaleId)` → SSDT 0x00DA: returns global LCID (`UserProfile` ignored -- no per-user hive yet)
- [x] `NtSetDefaultLocale(UserProfile, DefaultLocaleId)` → SSDT 0x00DB: fails closed with `STATUS_PRIVILEGE_NOT_HELD` (machine-wide locale write is privileged; per-user hive owned by TODO-13 §6)
- [x] `NtQueryDefaultUILanguage(DefaultUILanguageId)` → SSDT 0x00DC: returns global UI LANGID
- [x] `NtSetDefaultUILanguage(DefaultUILanguageId)` → SSDT 0x00DD: fails closed with `STATUS_PRIVILEGE_NOT_HELD` (same privilege gate)
- [x] `NtQueryInstallUILanguage(InstallUILanguageId)` → SSDT 0x00DE: returns immutable install LANGID (0x0409)
- [x] `NtQuerySystemEnvironmentValue(VariableName, VariableValue, ValueLength, ReturnLength)` → SSDT 0x00D2: UEFI runtime variable access
- [x] `NtSetSystemEnvironmentValue(VariableName, VariableValue)` → SSDT 0x00D3
- [x] `NtDisplayString(String)` → SSDT 0x00D8: TCB-gated (`ASSERT_KERNEL_CALLER`); kernel callers marshal PUNICODE_STRING, UTF-16→ASCII to `klog`; user-mode → `STATUS_PRIVILEGE_NOT_HELD`
- [x] `NtRaiseHardError(...)` → SSDT 0x00D9: `OptionShutdownSystem` → `STATUS_PRIVILEGE_NOT_HELD`; kernel-mode callers log, user-mode returns `ResponseNotHandled` without touching the shared log
- [x] Commit: `"kernel: nt -- atom table, locale, environment, misc syscalls"`

**Test checkpoint:** `NtAddAtom("TestAtom")` returns atom ID > 0. `NtFindAtom("TestAtom")` returns same ID. `NtDeleteAtom` removes it; subsequent `NtFindAtom` returns `STATUS_OBJECT_NAME_NOT_FOUND`. `NtQueryDefaultLocale` returns valid LCID.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 9 suites, 0 failures

> **Notes:**
> - Shipped `src/kernel/nt/nt_misc.c` + `include/kernel/nt/nt_misc.h`: global atom table (refcounted, 512-slot, IDs 0xC000+) plus locale/UI-language storage, `NtDisplayString`, and `NtRaiseHardError`; 11 SSDT handlers at 0x00D8-0x00E2.
> - Registered via `nt_misc_register_ssdt()` in `boot_desktop.c`; all user pointers go through `ProbeFor{Read,Write}IfUser` + `copy_{from,to}_user`; integer atoms (name ptr < 0xC000) never dereferenced.
> - Atom/locale logic is exposed as pure `nt_atom_*`/`nt_locale_*` helpers so `test_nt_misc.c` (TEST_CAT_ABI, 9 suites) exercises it without the syscall path.
> - Setters/privileged ops fail closed: locale setters + NtDisplayString + NtRaiseHardError shutdown return `STATUS_PRIVILEGE_NOT_HELD` for unprivileged callers.
> - Scope boundary: full Unicode case-folding, per-user locale hives, the production hash-indexed atom table, copy_*_user fault-recovery, and >4-arg (a5/a6) stack marshalling are owned elsewhere (see Accepted stamps).
> **Verified:** 2026-07-03 | commit `ce9d7387` | 14/14 items | build OK | tests 974 kernel + 16 user PASS
> **Accepted:** [M] copy_*_user is not fault-recoverable (ProbeFor* validates range not page-presence; an in-range-unmapped user page faults in kernel) -> XREF: 03-memory-concurrency/TODO-02-memory-security.md §4 (item: "Audit all syscall handlers: replace raw user-pointer dereference with `copy_from_user()` / `copy_to_user()`" at line 126 -- nt_misc.c added to retrofit list)
> **Accepted:** [M] NtRaiseHardError Response/OptionShutdownSystem + NtQueryInformationAtom ReturnLength need >4-arg stack marshalling (entry path drops a5/a6) -> XREF: 02-kernel-core/TODO-12 §3 (item: "Extend INT 0x2E + SYSCALL entry to read stack arguments 5-6+" at line 248)
> **Accepted:** [M] atom lookup holds the irqsave `s_atom_lock` across an O(512x255) name scan (unprivileged full-table miss -> ~130us IRQ-disabled) -> XREF: 02-kernel-core/TODO-13-atom-nls-locale-subsystem.md §3 (item: "Bound the locked atom lookup ... add a per-slot case-folded hash / bucket index or a thread-context mutex")
> **Quality reviewed:** 2026-07-03 | Codex 16x (design, adversarial, re-adversarial, consistency, perf, test-coverage) | 3H+10M fixed, 3M accepted-XREF | scope: kernel-code-quality

---

## 24. Syscall Audit and Tracing Hook

**Release:** later

> [!IMPORTANT]
> **Impossible OS exclusive feature.** Windows uses ETW (heavyweight, complex configuration). Linux uses seccomp-bpf (complex BPF programs) or strace (ptrace overhead). Impossible OS provides a first-class kernel API for syscall-level auditing with minimal overhead.

- [/] `NtRegisterSyscallAuditHook` → SSDT 0x0150: shipped as kernel C API `nt_audit_register` (`AUDIT_PRE`/`POST`/`BOTH`); raw-function-pointer SSDT syscall NOT exposed (unsafe pre-SMP-closed previous-mode) -> deferred to §29
  - `AuditRoutine(ServiceNumber, Args, Context, Phase, Status)` -- kernel context; a PRE routine returning non-`STATUS_SUCCESS` blocks the syscall
- [/] `NtUnregisterSyscallAuditHook` → SSDT 0x0151: shipped as kernel C API `nt_audit_unregister` (non-blocking try-semantics: `STATUS_UNSUCCESSFUL` while a dispatch is in flight, else clears the slot); SSDT exposure deferred to §29
- [x] `NtQuerySyscallAuditState(Buffer, Length, ReturnLength)` → SSDT 0x0152: `SYSCALL_AUDIT_STATE` (active count, per-hook handle/flags/invocations, denied); probe+copy + `ReturnLength`/`BUFFER_TOO_SMALL`; kernel-mode only (`ASSERT_KERNEL_CALLER`)
- [x] SSDT dispatcher integration: `ssdt_dispatch` runs one `nt_audit_begin`/`nt_audit_end` session (PRE before + POST after the handler); a non-`STATUS_SUCCESS` PRE blocks the handler; audited path out-of-line so the no-hook path is zero-cost
  - Fast path: relaxed atomic `nt_audit_hook_count()==0` -> zero overhead; hooks snapshot under `s_audit_lock` + `in_flight` refcount, invoked outside the lock; per-thread `in_audit` guard breaks recursion
- [x] Gate the syscall-path `transition_ring_record()` behind `g_transition_ring_active`: `cmp/jz` in `syscall_entry.asm` (both sites), default off; IDT/fault records stay on (panic forensics); `transition_ring_set_enabled()` toggles it. (§2 perf)
- [x] Registration is kernel-mode only (raw function-pointer `AuditRoutine` is untrusted from ring-3); ring-3-safe `SeAuditPrivilege` gating owned by §29 (no `SeSinglePrivilegeCheck` yet)
- [ ] Perf: hoist the `g_transition_ring_active` `cmp/jz` in `syscall_entry.asm` before the register save blocks so the off path skips the 4 push/pop pairs, not just the record.
- [ ] Perf: make the active audit dispatch read-mostly (RCU/seqlock snapshot + per-CPU padded `in_flight`) so an always-on hook does not serialize every syscall on the global `s_audit_lock`.
- [x] Commit: `"kernel: nt -- syscall audit and tracing hook (SSDT pre/post)"`

**Test checkpoint:** Register pre-call audit hook; every syscall logs service number to ring buffer. Register post-call hook; verify NTSTATUS is captured. Pre-call hook returning `STATUS_ACCESS_DENIED` blocks the syscall. Unregister hook; verify zero overhead (no measurable latency increase).

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 8 suites, 0 failures

> **Notes:**
> - Shipped `src/kernel/nt/nt_audit.c` + `include/kernel/nt/nt_audit.h`: 8-slot hook pool + begin/end session dispatch. Only `NtQuerySyscallAuditState` (0x0152, kernel-only) is SSDT-exposed; register/unregister are kernel C APIs.
> - Hot path: `ssdt_dispatch` reads `nt_audit_hook_count()` (relaxed atomic), zero cost when none registered; hooks are snapshotted under `s_audit_lock` (with a per-hook `in_flight` refcount) and invoked OUTSIDE it (so a hook may yield/block); a per-thread `thread->in_audit` guard breaks recursion; `nt_audit_unregister` refuses (`STATUS_UNSUCCESSFUL`) while `in_flight != 0`, else frees the slot -- context safe with no wait/wake primitive needed.
> - Syscall-path `transition_ring_record()` gated behind `g_transition_ring_active` (`cmp/jz` in `syscall_entry.asm`, default off); IDT/fault transition records stay on for panic forensics.
> - Security: registration takes a raw kernel function pointer, so it is NOT a ring-3 syscall (would be kernel-code execution if the non-SMP-closed previous-mode gate were raced); the kernel C API is the only registration path.
> - Scope boundary: covers the SSDT surface (SYSCALL + INT 0x2E), NOT legacy INT 0x80; ring-3-safe registration via a validated descriptor + `SeAuditPrivilege` is owned by §29.
> **Verified:** 2026-07-03 | commit `8537a1b8` | 4/8 items | build OK | tests 1008 kernel + 16 user PASS
> **Accepted:** [M] the `NtQuerySyscallAuditState` copy-out is not fault-recoverable (in-range unmapped user page faults in kernel) -> XREF: 03-memory-concurrency/TODO-02-memory-security.md §4 (item: "Audit all syscall handlers: replace raw user-pointer dereference with `copy_from_user()` / `copy_to_user()`" at line 132)
> **Notes:** Reopened 2026-11-07, was Deferred: [M] perf: syscall-entry off-path still does push/pop pairs, and an always-on hook serializes syscalls on the global `s_audit_lock`
> **Quality reviewed:** 2026-07-03 | Codex 24x (design, adversarial, re-adversarial, consistency, perf, test-coverage) | 1Crit+5H+9M fixed, 1M accepted-XREF, 2M deferred | scope: kernel-code-quality

---

## 25. Per-Process Syscall Filtering

> [!NOTE]
> → XREF: `TODO-21-process-model-extensions.md §12` -- scope overlap: TODO-21 §12 adds pledge/unveil-style category-based restriction (`NtPledge`/`NtUnveil`). This section adds per-index bitmap filtering. Both run in the SSDT dispatcher; bitmap filter runs FIRST (per-index), then pledge category check. Both must pass for the syscall to proceed.

Per-process syscall restrictions allow a process to lock down which system services its children (or itself) can invoke. Windows has `PROCESS_MITIGATION_SYSTEM_CALL_DISABLE_POLICY` (DisallowWin32kSystemCalls, DisallowFsctlSystemCalls) stored in EPROCESS MitigationFlags. Linux has seccomp-bpf with per-process BPF programs and constant-action bitmap caching. Impossible OS provides a first-class bitmap-based filter with optional BPF programs for argument inspection.

- [x] `SYSCALL_FILTER` in `include/kernel/nt/syscall_filter.h`: `allow_main[16]` + `allow_shadow[16]` allow bitmaps (1=allowed; sized on `SSDT_MAIN_MAX`/`SSDT_SHADOW_MAX`), `flags` INHERIT=1/LOCKED=2/AUDIT=4, `retired_prev` retire chain.
- [x] `struct task` gains `syscall_filter` (NULL=allow-all) + `syscall_filter_counted`; published/read via `__atomic` release/acquire, explicit NULL-reset at every create site (reused slot must not inherit a stale ptr).
- [x] `ProcessSystemCallFilterPolicy` (=41) on `NtSetInformationProcess`, restricted to self (probe+`copy_from_user`): `DisallowWin32kSystemCalls` / `DisallowFsctlSystemCalls` (0x001A) / `CustomBitmap`; LOCKED = subset-only tighten + frozen flags.
- [x] `ssdt_dispatch` filter check runs before the audit session + handler, gated by `syscall_filter_active()` (zero cost when no filter exists); blocked index returns `STATUS_ACCESS_DENIED`; KernelMode (Zw) callers bypass.
- [x] Inheritance: `NtCreateProcess` fail-closed pre-clone when `SYSCALL_FILTER_INHERIT` set; `task_fork` inherits unconditionally (seccomp) and fails closed on clone alloc-failure. (`NtCreateUserProcess` still a stub.)
- [x] Audit mode `SYSCALL_FILTER_AUDIT=4`: `syscall_filter_check` klogs the would-block and allows instead of denying.
- [x] Lifetime: immutable snapshots freed only at `task_cleanup` (reap barrier); count contribution dropped at every `TASK_DEAD` site via `syscall_filter_task_dead`; `syscall_filter_counted` single-decrement; generation cap 64.
- [x] Commit: `"kernel: nt -- per-process syscall filter bitmap (seccomp/SystemCallDisable parity)"`

**Test checkpoint:** A process filters itself (`CustomBitmap` clearing a service index); its own blocked syscall returns `STATUS_ACCESS_DENIED`, other syscalls still work. `DisallowWin32kSystemCalls` blocks shadow SSDT calls. Inheritance: a child created with `SYSCALL_FILTER_INHERIT` (or forked) inherits the filter; grandchild also blocked. Locked filter cannot be relaxed (`STATUS_ACCESS_DENIED`). Audit mode logs but does not block. A filter-policy install targeting a non-self process returns `STATUS_ACCESS_DENIED`.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | 8 sfilter suites, 0 failures

> **Notes:**
> - Shipped `include/kernel/nt/syscall_filter.h` + `src/kernel/nt/syscall_filter.c`: per-process SSDT allow-bitmap (main+shadow), immutable snapshots published via `__atomic` release/acquire, gated system-wide by `g_syscall_filter_count`.
> - Dispatch: `ssdt_dispatch` runs the bitmap check before the audit session; no-filter is one ACQUIRE load + branch; KernelMode (Zw) callers bypass; blocked -> ACCESS_DENIED (audit mode logs + allows).
> - Install is self-only via `NtSetInformationProcess(ProcessSystemCallFilterPolicy=41)` (probe+copy); LOCKED = subset-only tighten + frozen flags; inheritance fail-closed pre-clone (NtCreateProcess opt-in, fork unconditional).
> - Lifetime: retire chain freed only at the `task_cleanup` reap barrier; count contribution dropped at every TASK_DEAD site (`syscall_filter_task_dead`); `syscall_filter_counted` single-decrement; generation cap 64.
> - Scope boundary: enforcement is not yet SMP-closed (KernelMode bypass + snapshot free rely on the global current-cursor); full SMP hardening + cross-process install are accepted-XREF below.
> **Verified:** 2026-07-03 | commit `269eccd9` | 8/8 items | build OK | tests 13686 kernel + 16 user PASS
> **Accepted:** [H] KernelMode bypass + filtered-task resolution read the global current-thread cursor (not SMP-closed); on real SMP a filtered user syscall could be misclassified as KernelMode -> XREF: 03-memory-concurrency/TODO-07-smp-phase2.md §3 (item: "Per-CPU current-thread cursor: `thread_current()` resolves from `g_rq[this_cpu()]` ... closes the cross-CPU probe-gating half of 02-kernel-core/TODO-12 §12 (`ssdt_previous_mode`)" at line 116)
> **Accepted:** [H] snapshot free at the reap barrier has no cross-CPU reader grace period; safe on the single-cursor scheduler, a sibling reader on another CPU could race the free once per-CPU run queues land -> XREF: 03-memory-concurrency/TODO-07-smp-phase2.md §6 (item: "`call_rcu(cb)` defers callbacks to a per-CPU list drained after each quiescent state" at line 171)
> **Accepted:** [M] cross-process filter install (beyond self) needs real OB process objects + granted-access rights; restricted to self meanwhile -> XREF: 02-kernel-core/TODO-12 §7 (item: "[Critical] NtCreateProcess/NtOpenProcess/NtOpenThread return raw PID/TID/task-struct, not OB PROCESS/THREAD objects" at line 434)
> **Accepted:** [H] `NtCreateProcess` leaks the unstarted child task if `ObpAllocateHandle` fails after `task_create` (the inherited filter clone is freed, but the child TCB is not); the child is inert (no returned handle, never scheduled/exec'd) so it is not an unfiltered-runnable escape -> XREF: 02-kernel-core/TODO-05-object-manager.md (item: "Atomic CreateProcess teardown on failure ... add a `task_destroy(pid)` for unstarted tasks, then make inheritance all-or-fail with teardown" at line 359)
> **Accepted:** [M] the active-count drop at `TASK_DEAD` precedes a proven all-threads-off-CPU quiescence; correct on the single-cursor scheduler (a DEAD task's threads never run), but on real SMP a still-running sibling could see the count reach zero -> XREF: 03-memory-concurrency/TODO-07-smp-phase2.md §3 (item: "Per-CPU current-thread cursor ... proven-off-CPU-on-all-CPUs reap barrier" at line 116)
> **Accepted:** [M] the audit-mode log throttle bumps one global `s_audit_log_seq` atomic on the blocked-audit branch; uncontended on the single-cursor scheduler but a shared cacheline under real per-CPU run queues (a multi-core audited loop would bounce it) -> XREF: 03-memory-concurrency/TODO-07-smp-phase2.md §3 (per-CPU state; replace the global audit sample counter with a per-CPU cacheline-isolated one at line 116)
> **Accepted:** [H] the `ProcessSystemCallFilterPolicy` copy of the policy buffer via `copy_from_user` is not fault-recoverable: an unmapped but in-range, aligned user pointer faults in the kernel instead of returning `STATUS_ACCESS_VIOLATION` (systemic usercopy gap, identical to the §24 audit copy-out; affects every NT handler that copies user memory) -> XREF: 03-memory-concurrency/TODO-02-memory-security.md §4 (item: "Audit all syscall handlers: replace raw user-pointer dereference with `copy_from_user()` / `copy_to_user()`" at line 132)
> **Accepted:** [H] `NtCreateProcess` attaches the inherited filter after `task_create` publishes the child (TASK_READY + num_tasks++); non-exploitable today (the child has no entry point and cannot issue a syscall until the parent exec's it, which is after the attach, and NtCreateProcess is atomic under IF=0 on the single-cursor scheduler), but attach-before-publish needs a create-suspended/unpublished task path -> XREF: 02-kernel-core/TODO-05-object-manager.md (item: "Atomic CreateProcess teardown on failure ... a create-suspended/unpublished task path" at line 359)
> **Accepted:** [M] the count gate (`g_syscall_filter_count`) and the filter pointer are two separate atomics, so a lockless reader could observe count==0 while the pointer is already published (miss a just-installed filter for one in-flight syscall); serialized on the single-cursor scheduler, an SMP window -> XREF: 03-memory-concurrency/TODO-07-smp-phase2.md §3 (per-CPU current-thread cursor / read-side ordering at line 116)
> **Accepted:** [M] once any task is filtered, every SSDT dispatch (even for an unfiltered current task) pays `task_current()` + acquire-load + the out-of-line check; bounded and only while a filter is alive, but not proportional to filtered tasks -> XREF: 03-memory-concurrency/TODO-07-smp-phase2.md §3 (cache the current task/filter in per-CPU syscall-entry state at line 116)
> **Quality reviewed:** 2026-07-03 | Codex 17x (design, adversarial x4, consistency x4, perf x4, re-adversarial x4) + kernel-quality-auditor | 3H+3M+2L fixed, 10 accepted-XREF | scope: kernel-code-quality

---

## 26. Kernel-to-User Mode Callback Dispatch
Windows NT allows the kernel to call user-mode functions (window procedures, clipboard callbacks, hooks) via `KeUserModeCallback`. The kernel pushes a callback frame, returns to user mode at `KiUserCallbackDispatcher` in ntdll, which indexes the `PEB.KernelCallbackTable` array and calls the registered function. The user-mode function then calls `NtCallbackReturn` (SSDT 0x0300) to return the result to the kernel. This mechanism is critical for Win32k -- every `DispatchMessage` / `SendMessage` uses it.

- [/] Add `PEB.KernelCallbackTable` field at offset 0x058 (Windows x64 layout) -- pointer to an array of callback function pointers, populated by ntdll/user32 init
  - Blocked: no ntdll runtime, no `KiCallUserMode` primitive and no Win32k caller. Owners: `12-user-platform-sdk/TODO-04` s1 (item: "Kernel-callback user side") and `08-graphics-ui/TODO-15` s7.
- [/] Implement `KeUserModeCallback(ApiNumber, InputBuffer, InputLength, OutputBuffer, OutputLength)` in `src/kernel/nt/callback.c`:
  - Blocked: no ntdll runtime, no `KiCallUserMode` primitive and no Win32k caller. Owners: `12-user-platform-sdk/TODO-04` s1 (item: "Kernel-callback user side") and `08-graphics-ui/TODO-15` s7.
  - Save current kernel stack frame (RSP, RBP, return address) in a per-thread callback stack
  - Build a user-mode trap frame pointing to `KiUserCallbackDispatcher` in ntdll
  - Pass `ApiNumber`, `InputBuffer`, `InputLength` on the user stack
  - Return to user mode via `sysret` or `iretq`
  - Block until user mode calls `NtCallbackReturn`
- [/] Wire `NtCallbackReturn` (SSDT 0x0300, currently in §23 catch-all):
  - Blocked: no ntdll runtime, no `KiCallUserMode` primitive and no Win32k caller. Owners: `12-user-platform-sdk/TODO-04` s1 (item: "Kernel-callback user side") and `08-graphics-ui/TODO-15` s7.
  - Copy `OutputBuffer` / `OutputLength` / `Status` back to the kernel-side `KeUserModeCallback` caller
  - Restore kernel stack frame from the callback stack
  - Resume kernel execution at the point after `KeUserModeCallback` returned
- [/] Per-thread callback depth counter: limit to `CALLBACK_MAX_DEPTH = 64` to prevent stack exhaustion
  - Blocked: no ntdll runtime, no `KiCallUserMode` primitive and no Win32k caller. Owners: `12-user-platform-sdk/TODO-04` s1 (item: "Kernel-callback user side") and `08-graphics-ui/TODO-15` s7.
- [/] Re-entrant syscalls: user-mode callback code can itself call syscalls; the SSDT dispatcher must handle nested kernel entry correctly
  - Blocked: no ntdll runtime, no `KiCallUserMode` primitive and no Win32k caller. Owners: `12-user-platform-sdk/TODO-04` s1 (item: "Kernel-callback user side") and `08-graphics-ui/TODO-15` s7.
- [/] Add `KiUserCallbackDispatcher` export address to ntdll (→ XREF: 12-user-platform-sdk/TODO-04-ntdll-user-runtime.md)
  - Blocked: no ntdll runtime, no `KiCallUserMode` primitive and no Win32k caller. Owners: `12-user-platform-sdk/TODO-04` s1 (item: "Kernel-callback user side") and `08-graphics-ui/TODO-15` s7.
- [/] Commit: `"kernel: nt -- KeUserModeCallback and kernel-to-user callback dispatch"` Waits on: the items above.

> [!NOTE]
> This mechanism is consumed by Win32k (→ XREF: 08-graphics-ui/TODO-15-win32k-shadow-ssdt.md §7) for `NtUserDispatchMessage` and `NtUserSendMessage`. Until this section is implemented, Win32k cannot call user-mode window procedures.

**Test checkpoint:** Kernel calls `KeUserModeCallback(0, ...)` → user-mode callback fires → `NtCallbackReturn` returns result to kernel. Nested callback (callback calls syscall which calls another callback) succeeds up to depth 64. Depth 65 returns `STATUS_STACK_OVERFLOW`. Callback on terminated thread returns `STATUS_THREAD_IS_TERMINATING`.

> **Deferred:** [blocker] KeUserModeCallback is blocked on missing infrastructure and has no in-tree caller: no ntdll `KiUserCallbackDispatcher` to return into (ntdll runtime unbuilt), no `PEB.KernelCallbackTable` field (+0x058), no kernel `KiCallUserMode` stack-splice/continuation primitive (needs new asm -- SYSRET/iretq today only return to the syscall caller or the scheduler switch-in, not into a suspended kernel C frame), `NtCallbackReturn` (0x0300) is an unregistered NOT_IMPLEMENTED stub, no per-thread callback-stack/depth fields, and no consumer (Win32k unbuilt) -- the test checkpoint is unsatisfiable, so implementing now would ship untested forward-infrastructure. -> XREF: 12-user-platform-sdk/TODO-04-ntdll-user-runtime.md §1 (item: "Kernel-callback user side ... `KiUserCallbackDispatcher` in `ntdll_except.c`") + 08-graphics-ui/TODO-15-win32k-shadow-ssdt.md §7 (USER window management -- the `NtUserDispatchMessage`/`NtUserSendMessage` consumer that calls KeUserModeCallback)

---

## 27. SSDT Integrity Protection

> [!TIP]
> **Impossible OS competitive edge.** Windows uses PatchGuard/KPP -- a complex, opaque system that periodically checksums kernel structures and BSODs on tampering. It's a cat-and-mouse arms race with rootkits. Linux has no SSDT integrity protection at all (`sys_call_table` is `const` but not hardware-enforced). Impossible OS uses hardware write-protection: mark the SSDT pages as read-only via PTE after initialization. Any write attempt triggers a #PF that the kernel catches and escalates to `KeBugCheck(CRITICAL_STRUCTURE_CORRUPTION)`. Zero runtime overhead, no periodic polling, no timing-based detection -- just hardware-enforced immutability.

- [/] After `ssdt_init()` completes and all allocated handlers are registered, mark SSDT pages as read-only via PTE manipulation (clear R/W bit, flush TLB for affected pages)
  - Blocked: no cross-CPU shootdown exists, and the SSDT registers after AP launch. Owner: `03-memory-concurrency/TODO-07` s2 (item: "`tlb_shootdown(cpu_mask, vaddr, len)`").

> [!NOTE]
> `vmm_protect()` is planned in `03-memory-concurrency/TODO-01-vmm-memory-protection.md §1` but does not yet exist. Until it lands, use direct PTE writes: `pte &= ~PTE_WRITE; invlpg(addr)`. This is self-contained -- no external dependency blocks §27.
- [/] Same for shadow SSDT pages after `win32k_init()` (→ XREF: 08-graphics-ui/TODO-15-win32k-shadow-ssdt.md §1)
  - Also needs `win32k_init`, which does not exist. Owners: `03-memory-concurrency/TODO-07` s2 and `08-graphics-ui/TODO-15` s1.
- [/] In the #PF handler: if faulting address is within SSDT page range AND fault was a write, call `KeBugCheck(0x00000109)` -- `CRITICAL_STRUCTURE_CORRUPTION`
  - Blocked: no cross-CPU shootdown exists, and the SSDT registers after AP launch. Owner: `03-memory-concurrency/TODO-07` s2 (item: "`tlb_shootdown(cpu_mask, vaddr, len)`").
- [/] Provide `ssdt_register_late(index, handler)` for drivers that need to register handlers after init:
  - Blocked: no cross-CPU shootdown exists, and the SSDT registers after AP launch. Owner: `03-memory-concurrency/TODO-07` s2 (item: "`tlb_shootdown(cpu_mask, vaddr, len)`").
  - Temporarily mark SSDT page writable, write the handler, re-mark read-only
  - Requires `SeLoadDriverPrivilege`; logs to klog
- [/] Compile-time: declare SSDT arrays as `const` where possible; the runtime write-protect is the enforcement layer
  - Blocked: no cross-CPU shootdown exists, and the SSDT registers after AP launch. Owner: `03-memory-concurrency/TODO-07` s2 (item: "`tlb_shootdown(cpu_mask, vaddr, len)`").
- [/] Commit: `"kernel: nt -- SSDT hardware write-protection (integrity enforcement)"` Waits on: the items above.

**Test checkpoint:** After init, writing to SSDT address triggers #PF → BugCheck. `ssdt_register_late` succeeds with correct privilege. `ssdt_register_late` without privilege returns `STATUS_PRIVILEGE_NOT_HELD`. SSDT dispatch still works normally after write-protect (read-only doesn't block reads).

> **Deferred:** [blocker] The write-protect is a hardware-enforced INTEGRITY feature, but `vmm_set_ro` (the RO-transition primitive) is local-invlpg-only and the SSDT is registered in Phase 3 (`boot_desktop.c`), AFTER AP launch in Phase 2 -- so a BSP-local RO transition leaves APs holding a stale writable (huge-page) TLB entry over the SSDT, an SMP write bypass that defeats the feature's purpose. No cross-CPU TLB shootdown exists (only `vmm_flush_tlb_all`, a local CR3 reload). Shipping BSP-only RO for a "hardware-enforced immutability" feature is substandard; the correct fix is an SMP-safe TLB shootdown wired into the RO path, which is SMP-phase-2 infrastructure. The self-contained parts (array `aligned(4096)`, `#PF`->`KeBugCheckEx(0x109)` hook, `ssdt_register_late` WP-clear window gated on `ASSERT_KERNEL_CALLER`) are all ready to land once the shootdown exists. -> XREF: 03-memory-concurrency/TODO-07-smp-phase2.md §2 (items: "`tlb_shootdown(cpu_mask, vaddr, len)`" + "Hook `tlb_shootdown()` into ... `vmm_set_ro()`/`vmm_protect_range()` (W^X + SSDT write-protect TODO-12 §27)"). Shadow-SSDT sub-item additionally blocked on `win32k_init` -> XREF: 08-graphics-ui/TODO-15-win32k-shadow-ssdt.md §1.

---

## 28. Extended Directory Enumeration Classes

NtQueryDirectoryFile (§6) currently returns `FileNamesInformation` only (name + inode). Win32 `FindFirstFileW`/`FindNextFileW` require richer info classes that include per-entry timestamps, size, and attributes. This section extends the directory enumeration path with three additional info classes.

**Prerequisites:** §6 (NtQueryDirectoryFile basic), §13 (FILE_BASIC_INFORMATION / FILE_STANDARD_INFORMATION structs)

- [x] Define `FILE_DIRECTORY_INFORMATION` struct (FileInformationClass 1) in `nt_file.h`: NextEntryOffset, FileIndex, CreationTime, LastAccessTime, LastWriteTime, ChangeTime, EndOfFile, AllocationSize, FileAttributes, FileNameLength, FileName[1]. Fixed-size macro `FILE_DIR_INFO_FIXED_SIZE`.
- [x] Define `FILE_BOTH_DIR_INFORMATION` struct (FileInformationClass 3) in `nt_file.h`: adds ShortNameLength + ShortName[12] (8.3 alias, uppercase truncated). Fixed-size macro `FILE_BOTH_DIR_INFO_FIXED_SIZE`.
- [x] Define `FILE_ID_BOTH_DIR_INFORMATION` struct (FileInformationClass 37) in `nt_file.h`: adds FileId (uint64_t from vfs_dirent.inode). Fixed-size macro `FILE_ID_BOTH_DIR_INFO_FIXED_SIZE`.
- [x] Extended NtQueryDirectoryFile handler dispatches on FileInformationClass: class 0 = legacy ASCII (S6 compat), class 1 = FILE_DIRECTORY_INFORMATION, class 3 = FILE_BOTH_DIR_INFORMATION, class 37 = FILE_ID_BOTH_DIR_INFORMATION. Invalid class returns STATUS_INVALID_INFO_CLASS.
- [x] Per-entry metadata via `vfs_finddir(dir, name)` -> `child->ops->stat(child, &st)` for each entry. Falls back to `child->size` if no stat op.
- [x] Entries packed sequentially in output buffer with 8-byte aligned NextEntryOffset. Last entry has NextEntryOffset = 0. Stops when buffer is full.
- [x] ReturnSingleEntry flag (the ninth argument since section 35; a6 bit 0 before): returns exactly 1 entry per call. Enumeration cursor stored in `FILE_OBJECT.dir_enum_index`.
- [x] RestartScan flag (the eleventh argument since section 35; a6 bit 1 before): resets `FILE_OBJECT.dir_enum_index` to 0 before enumeration.
- [x] Commit: `"kernel: nt -- extended directory enumeration (FileDirectoryInfo, FileBothDir, FileIdBothDir)"` (7338e0a4)

**Test checkpoint:** `NtQueryDirectoryFile(FileBothDirectoryInformation)` on `C:\` returns entries with valid timestamps and sizes. Entry names match VFS readdir output. 8.3 ShortName is populated (uppercase truncated). ReturnSingleEntry returns exactly 1 entry per call. RestartScan re-reads from the beginning.

> **Test runner:** `scripts\debug\kernel\run-abi-tests.bat` (SUITE=abi) | dir-enum struct-size + dispatch suites, 0 failures

> **Notes:**
> - Shipped 3 Win32 dir info classes (FILE_DIRECTORY/BOTH_DIR/ID_BOTH_DIR_INFORMATION) in `nt_file.h` + the `NtQueryDirectoryFile` class packer in `nt_syscall.c` (NextEntryOffset chain, ReturnSingleEntry/RestartScan, `dir_enum_index` cursor).
> - Review hardened it: `FILE_*_FIXED_SIZE` -> `__builtin_offsetof(FileName)` + 6 ABI `_Static_assert`s; info_class checked before the loop; bad handle -> `STATUS_INVALID_HANDLE`; up-front `ProbeForWriteIfUser`; error exits set iosb.
> - Consumers: Win32 `FindFirstFileW`/`FindNextFileW` (TODO-05 §6) via `WIN32_FIND_DATAW`.
> - Canonical doc: the struct definitions in `include/kernel/nt/nt_file.h`.
> - Scope boundary: fault-recoverable `copy_to_user`, the O(1) cursor, and cursor SMP-serialization are accepted-XREF below; ShortName 8.3 collisions + non-ASCII UTF-16 decode stay naive.
> **Verified:** 2026-07-03 | commit `7338e0a4` (impl) + review fixes | 9/9 items | build OK | tests 1051 kernel + 16 user PASS
> **Accepted:** [Critical] the output buffer + IO_STATUS_BLOCK are `ProbeForWriteIfUser`'d then written entry-by-entry through the raw user pointer (not a fault-recoverable `copy_to_user` bounce) -- an in-range unmapped page faults in the kernel; systemic usercopy gap -> XREF: 03-memory-concurrency/TODO-02-memory-security.md §4 (item: "Audit all syscall handlers: replace raw user-pointer dereference with `copy_from_user()` / `copy_to_user()` ... every `src/kernel/nt/nt_*.c` ... any user-pointer-typed syscall arg" at line 126)
> **Accepted:** [H] `FILE_OBJECT.dir_enum_index` cursor read-modify-write across the enumeration loop is unlocked; concurrent enumeration on a duplicated handle races (skip/dupe); single-cursor-safe today -> XREF: 05-storage-filesystems/TODO-05-win32-file-io-api.md §6 (item: "VFS dir-enum cursor ... serialize vs concurrent shared-handle enum" at line 170)
> **Accepted:** [H] enumeration is O(n^2) -- `vfs_readdir(index)` re-walks from head and `vfs_finddir`+`stat` re-scan per entry (VFS iterator API is index-based, no metadata in `vfs_dirent`) -> XREF: 05-storage-filesystems/TODO-05-win32-file-io-api.md §6 (item: "VFS dir-enum cursor ... O(1) `FILE_OBJECT` cursor + metadata in `vfs_dirent`" at line 170)
> **Accepted:** [H] `NtQueryDirectoryFile(fh==0, ...)` still enumerates `C:\` (the original §6 no-handle dev shim) instead of `STATUS_INVALID_HANDLE` for Windows parity; the fh==-1 and all other-handle paths are now validated, only fh==0 keeps the shim (the ABI unit test relies on it, and requiring a valid handle needs the `CreateFile(LIST_DIR)` handle-open path) -> XREF: 05-storage-filesystems/TODO-05-win32-file-io-api.md §6 (item: "Retire the `NtQueryDirectoryFile` fh==0 C:\ shim ... require a valid handle" at line 171)
> **Accepted:** [H] the read gate checks object-wide `FILE_OBJECT.access`, not the per-handle `granted_access`, so a duplicate handle with read stripped still enumerates; systemic handle-rights gap shared by NtReadFile/NtWriteFile -> XREF: 05-storage-filesystems/TODO-05-win32-file-io-api.md §6 (item: "Per-handle granted-access enum gate" at line 181)
> **Accepted:** [M] `disposition_to_vfs` maps only GENERIC_READ/WRITE, so a directory opened list+`GENERIC_WRITE` is stored write-only and the `VFS_O_READ` gate false-denies it; systemic mapping limitation affecting every read gate -> XREF: 05-storage-filesystems/TODO-05-win32-file-io-api.md §6 (item: "`disposition_to_vfs` FILE_LIST_DIRECTORY mapping" at line 182)
> **Accepted:** [M] the `IO_STATUS_BLOCK` is not published on the null/zero-buffer and buffer-probe-failure early returns (they precede the iosb probe), so a caller reusing the IOSB can observe a stale completion -> XREF: 05-storage-filesystems/TODO-05-win32-file-io-api.md §6 (item: "`NtQueryDirectoryFile` IOSB on early exits" at line 183)
> **Quality reviewed:** 2026-07-03 | Codex 15x (adversarial x4, consistency x4, perf x4, re-adversarial x3) + kernel-quality-auditor | 1Crit+6H+3M+2L fixed (incl. handle-access VFS_O_READ gate + last-entry unpadded packing), 7 accepted-XREF | scope: kernel-code-quality

---

## 29. Token Lifecycle and SRM Access Check Syscalls

**Release:** 1

> [!NOTE]
> Split from §16 to keep each section under the 10-item limit. §16 covers "operate on existing token" (open/query/set/adjust). This section covers token creation/derivation and the Security Reference Monitor decision points (NtAccessCheck, NtPrivilegeCheck, security-descriptor I/O). Token infrastructure in `src/kernel/security/token.c`; SRM engine in `src/kernel/security/srm.c` (→ XREF TODO-15 §7, §8).

- [ ] Ring-3-safe audit-hook registration (SSDT 0x0150/0x0151, stubs today): expose §24 `nt_audit.c` register/unregister via a validated descriptor (id, not raw pointer) gated by `SeSinglePrivilegeCheck(SeAuditPrivilege)`.
- [/] `NtDuplicateToken(ExistingTokenHandle, DesiredAccess, ObjectAttributes, EffectiveOnly, TokenType, NewTokenHandle)` → SSDT 0x00B8
  - Waits on the token foundations in this section: per-token lock (`TODO-15` s4), pinned resolution (`TODO-05` s3).
- [/] `NtFilterToken(ExistingTokenHandle, Flags, SidsToDisable, PrivilegesToDelete, RestrictedSids, NewTokenHandle)` → SSDT 0x00B9
  - Waits on the token foundations in this section: per-token lock (`TODO-15` s4), pinned resolution (`TODO-05` s3). Also the owned restricted-SID item below.
- [/] `NtCreateToken(TokenHandle, DesiredAccess, ObjectAttributes, TokenType, AuthenticationId, ExpirationTime, User, Groups, Privileges, Owner, PrimaryGroup, DefaultDacl, Source)` → SSDT 0x00BA
  - Waits on the token foundations in this section: per-token lock (`TODO-15` s4), pinned resolution (`TODO-05` s3).
- [/] `NtAccessCheck(SecurityDescriptor, ClientToken, DesiredAccess, GenericMapping, PrivilegeSet, PrivilegeSetLength, GrantedAccess, AccessStatus)` → SSDT 0x00BC:
  - Owner: `02-kernel-core/TODO-15` s5 (`SeAccessCheck` engine), section open.
  - Core SRM decision point; routes to `SeAccessCheck()` in the Security Reference Monitor
- [x] `NtPrivilegeCheck(ClientToken, RequiredPrivileges, Result)` → SSDT 0x00BF -- shipped in TODO-15 §12 (nt_token.c NtPrivilegeCheck_handler + token-explicit SePrivilegeCheckToken)
- [/] `NtSetSecurityObject(Handle, SecurityInformation, SecurityDescriptor)` → SSDT 0x00C1
  - Owner: `02-kernel-core/TODO-15` s5 (`SeAccessCheck` engine), section open.
- [/] `NtQuerySecurityObject(Handle, SecurityInformation, SecurityDescriptor, Length, LengthNeeded)` → SSDT 0x00C2
  - Owner: `02-kernel-core/TODO-15` s5 (`SeAccessCheck` engine), section open.
- [x] [Critical] NtShutdownSystem + legacy SYS_SHUTDOWN: require SeShutdownPrivilege before acpi_reboot/shutdown -- any ring-3 caller can power off the machine today (`nt_syscall.c:1195`). (§5 review)
  - Shipped: `nt_syscall.c:1581` and `sched/syscall.c:1025` and `:1032` gate on `SeShutdownPrivilege`. The default-token item below is still open, and until it lands a standard token passes this gate (`token.c:246`).
- [/] [Critical] NtTerminateProcess: resolve through the handle table + require PROCESS_TERMINATE, not a raw PID -- `nt_process.c:227` lets any ring-3 caller kill any process by PID. (§5 review)
  - Half done: handle-based at `nt_process.c:324`, no `PROCESS_TERMINATE` check. Owner: `02-kernel-core/TODO-15` §5 (item: "**Authorize process-termination syscalls**").
- [ ] [Critical] SystemProcessInformation: ProbeForWriteIfUser + copy_to_user + length-mismatch status -- unprobed user-pointer write at `nt_syscall.c:923`. (§5 review)
- [ ] [Critical] NtQuery/SetInformationProcess + NtQuery/SetInformationThread + NtDelayExecution interval: input/output user pointers deref'd raw (`nt_process.c:460+`) -- probe + copy_from_user/copy_to_user via kernel bounce buffers. (§7 review)
- [ ] [Critical] Sync syscalls deref raw user pointers (`nt_sync.c`): NtWaitForMultipleObjects handle array + timeout, Create* name/OA/out-HANDLE, prev-state/count outputs -- probe + copy-in/out via kernel buffers. (§8)
- [ ] [Critical] Namespace + token syscalls deref raw user pointers (`nt_namespace.c`, `nt_token.c`): out-HANDLE, Context/ReturnLength, OBJECT_ATTRIBUTES, symlink target, token buffers -- probe + copy-in/out via kernel buffers. (§16/§17)
- [/] **Foundation: per-token SMP lock** (`token.h`/`token.c`): add a spinlock to `ACCESS_TOKEN` taken by every read/mutate path so a privilege decision cannot observe a torn `Privileges[]` mid-adjust. (§29 design)
  - Implemented in `02-kernel-core/TODO-15` §4 (item: "**Per-token lock for SMP safety**"), reopened 2026-11-07 to break the §4 -> §29 -> §5 cycle.
- [ ] **Foundation: owned restricted-SID storage** (`token.c`): replace the single `RestrictedSids`+count with owned per-entry storage (bounded usercopy, deep-dup, `token_on_delete` free) before `NtFilterToken`. (§29 design)
- [/] **Foundation: lifetime-pinned + access-mask token resolution** (`nt_token.c`): `resolve_token_handle` must `ObReferenceObjectByHandle`-pin the token (`NtClose` UAF today) AND enforce per-op `TOKEN_*` bits; retrofit all handlers. (§29)
  - The access-mask half is `02-kernel-core/TODO-15` §5 (item: "**Enforce per-handle `granted_access` on token mutation syscalls**"); the pin is `02-kernel-core/TODO-05` §3.
- [ ] **Foundation: default-token privilege policy** (`SeCreateUserToken`): do NOT enable `SeShutdownPrivilege` for standard users, else the shutdown gate is meaningless; require elevation + negative test. (§29 design)
- [ ] **Foundation: shared privilege-gated shutdown helper** (`nt_syscall.c`, `sched/syscall.c`): route `NtShutdownSystem` AND legacy `SYS_REBOOT`/`SYS_SHUTDOWN` through one `SeShutdownPrivilege` check. (§29 design)
  - Both paths now gate on `SeShutdownPrivilege` (`nt_syscall.c:1581`, `sched/syscall.c:1025`). What remains is the one shared helper, so they cannot drift.
- [/] `NtAccessCheck`/`SeAccessCheck` DACL engine + `GENERIC_MAPPING` type are external prerequisites -> XREF: `TODO-15-security-reference-monitor.md §5,§8`.
  - Owner: `02-kernel-core/TODO-15` s5 (`SeAccessCheck` engine), section open.
- [/] Commit: `"kernel: nt -- token lifecycle and SRM access check syscalls"` Waits on: the items above.

**Test checkpoint:** `NtDuplicateToken` returns a distinct token with copied privileges/groups. `NtAccessCheck` against an object with DACL returns correct granted access. `NtPrivilegeCheck` with a held privilege returns TRUE; with a missing privilege returns FALSE. `NtQuerySecurityObject` round-trips through `NtSetSecurityObject`.

> **Notes:** Reopened 2026-11-07. The stamp hid free work: raw user pointers, restricted-SID storage, default privileges, the shared shutdown helper and audit-hook registration. Items that need `TODO-15` s4 or s5, or `TODO-05` s3, are parked one by one.

---

## 30. Generic Object Management Syscalls

> [!NOTE]
> Split from §17 to keep both sections under the 10-item limit. §17 covers namespace objects (directory + symlink); this section covers object lifetime and identity operations that apply to **any** OB type (events, mutexes, files, sections, etc.). Object Manager infrastructure in `src/kernel/ob/ob.c` (→ XREF TODO-05 §1, §4, §9).

- [/] Register `NtDuplicateObject` → SSDT 0x0001 (process-handle NT ABI); wrap `ob.c` `NtDuplicateObject` after resolving process handles to handle tables. Unblocks the `ZwDuplicateObject` alias in `zw.h`. XREF: TODO-05 §9.
  - Owner: `02-kernel-core/TODO-05` s3 (item: "Add `ObpReferenceObjectByHandle`"), section open. Also needs real process handles (s7).
- [/] `NtMakeTemporaryObject(Handle)` → SSDT 0x0003: clears `OB_FLAG_PERMANENT`, allowing the object to be deleted when its reference count drops to zero
  - Owner: `02-kernel-core/TODO-05` s3 (item: "Add `ObpReferenceObjectByHandle`"), section open.
- [/] `NtMakePermanentObject(Handle)` → SSDT 0x0004: sets `OB_FLAG_PERMANENT` (kernel-mode caller only; requires `SeCreatePermanentPrivilege`)
  - Owner: `02-kernel-core/TODO-05` s3 (item: "Add `ObpReferenceObjectByHandle`"), section open.
- [/] `NtSetInformationObject(Handle, ObjectInformationClass, Buffer, Length)` → SSDT 0x0005: writable counterpart to `NtQueryObject`; supports `ObjectHandleFlagInformation` (set `OBJ_INHERIT` / `OBJ_PROTECT_CLOSE` on the HANDLE_TABLE_ENTRY)
  - Owner: `02-kernel-core/TODO-05` s3 (item: "Add `ObpReferenceObjectByHandle`"), section open.
- [/] `NtCompareObjects(FirstObjectHandle, SecondObjectHandle)` → SSDT 0x0009: returns `STATUS_SUCCESS` if both handles refer to the same underlying object body, else `STATUS_NOT_SAME_OBJECT`
  - Owner: `02-kernel-core/TODO-05` s3 (item: "Add `ObpReferenceObjectByHandle`"), section open.
- [/] **Expose `NtQueryObject` at SSDT 0x0002 with the Win11 `OBJECT_TYPE_INFORMATION` NT ABI** (`UNICODE_STRING TypeName`), replacing the internal `char[32]`+counters struct in `ob.c`; unblocks the `ZwQueryObject` alias. XREF: TODO-05 §12.
  - Owner: `02-kernel-core/TODO-05` s3 (item: "Add `ObpReferenceObjectByHandle`"), section open.
- [/] **Foundation: pinned handle resolution** -- handlers must resolve+ref via `ObpReferenceObjectByHandle` + `ObDereferenceObject`, not raw `ObpLookupHandle` (unref'd, UAF vs close). (§30 design)
  - Owner: `02-kernel-core/TODO-05` s3 (item: "Add `ObpReferenceObjectByHandle`"), section open.
- [/] **Foundation: SMP-safe make-permanent gate** -- `NtMakePermanentObject`'s `ssdt_previous_mode()` gate is unreliable until previous-mode is per-CPU (cursor misclassifies on SMP) (§30 design)
  - Owner: `03-memory-concurrency/TODO-07-smp-phase2.md` s3 (item: "Per-CPU current-thread cursor"), section open.
- [/] **Foundation: DELETE-access gate on make-temporary** -- `NtMakeTemporaryObject` must require DELETE via per-handle `granted_access`, else any handle alters object lifetime. (§30 design)
  - Owner: `02-kernel-core/TODO-05` s3 (item: "Add `ObpReferenceObjectByHandle`"), section open.
- [/] Commit: `"kernel: nt -- generic object management syscalls (make-temp/perm, set-info, compare)"` Waits on: the items above.

**Test checkpoint:** `NtMakePermanentObject` on an event handle prevents deletion when last reference released. `NtMakeTemporaryObject` re-enables deletion. `NtSetInformationObject(ObjectHandleFlagInformation)` toggles `OBJ_INHERIT` on a handle. `NtCompareObjects` with two duplicate handles returns `STATUS_SUCCESS`; with handles to different objects returns `STATUS_NOT_SAME_OBJECT`.

> **Deferred:** 2026-07-03 | reason: the object-lifetime + identity syscalls require the pinned handle-lookup primitive that does not exist yet. `ObpLookupHandle` returns a raw unreferenced `HANDLE_TABLE_ENTRY*` (`handle_table.c:343-367`), so `NtMakeTemporary`/`NtMakePermanent`/`NtSetInformationObject`/`NtCompareObjects` built on it are use-after-free surfaces against a concurrent `NtClose` -- §30 Codex design review returned needs-attention (1 Critical + 2 High). The pinned `ObpReferenceObjectByHandle` primitive is owned by TODO-05 §3; the SMP-safe kernel-mode gate needs per-CPU previous-mode (TODO-07 §3); the make-temporary DELETE-access gate needs per-handle granted-access enforcement. Security/lifetime-sensitive; deferred rather than ship a UAF regression in an unattended pass. Foundations tracked as parked items above -> XREF: `02-kernel-core/TODO-05-object-manager.md` §3 (item: "Add `ObpReferenceObjectByHandle`") + `03-memory-concurrency/TODO-07-smp-phase2.md` §3.

---

## 31. Modern ALPC Port Syscalls

> [!NOTE]
> Split from §20 to keep both sections under the 10-item limit. §20 covers legacy LPC (NT 3.x-5.x) compatibility syscalls; this section covers the modern ALPC (Vista+) surface. Reserves SSDT indices 0x010F-0x011E and wires NT-compatible signatures so user-mode callers get `STATUS_NOT_IMPLEMENTED` (rather than an empty SSDT slot) until the ALPC subsystem lands. Full port infrastructure -- `ALPC_PORT` object, message queue, connection state machine, send/receive engine, section views, resource reserves, information classes -- is implemented in `02-kernel-core/TODO-24-alpc-message-ports.md`. `\RPC Control\` namespace directory is added by TODO-24 §2 (`ObpAlpcPortType` registration).

- [x] `NtAlpcCreatePort(PortHandle, ObjectAttributes, PortAttributes)` → SSDT 0x010F
- [x] `NtAlpcConnectPort(PortHandle, PortName, ObjectAttributes, PortAttributes, Flags, RequiredServerSid, ConnectionMessage, BufferLength, OutMessageAttributes, InMessageAttributes, Timeout)` → SSDT 0x0110
- [x] `NtAlpcConnectPortEx(...)` → SSDT 0x0111
- [x] `NtAlpcAcceptConnectPort(PortHandle, ConnectionPortHandle, Flags, ObjectAttributes, PortAttributes, PortContext, ConnectionRequest, ConnectionMessageAttributes, AcceptConnection)` → SSDT 0x0112
- [x] `NtAlpcSendWaitReceivePort(PortHandle, Flags, SendMessage, SendMessageAttributes, ReceiveMessage, BufferLength, ReceiveMessageAttributes, Timeout)` → SSDT 0x0113
- [x] `NtAlpcDisconnectPort(PortHandle, Flags)` → SSDT 0x0114
- [x] `NtAlpcCancelMessage(PortHandle, Flags, MessageContext)` → SSDT 0x0115
- [x] `NtAlpcCreatePortSection(PortHandle, Flags, SectionHandle, SectionSize, AlpcSectionHandle, ActualSectionSize)` → SSDT 0x0116
- [x] `NtAlpcDeletePortSection(PortHandle, Flags, SectionHandle)` → SSDT 0x0117
- [x] `NtAlpcCreateSectionView(PortHandle, Flags, ViewAttributes)` → SSDT 0x0118
- [x] `NtAlpcDeleteSectionView(PortHandle, Flags, ViewBase)` → SSDT 0x0119
- [x] `NtAlpcCreateResourceReserve(PortHandle, Flags, MessageSize, ResourceId)` → SSDT 0x011A
- [x] `NtAlpcDeleteResourceReserve(PortHandle, Flags, ResourceId)` → SSDT 0x011B
- [x] `NtAlpcQueryInformation(PortHandle, PortInformationClass, Buffer, Length, ReturnLength)` → SSDT 0x011C
- [x] `NtAlpcSetInformation(PortHandle, PortInformationClass, Buffer, Length)` → SSDT 0x011D
- [x] `NtAlpcQueryInformationMessage(PortHandle, PortMessage, MessageInformationClass, Buffer, Length, ReturnLength)` → SSDT 0x011E
- [x] Commit: `"kernel: nt -- modern ALPC port syscalls wired to SSDT"`

**Test checkpoint:** All 16 ALPC SSDT slots resolve to the registered handler (not the default `ssdt_stub_not_implemented`). At §31 ship each returned `STATUS_NOT_IMPLEMENTED` (SCOPE-GAP-ALLOWED); TODO-24 §3-§6 has since retrofitted several (CreatePort/Connect/Accept/Disconnect/SendWaitReceive/SetInformation) to real handlers, the rest remain deferred stubs. Functional round-trip and `\RPC Control\` namespace visibility are exercised by TODO-24 tests.

> **Test runner:** `scripts\debug\kernel\run-ob-tests.bat` (SUITE=ob)
> **Expected:** 2 new §31 tests (ALPC slots registered, ALPC returns deferred-status) + 1 cross-section PE export-sort invariant test, 0 failures.

> **Notes:**
> - **What shipped:** `nt_alpc.c` -- 16 `NtAlpc*` SSDT stub handlers (0x010F-0x011E) via `nt_alpc_register_ssdt()` (failure-count return) + 16 sorted PE exports in `pe.c`.
> - **How it integrates:** registered from `boot_desktop.c`; `alpc_register_one()` bounds-checks `idx` vs `SSDT_MAIN_MAX` before the load, a non-zero failure total escalates to `boot_halt`; `pe_exports_sorted_check()` gates export order every boot.
> - **Downstream effects:** TODO-24 §3-§6 retrofitted the connect/send/receive/set handlers to the real ALPC engine; remaining slots stay deferred stubs until their retrofit.
> - **Canonical doc:** [`TODO-24-alpc-message-ports.md`](TODO-24-alpc-message-ports.md) owns the ALPC engine + real handler ABIs.
> - **Scope boundary:** §31 owns SSDT slot reservation + stub wiring + PE exports; TODO-24 owns the ALPC engine and the Windows-exact handler arg ABIs.
> **Verified:** 2026-07-03 | commit `e89ed22e` | 16/16 items | build OK | 13681 kernel + 16 user tests PASS
> **Accepted:** [H] ALPC engine (ALPC_PORT object, connection state machine, PORT_MESSAGE rendezvous, port sections, resource reserves, info classes, `\RPC Control\` directory) deferred -- §31 scope is SSDT reservation + signatures only -> XREF: 02-kernel-core/TODO-24 §8 (item: "Retrofit the ALPC SSDT stubs in `nt_alpc.c` (0x010F-0x011E) to engine-backed handlers." at line 385)
> **Accepted:** [H] the TODO-24-retrofitted live ALPC handlers (`NtAlpcConnectPort`, `NtAlpcAcceptConnectPort`, `NtAlpcSendWaitReceivePort`, `NtAlpcSetInformation`) use compacted <=6-arg ABIs (SSDT dispatch passes only a1-a6), dropping Windows args (message attributes, ObjectAttributes, RequiredServerSid, LARGE_INTEGER timeout ptr); Windows-exact ABI needs a >6-arg SSDT dispatch, owned by TODO-24 -> XREF: 02-kernel-core/TODO-24 §6 (item: "6.3 Message attributes dispatcher: ALPC_MESSAGE_ATTRIBUTES struct passed to send/receive" at line 273)
> **Accepted:** [H] the TODO-24-retrofitted live ALPC handlers probe user buffers once then pass the original caller pointers into the ALPC engine (re-read/written after a wait) -- a TOCTOU/unprobed-usercopy path; the systemic copy_to_user/copy_from_user retrofit owns this -> XREF: 03-memory-concurrency/TODO-02-memory-security.md (item: "Audit all syscall handlers ... every `src/kernel/nt/nt_*.c` ... `nt_alpc.c`" at line 126)
> **Accepted:** [H] pre-existing PE-loader OOB read (not §31; §31 only added export entries): `pe_resolve_dll_imports` (`pe.c`) validates untrusted import-name RVAs with 32-bit `name_rva+2`/`hint_rva+3` that wrap near `UINT32_MAX` -> bound passes, OOB read on a malformed PE -> XREF: 10-platform-services/TODO-07-win32-pe-loader.md §6 (item: "Harden `pe_resolve_dll_imports` RVA bounds")
> **Quality reviewed:** 2026-07-03 | Codex 9x (adversarial x3, consistency x3, perf x3) | 1M fixed (Port/ALPC next-available hint), 4H accepted-XREF (ALPC engine, compacted-ABI class, usercopy TOCTOU, PE-import RVA wrap) | scope: kernel-code-quality

---

## 32. Post-Ship Follow-Up Backfill (orphan cohort 2026-07-31)

**Release:** later

Items moved here VERBATIM from their original, already-stamped sections, where they were unreachable: the triage oracle classifies a stamped section DONE without reading its body, so an item appended after the stamp is invisible to every later pass. Source section noted per group. Cohort context: `todo/overnight-runner-improvements/overnight-runner-improvements-v05.md` item 3.

From the stamped section 13:
- [/] `FILE_OBJECT` canonical-path sync across ALIASED handles on rename -- BLOCKED, needs VFS-namespace redesign -> XREF: `05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md` §18
  - Codex design review 2026-09-03 rejected a caller-local (`nt_file.c`) canonical-path field + lock on three independent grounds, each verified at source: (a) writing `canon_path` on every open cannot fix the open-vs-rename race by itself, since path resolution, node reference, and canonical-path association must be one namespace transaction; (b) `vfs_rename_ex` has other direct callers (e.g. kernel log rotation) that would bypass a caller-local lock entirely, and directory rename affects every open descendant; (c) `struct vfs_node` is not a stable identity on FAT32 -- `fat32_dir.c:544-574`'s own comment documents that a cache-slot reassigned to a different occupant is a known node-lifetime gap. The redesign belongs at the VFS namespace boundary (open resolution through rename publication, one lock, all rename entry points), which is `TODO-04` §18's existing "VFS per-vnode share-mode locking" item, not a new section here.
- [/] Serialize same-handle path-mutating `NtSetInformationFile` -- BLOCKED, same VFS-namespace redesign as above -> XREF: `05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md` §18
  - A candidate primitive (one global `mutex_t` serializing all path-mutating setinfo calls) was also REJECTED: Codex found `src/kernel/sched/mutex.c:73-105` permanently strands the 17th+ concurrent waiter on one mutex (enqueue is skipped past `MUTEX_MAX_WAITERS` but the thread still blocks forever) -- a global syscall-facing mutex is exactly the shape that makes this reachable. Verified at source and filed as its own defect -> XREF: `03-memory-concurrency/TODO-08-advanced-sync.md` §11 (item: "Waiter-cap overflow strands the thread, not just the queue")
- [ ] Tail-pack `FILE_OBJECT.path` into the object-manager allocation -- BLOCKED on the image ceiling (perf-only, unchanged) -> XREF: `02-kernel-core/TODO-33-higher-half-kernel-relocation.md` §13
- [ ] Variable-length `unveil_entry` -- BLOCKED on the image ceiling (perf-only, code already correct + bounded, unchanged) -> XREF: `02-kernel-core/TODO-33-higher-half-kernel-relocation.md` §13
- [ ] `NtSetInformationFile` NT ACCESS_MASK enforcement -- BLOCKED on the image ceiling
  - Design of record: `FILE_WRITE_DATA`/`FILE_APPEND_DATA`/`FILE_WRITE_EA`/`FILE_WRITE_ATTRIBUTES` (none exist yet; standard NT values 0x0002/0x0004/0x0010/0x0100) join `DELETE` (`include/kernel/nt/nt_types.h:39`) in `nt_types.h`; add `ACCESS_MASK granted_access` to `FILE_OBJECT` (`access` is taken by VFS_O_* bits); thread the real `ACCESS_MASK` already decoded and discarded in `NtCreateFile_handler` (`src/kernel/nt/nt_syscall.c:156`) through `ob_create_file_handle` into `fo->granted_access`; the legacy INT 0x80 `SYS_OPENFILE` path (`src/kernel/sched/syscall.c:1183`) has no ACCESS_MASK concept and needs a synthesized default derived from `VFS_O_WRITE`; replace the interim `!(fo->access & VFS_O_WRITE)` gate (`nt_file.c:299`) with per-info-class checks (DELETE for dispose/rename, a FILE_WRITE_* bit for truncate/alloc/attrs). Not measured against a build -- any new field + branch is expected to fail identically to the two other sections deferred at this HEAD on the same 95-byte `.text` budget. -> XREF: `02-kernel-core/TODO-33-higher-half-kernel-relocation.md` §13

**Test checkpoint:** per moved item; each carries its original acceptance text.

> **Notes:** Unparked 2026-11-07 on `02-kernel-core/TODO-33` s11's sweep: `scripts/overnight/bss-headroom.py` measures a `.text` budget of 153647 bytes at `9b55ec6f0`, `__kernel_end` 0x7da000. Re-measure at implementation; the guard still applies. Earlier measurement, kept for its costs: [H] all 5 items re-scoped 2026-09-03 rather than implemented: a Codex design review of items 1-2 (canonical-path sync + serialization) found the fix needs a VFS-namespace-layer redesign spanning open resolution through rename publication and every `vfs_rename_ex` caller, not a local `nt_file.c` lock -- and, in reviewing a candidate global-mutex primitive, surfaced a real pre-existing defect in `mutex_t` (17th+ waiter permanently stranded). Items 3-5 (tail-pack path, variable-length unveil_entry, ACCESS_MASK enforcement) are blocked on the kernel image `.text` budget (95 bytes at this HEAD; item 5's design was written but not built, since items 3/4 already establish the ceiling is the binding constraint here). No code changed; this commit is bookkeeping only.

---

## 33. Legacy `SYS_*` Number Allocation Across Roadmaps

**Release:** later

> **Spawned-by:** root

Roadmaps outside this file reserve fixed legacy `INT 0x80` numbers for services they have not built, and those reservations collide with each other and with the live table. Measured 2026-09-29 by the networking docs pass (`00-infrastructure/TODO-10` section 15): 37 distinct `SYS_<NAME>=NN` reservations above 48 across 22 roadmap files, including `SYS_MSGBOX` at both 51 and 71 and two claims each on 60 and 61, while `include/kernel/sched/syscall.h` already uses 1-26 and 33-48. Whichever roadmap lands second silently breaks the first one's user-mode ABI. The networking and dialog roadmaps were switched to symbolic names in that pass; the rest still carry fixed numbers.

-> XREF (reciprocal; these already point here): `07-networking/TODO-02-dns-sockets.md` §7 (socket syscalls), `08-graphics-ui/TODO-06-widget-dialogs.md` §8 (`SYS_MSGBOX`).

- [ ] Decide and record where new user-mode services go: the NT SSDT (`NtXxx`, this file's goal) or further legacy `INT 0x80` numbers, and on what condition the legacy table is frozen
- [ ] Replace every remaining fixed `SYS_<NAME>=NN` reservation in `todo/` with a symbolic name plus a pointer to that decision (22 files at measurement; `grep -rnE "SYS_[A-Z_]+ *= *[0-9]{2}" todo/` lists them)
- [ ] Add a lint check that refuses a fixed legacy number in `todo/` above the highest `SYS_*` in `syscall.h`, so a new reservation cannot reappear
- [ ] The INT 0x2E entry enables interrupts before dispatching a service, so a file service that waits on a device (an NVMe `sleep_ms` hlt-loop) can finish
  - Found by the plan passes of 05-storage-filesystems/TODO-04 section 17 (XREF).
- [ ] Commit: `"todo: legacy syscall numbers allocated from the live table, not reserved in roadmaps"`

**Test checkpoint:** the grep above returns no reservation above the live maximum; the new lint check fails on a planted `SYS_TEST=99` line and passes after it is removed. Test on: WSL2 dev host.

---

## 34. Per-service SSDT argument counts

> **Spawned-by:** root

Before this section every SSDT handler took six `uint64_t` registers and the table recorded no argument count, so nothing checked that a user stub passed what its handler read, and arguments past the fourth never arrived from ring 3. Windows keeps that count per service (`KiArgumentTable`). Found while making the INT 0x80 fingerprint cover argument counts (`00-infrastructure/TODO-08-automation-hardening.md` section 37, which covers INT 0x80 only).

-> XREF: `00-infrastructure/TODO-08-automation-hardening.md` §37 (the `ARGC_SYS_*` generator to extend).

- [x] Record an argument count with each registered service, taken from the handler, not typed by hand
- [x] Copy the stack arguments, from the fifth on, by that count at both entries; a stack that cannot be read refuses the call with nothing done
- [x] Hash the counts into `IMPOSSIBLE_OS_ABI_HASH` and refuse a user stub that passes another count at build time
- [x] Commit: `"nt: SSDT services carry their argument count"`

> **Notes:**
> - **What shipped** -- each service's argument count comes from its handler's parameter list; both native entries read the fifth argument onward from the user stack by that count.
> - **How it integrates** -- `SSDT_ENTRY` in `ssdt.h` holds a registration to the generated `ARGC_SSDT_*` count; `user/include/ntsys.h` holds a ring-3 call to the same one.
> - **Downstream effects** -- pointers passed as the fifth or sixth argument became reachable from ring 3, so every handler that writes through one now copies out safely.
> - **Review fixes** -- a token adjustment is one step under a spinlock; an audit hook sees only the words a service takes; file rights come from the same handle lookup as the file.
> - **Scope boundary** -- the pointers in the first four arguments are section 6's; the packed section-view arguments are section 3's; what reviews found beyond argument counts is sections 35 to 40, pinning a handle is section 3 of TODO-05.

> **Verified:** 2026-12-11 | code at `10117ed61`, record at HEAD | 4/4 items | build OK | tests 41621 kernel + 17 user PASS | boot matrix 50/50 legs PASS

> **Quality reviewed:** 2026-12-11 | Astra, 51 passes (plan, rounds, performance, completion, reconciliation) | last round, performance and reconciliation below P2; findings outside argument counts moved to sections 35 to 40 by the operator (Q130) | scope: kernel-code-quality

**Test checkpoint:** a service registered with one count and called with another fails the build or the ABI check; a seven-argument service reads its seventh argument from the user stack. Test on: WSL2 dev host.

- [x] Volume queries gain unchecked kernel writes
  - Fixed: the file, volume, registry, token, process, section and directory replies are built in the kernel and copied out with a fault-safe copy; a job reply's ReturnLength is too, and its payload is section 6's.
  - P1, plan pass at `6a6faa676`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1424`
  - Recommendation: Build the volume result in kernel memory and use guarded copyout for both destinations, including the buffer-overflow status path. Exercise invalid output and status-block pointers independently through ring 3.
- [x] ALPC receive writes through a user pointer after waiting
  - Fixed: the receive and the synchronous reply deliver through a fault-safe copy after the wait; the entry is released either way.
  - P1, plan pass at `6a6faa676`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1424`
  - Recommendation: Keep receive and reply data in kernel-owned storage until delivery. Perform fault-recoverable copyout after the wait and define message ownership on copy failure so cleanup cannot lose or double-release the entry.
- [x] A protection change can report success without returning the old protection
  - Fixed: OldProtect is written before the change, and a write that fails changes nothing; the ring-3 test keeps it in the page it protects.
  - P2, plan pass at `6a6faa676`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1424`
  - Recommendation: Specify how the protection operation handles outputs that overlap the affected pages. Ensure a failed required copyout cannot return success, and test the overlapping OldProtect case through ring 3.
- [x] Trimming unused parameters publishes the wrong stub contract
  - Fixed: a parameter the service names but does not read yet is kept; the ring-3 test calls NtRemoveIoCompletion with its five.
  - P2, plan pass at `6a6faa676`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1423-1425`
  - Recommendation: Remove only transport padding. Retain named ABI parameters even when their behavior is deferred, and compile a five-argument NtRemoveIoCompletion stub as a positive contract test.
- [x] The wide dispatch call has undefined C behavior
  - Fixed: each call is made through a pointer of the handler's own parameter count.
  - P3, plan pass at `6a6faa676`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1423-1424`
  - Recommendation: Generate a uniform adapter per registration that accepts a captured argument array and calls the handler through its actual prototype. Use the same adapter for audited and unaudited dispatch.

- [x] Thread creation publishes the thread before an unchecked handle write
  - Fixed: the handle destination is proved writable before a thread is made, and written fault-safe.
  - P1, plan pass at `e5c92c628`, `src/kernel/nt/nt_process.c:229-249`
  - Recommendation: Keep the new thread unpublished until guarded handle copyout succeeds. On copy failure, release its resources. Verify through the native entry that a bad output leaves no runnable thread or occupied slot.
- [x] A failed set-information call can already have discarded file data
  - Fixed: the status block is proved writable before the file is touched, and the call returns what it did.
  - P1, plan pass at `e5c92c628`, `src/kernel/nt/nt_file.c:498-503`
  - Recommendation: Capture the input before writing any potentially overlapping output, verify status delivery before committing a destructive change, and return the operation's actual outcome after commit. Test that an initially unwritable block preserves both EOF and tail contents.
- [x] The user-thread allocator can exceed MaximumStackSize
  - Fixed: no change: Windows also rounds a small MaximumStackSize up (to its allocation granularity), so a floor is the contract, not a breach of it.
  - P2, plan pass at `e5c92c628`, `src/kernel/nt/nt_process.c:275-288`
  - Recommendation: Validate the effective user-stack allocation against the requested maximum before creating the thread. Exercise an 8192-byte commit and maximum through ring 3 and check either the TEB bounds or refusal before creation.
- [x] The follow-up schedules findings from a superseded commit as open work
  - Fixed: its rows are done and are listed here, so no follow-up section is filed.
  - P2, plan pass at `e5c92c628`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1463-1469`
  - Recommendation: Reconcile each of the seven rows against e5c92c628, retain the specific gaps that remain, and regenerate the focus and implementation plans from that corrected list.
- [x] Shrinking a near-limit FAT32 file can free clusters that still belong to it
  - Fixed: the ceiling division cannot wrap; a shrink near the largest size keeps its chain.
  - P1, round pass at `6b505ce5c`, `src/kernel/fs/fat32/fat32_write.c:423-425`
  - Recommendation: Compute the ceiling division without overflow. Test a shrink near UINT32_MAX and verify the retained chain length and last retained data, as well as EOF.
- [x] Process-token open grants adjustment rights without authorizing the target
  - Fixed: another process token opens for a holder of SeDebugPrivilege or the same user at no lower integrity; the handle encoding itself is the object manager migration of process handles.
  - P1, round pass at `6b505ce5c`, `src/kernel/nt/nt_token.c:126-135`
  - Recommendation: Resolve an authorized process handle and check the requested token access before granting it. Test cross-process denial at open and verify that the target token stays unchanged.
- [x] Overlapping exclusive locks can both succeed
  - Fixed: the check, the slot and the unlock are one step under a spinlock.
  - P2, round pass at `6b505ce5c`, `src/kernel/fs/vfs.c:379-403`
  - Recommendation: Protect conflict checking, slot publication and unlock with the same per-node synchronization. Assert that exactly one of two competing exclusive acquisitions succeeds.
- [x] A wrapping file-lock range bypasses overlap checks
  - Fixed: a range that wraps is refused before it is looked up.
  - P2, round pass at `6b505ce5c`, `src/kernel/fs/vfs.c:374-387`
  - Recommendation: Reject unrepresentable intervals before checking or storing them. Cover the largest accepted interval and an overflowing request that begins inside an existing lock.
- [x] NtCreateThreadEx commits the reservation and ignores ZeroBits
  - Fixed: a reservation above the commit, and ZeroBits, are refused before a thread exists.
  - P2, round pass at `6b505ce5c`, `src/kernel/nt/nt_process.c:277-288`
  - Recommendation: Carry commit, reserve and placement constraints separately, or refuse combinations the allocator cannot honor before creating the thread. Cover distinct commit and reserve sizes through the user-thread path.
- [x] PreviousState includes permanently removed privileges
  - Fixed: an entry that is removed is not told.
  - P2, round pass at `6b505ce5c`, `src/kernel/security/token.c:389-395`
  - Recommendation: Exclude removed privileges from PreviousState sizing and serialization. Test a mixed removal and enablement, then replay the returned record.
- [x] Group adjustment can disable mandatory token groups
  - Fixed: disabling a mandatory group is refused before anything is written or changed.
  - P2, round pass at `6b505ce5c`, `src/kernel/security/token.c:416-421`
  - Recommendation: Validate mandatory-group transitions before producing PreviousState or mutating the token. Assert that a refused disable preserves membership and ModifiedId.

- [x] A read-only duplicate can truncate a writable file
  - Fixed: the handle's own rights decide for set-information, reads, writes and directory listing.
  - P1, plan pass at `a32232f31`, `src/kernel/nt/nt_file.c:304-317`
  - Recommendation: Authorize the information class against the supplied handle's granted access before mutation. Extend the existing reduced-handle regression to require STATUS_ACCESS_DENIED and verify that both EOF and tail contents survive.
- [x] Overlapping token outputs can erase the returned length
  - Fixed: no change: Windows also writes both outputs in turn, and a caller that points them at one place gets the later.
  - P2, plan pass at `a32232f31`, `src/kernel/nt/nt_token.c:339-348`
  - Recommendation: When both outputs will be written, reject overlap between the ReturnLength word and the actual PreviousState record before writing either or changing the token. Test this for both privileges and groups.
- [x] NtLockFile leaves a stale status block on an invalid handle
  - Fixed: the block is probed first and tells of an invalid handle too.
  - P2, plan pass at `a32232f31`, `src/kernel/nt/nt_file.c:610-615`
  - Recommendation: Probe the supplied block before handle lookup and complete an invalid-handle result through nt_file_done. Verify the return value, block status and zero Information using a prefilled writable block.

- [x] FileRenameInformation can rename into the wrong directory
  - Fixed: a rename that names another directory is refused before anything moves.
  - P2, plan pass at `3ff845638`, `src/kernel/nt/nt_file.c:469-475`
  - Recommendation: Refuse nonzero RootDirectory before mutation until the filesystem path supports it. Test with two directories and verify both names remain unchanged on refusal.
- [x] NtCreateThreadEx silently drops object attributes
  - Fixed: object attributes the thread cannot have are refused, and so is another process by the older call.
  - P2, plan pass at `3ff845638`, `src/kernel/nt/nt_process.c:287-293`
  - Recommendation: Refuse unsupported ObjectAttributes before creating the thread, or capture and honor them. Add a named-object request to the existing refusal test and check that the thread count stays unchanged.
- [x] Group adjustment reports success for absent SIDs
  - Fixed: a group the token lacks is told of, and enabling a deny-only group is refused.
  - P2, plan pass at `3ff845638`, `src/kernel/security/token.c:483-486`
  - Recommendation: Track which requested SIDs matched and return STATUS_NOT_ALL_ASSIGNED when any are absent. Test a mixed request and verify both the status and the exact PreviousState record.

- [x] FileRenameInformation drops ReplaceIfExists
  - Fixed: no file system here can replace under an open handle, so a rename that would is refused as not supported; section 6 holds the item to build it.
  - P2, plan pass at `3ff845638`, `src/kernel/nt/nt_file.c:474-475`
  - Recommendation: Carry ReplaceIfExists through the VFS replacement path with its destination checks. Test the same two existing files with the flag clear and set, checking the returned status and both files' contents.
- [x] Thread creation silently discards DesiredAccess
  - Fixed: no change here: a thread handle is a bare TID until 02-kernel-core/TODO-05 section 9 migrates it to a handle-table entry, which owns its rights.
  - P2, plan pass at `3ff845638`, `src/kernel/nt/nt_process.c:291`
  - Recommendation: Pass DesiredAccess into the shared creation helper and enforce the granted mask when resolving the handle. Until restricted handles are supported, refuse unsupported masks before creating the thread. Cover both creation entry points.
- [x] NtCreateThreadEx accepts unsupported security quality of service
  - Fixed: no change: Windows also ignores that field when it makes a thread; it speaks of impersonation over a connection.
  - P2, plan pass at `3ff845638`, `src/kernel/nt/nt_process.c:297-300`
  - Recommendation: Reject non-null SecurityQualityOfService before creation until the handler supports it. In the refusal test, snapshot the thread count before the call and verify that both the count and output handle retain their original values.

- [x] NtQueryTimer overwrites the word after ReturnLength
  - Fixed: it writes 32 bits. The other outputs past the fourth argument were checked against their Windows width; the one other that is wrong, the handle `NtOpenThreadTokenEx` returns, is section 42's.
  - P1, plan pass at `5d42a3c77`, `src/kernel/nt/nt_timer.c:501-504`
  - Recommendation: Use uint32_t for the destination and result, and probe four bytes with ULONG alignment. Add a ring-3 query with a nonzero sentinel immediately after ReturnLength and verify both fields.
- [x] FileBasicInformation reports success for an ignored ChangeTime
  - Moved: section 36 holds it.
  - P2, plan pass at `5d42a3c77`, `src/kernel/nt/nt_file.c:264-272`
  - Recommendation: Support ChangeTime in the filesystem metadata operation or refuse an unsupported nonzero ChangeTime before applying any other fields. Test the return status, status block and queried timestamps.
- [x] NtSetTimer silently drops a requested wake from sleep
  - Moved: section 36 holds it.
  - P2, plan pass at `5d42a3c77`, `src/kernel/nt/nt_timer.c:386-388`
  - Recommendation: Report the unsupported wake request to the caller. If the ordinary timer is still armed, return the native resume-ignored status and test both that status and the resulting timer state.

- [x] Virtual-memory transfers validate the byte-count output after copying
  - Fixed: the place for the count is probed before the copy; a ring-3 test sees nothing copied.
  - P2, plan pass at `13ff42061`, `src/kernel/nt/nt_memory.c:364-371`
  - Recommendation: Probe a non-null done_ptr for sizeof(done) before nt_vm_copy, and retain the fault-safe final write. For both services, verify that an initially unwritable count output leaves a sentinel destination unchanged.
- [x] NtCreateKey publishes a six-argument ABI for a seven-argument service
  - Fixed: it takes seven and reports whether the key is new.
  - P2, plan pass at `13ff42061`, `src/kernel/nt/nt_registry.c:187-192`
  - Recommendation: Add the seventh parameter, probe the optional disposition output before creating the key, and return disp with a guarded 32-bit write. Regenerate the ABI contract and verify that creating then reopening the same key reports distinct dispositions through ring 3.

- [x] A native NtReadFile call can report success without reading
  - Moved: section 35 gives every service with a signature of its own the native one.
  - P2, plan pass at `f8dcd8736`, `src/kernel/nt/nt_syscall.c:435-451`
  - Recommendation: Give the native entry its documented nine parameters and translate them into the internal read operation. Add a checked ring-3 read from a nonempty file that verifies the returned bytes and I/O status block.
- [x] NtQueryDirectoryObject still packs two native arguments into one slot
  - Moved: section 35 gives every service with a signature of its own the native one.
  - P2, plan pass at `f8dcd8736`, `src/kernel/nt/nt_namespace.c:280-289`
  - Recommendation: Accept ReturnSingleEntry and RestartScan separately, with Context and ReturnLength in slots six and seven. Regenerate the contract and exercise two successive single-entry queries through a checked seven-argument stub.

- [x] [plan] Concurrent creation can turn a persistent registry key volatile
  - Moved: the registry has no lock for any caller; 02-kernel-core/TODO-14 section 14 owns it and holds this case.
  - P1, plan pass at `cfd23c219`, `src/kernel/registry.c:1529-1538`
  - Recommendation: Make the registry's synchronized find-or-create operation determine whether this call inserted the final key. Set volatility during insertion and derive Disposition from that same result. Test two creators of the same path with different volatility options and verify the persistent winner survives hive reload.
- [x] [plan] NtCreateKey can return a failure after publishing the key and handle
  - Fixed: a call that has made its change succeeds though a late result cannot be written; the timer and the memory copies too.
  - P2, plan pass at `cfd23c219`, `src/kernel/nt/nt_registry.c:222-232`
  - Recommendation: Keep the initial probe and guarded final write. Once the create succeeds and the handle is published, preserve the successful operation status if the optional Disposition write faults, consistent with the section's accepted late-copy policy. Cover that status and the published handle in a regression.

- [x] NtReadVirtualMemory undercounts a partial copy
  - Fixed: the count is of the bytes that arrived; a ring-3 test counts a part.
  - P2, plan pass at `e05e02d30`, `src/kernel/nt/nt_memory.c:342-350`
  - Recommendation: Preserve the guarded destination copy’s remaining-byte count, add the bytes actually written to done, and return STATUS_PARTIAL_COPY when any bytes reached the destination. Add a ring-3 regression with a destination spanning writable and read-only pages that checks the prefix, status, and fifth-argument count together.

- [x] [plan] A fault within one page can undercount a partial transfer
  - Fixed: the copy says how many bytes did not arrive, and the count leaves out only those.
  - P2, plan pass at `27354be80`, `src/kernel/nt/nt_memory.c:342-353`

- [x] [plan] NtOpenThreadTokenEx writes only four bytes of the returned handle
  - Moved: section 42 gives every call that returns a handle its native width.
  - P2, plan pass at `35bf8552c`, `src/kernel/nt/nt_token.c:200-207`
  - Recommendation: Keep the internal handle allocation at its current width. At the native Ex boundary, probe a UHANDLE-sized destination and copy out the converted UHANDLE. Add a ring-3 regression that prefills all eight bytes and verifies the complete returned value.

- [x] [plan] The timer checkpoint drops the return-status assertion
  - Fixed: section 36's test asserts the status and that the timer is armed.
  - P3, plan pass at `35bf8552c`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1632`
  - Recommendation: Require the section 36 test to assert that NtSetTimer returns exactly STATUS_TIMER_RESUME_IGNORED when wake support is unavailable and independently verify that the ordinary timer is armed.

- [x] A successful file lock can leave the status block reporting failure
  - Rejected: the status block is probed before the lock and written after it; Windows ignores a write that fails then, and so does this
  - P2, round pass at `6b505ce5c`, `src/kernel/nt/nt_file.c:598-607`
  - Recommendation: Make status delivery and acquisition agree, for example by retaining a writable output mapping through completion. Test a protection change between the initial copy and acquisition, checking both the status block and ownership.

- [x] A release-only omission can pass both registration checks
  - Fixed: `ssdt_check_contract` holds every registered service to the contract in every boot, and a boot that differs halts
  - P2, plan pass at `9962fc846`, `scripts/gen-user-abi.py:1616-1626`

- [x] Removing headers before preprocessing can make a valid kernel unbootable
  - Fixed: the generator preprocesses with the real headers; only one the build has not generated yet reads as empty
  - P1, plan pass at `299b48dac`, `scripts/gen-user-abi.py:1593-1597`
  - Recommendation: Preserve the registrar’s actual include and macro context when selecting conditional branches. Add a regression where a real included header disables a fallback registration and assert that the generated contract omits it.

- [x] The flavor sweep ignores which source files each flavor compiles
  - Fixed: each flavor counts only the sources the Makefile builds for it
  - P2, plan pass at `54514a7b2`, `scripts/gen-user-abi.py:1622-1627`
  - Recommendation: Intersect registrar candidates with `make print-kernel-c-srcs` for each flavor before preprocessing. Add a regression where the Makefile omits an entire registrar in one flavor and verify that ABI generation rejects the difference.

- [x] [plan-delivery] File mutation checks rights on a second handle lookup
  - Fixed in part: the rights come from the same lookup of the handle slot as the file, not a second one; pinning the object and grant is section 3 of 02-kernel-core/TODO-05
  - P1, completion pass at `eb896cdd4`, `src/kernel/nt/nt_file.c:309-315`
  - Recommendation: Resolve the file, check its granted access, and acquire an object reference under the same handle-table synchronization. Hold the reference through the mutation. Cover close and slot reuse with a regression that verifies the original file retains its contents.
- [x] [plan-delivery] Registry queries succeed without delivering the requested record
  - Fixed: no buffer where the record fits is an access violation, as Windows's probe makes it
  - P2, completion pass at `eb896cdd4`, `src/kernel/nt/nt_registry.c:64-70`
  - Recommendation: When the supplied capacity can hold the record, require a valid destination and return the guarded copy result. Cover both a zero-capacity sizing request and a null destination with sufficient capacity.
- [x] [plan-delivery] Three specified ring-3 checks are missing
  - Moved: section 39
  - P3, completion pass at `eb896cdd4`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1546-1549`
  - Recommendation: Add the three service-specific cases to the ring-3 suite and expose the volume-query and key-create service numbers through the existing user ABI allowlist.
- [x] [record] The closeout claims fault-safe delivery for job replies that still use raw copies
  - Fixed: the record says the job payload is section 6's
  - P3, completion pass at `eb896cdd4`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1441-1442`
  - Recommendation: Narrow the job claim to the fifth-argument ReturnLength and cross-reference section 6 for the remaining payload copies.
- [x] [record] The timer closeout contradicts the recorded handle-width deferral
  - Fixed: the record names the handle width, held by section 42 since the split
  - P3, completion pass at `eb896cdd4`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1546-1547`
  - Recommendation: State the verified timer width and identify the handle-width exception already assigned to section 35.

- [x] File mutation still uses an unpinned object and independently sampled rights
  - Moved: 02-kernel-core/TODO-05 section 3 (item: "Add `ObpReferenceObjectByHandle(...)` primitive"), which owns pinning a handle's object and grant for every caller; `nt_file_set_info` is named there
  - P1, reconciliation pass at `94393a9fe`, `src/kernel/nt/nt_file.c:49-59`
  - Recommendation: Resolve type and granted access under handle-table synchronization and acquire a reference that keeps the file backing valid through mutation. Exercise concurrent close and reuse with a restricted handle and verify that the original contents survive.
- [x] Overlapping registry outputs can erase ResultLength on success
  - Rejected: Windows writes ResultLength and the record in turn and does not refuse an overlap, as with ReturnLength in PreviousState
  - P2, reconciliation pass at `94393a9fe`, `src/kernel/nt/nt_registry.c:64-71`
  - Recommendation: When both outputs will be written, reject overlap between the four-byte length and the actual record extent before writing either. Preserve the existing short-buffer sizing path and test exact and partial overlap.
- [x] Section 39 exceeds the recorded eight-item split
  - Fixed: the registry query costs are section 40
  - P3, reconciliation pass at `94393a9fe`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1733-1742`
  - Recommendation: Split the follow-up by subject as Q130 specifies. Update the implementation order, both plan rows and the section 34 move references together.
- [x] Section 37 records a review finding as moved to itself
  - Fixed: the disposition is in section 34; the work stays in section 37
  - P3, reconciliation pass at `94393a9fe`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1702-1705`
  - Recommendation: Move the checked disposition back to section 34, retain the open work in section 37 and refresh both plan counts.
- [x] The registry checklist still schedules a child-handle allocation fix already present
  - Fixed: that item is closed; the second lookup by name is section 40
  - P3, reconciliation pass at `94393a9fe`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:721`
  - Recommendation: Close the transient-handle item with a reference to reg_query_child_full_info and point remaining enumeration work to its section 39 item.
- [x] An event wake makes a suspended thread runnable
  - Moved: §37
  - P2, round pass at `7144c563f`, `src/kernel/nt/nt_process.c:463-467`
  - Recommendation: Track suspension independently from wait completion. A satisfied wait should remain recorded while the thread is suspended, and the last resume should make it runnable only if its wait has completed. Test both event-signal and final-resume orderings.

- [x] The suspension finding inherited the registry finding’s evidence
  - Fixed: each citation sits under its own finding
  - P3, reconciliation pass at `be6b9e9a3`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1663-1670`
  - Recommendation: Move the P3 citation and its original recommendation immediately below the child-handle disposition at line 1664. Keep §40 as the current destination in that disposition.
- [x] The registry roadmap still describes the retired child-handle path
  - Fixed: the TODO-14 item names `reg_query_child_full_info` and section 40
  - P3, reconciliation pass at `be6b9e9a3`, `todo/02-kernel-core/TODO-14-registry-completion.md:276`
  - Recommendation: Keep the KeyNodeInformation implementation item open. Correct its description of KeyFullInformation to name the direct metadata helper and point the remaining second-lookup work to TODO-12 §40.

---

## 35. Review follow-up: Native signatures of the file services

> **Spawned-by:** §34 (review)

> **User impact:** a Windows program that imports one of these from ntdll passes its arguments in places the kernel does not read, so a read can report success with nothing read.

Section 34 counts and delivers the arguments each handler takes. Some handlers take fewer than the native service: they were written when only registers arrived, and pack, drop or reorder the rest. This section builds the Windows behaviour for the file services and the directory-object query; thread and process creation are section 41, handle widths and the other services section 42. Not here: the section view calls (section 3), replacing a file by rename (section 6), the rights of a thread handle (-> XREF: `02-kernel-core/TODO-05-object-manager.md` section 9).

- [x] `NtReadFile` and `NtWriteFile` take the native nine (`nt_syscall.c`); `ByteOffset` -2 is the handle position, -1 on a write the end; ring 3 reads and writes
- [x] `NtCreateFile` takes its eleven, `NtOpenFile` its six; masks are checked, an EA buffer is `STATUS_EAS_NOT_SUPPORTED`; share and attributes act in storage TODO-04 section 19
- [x] `NtQueryDirectoryFile` takes its eleven; the first call's `FileName` (NULL too) is kept on the file object through restarts and filters with `*`, `?`, `<`, `>`, `"`
- [x] `NtLockFile` takes its ten and `NtUnlockFile` its five, shared and exclusive, negative ranges refused; ownership by open and key is storage TODO-04 section 20
- [x] ntdll exports `NtOpenFile`, `NtQueryDirectoryFile`, `NtLockFile` and `NtUnlockFile` (`pe.c`); callable ntdll stubs are `12-user-platform-sdk/TODO-04` section 1
- [x] Each takes an `Event` (`nt_io_completion_begin`/`_end`, `nt_sync.c`): checked, cleared, set at completion; an APC is `STATUS_NOT_SUPPORTED` until storage TODO-05 section 9
- [x] `NtQueryDirectoryObject` takes its seven; two single-entry queries return two different entries, from ring 3 too
- [x] Commit: `"kernel: nt -- the native signatures of the file services"`

**Test checkpoint:** each call is made from ring 3 with its native arguments; its result, its outputs and the words beside them are asserted.

> **Test runner:** `bash scripts/test.sh SUITE=fs` runs the seventeen `NT file:` suites in `src/kernel/test/test_nt_file_native.c`; `test_fileio.exe` makes the ring-3 calls (Read with a Key, Write, Create, a file made, written, read and deleted, Open, the directory query, Lock, Unlock, the APC and bad-Key refusals, the directory-object query).

> **Notes:**
> - The file services take Windows' native arguments; the kernel `Zw` wrappers pass them through `zw_dispatch_words` (`zw_dispatch` for six or fewer), the kernel tests through `ssdt_dispatch_words` or `ssdt_dispatch`.
> - `nt_io_completion_begin`/`_end` own the `Event` of a native I/O call; every call completes before it returns, so the event is set on return.
> - The directory search expression lives on `FILE_OBJECT.search_expr`, set once by compare-and-swap and freed with the file object.
> - Every write, append and truncate of a node holds its `write_lock` (`vfs_write_begin`/`_held`/`_end` for a multi-chunk write), so an append and an extending write never share an offset; a read that ends in `STATUS_END_OF_FILE` leaves the handle where it was.
> - Caller memory is copied by previous mode (`nt_get`/`nt_put`) through a kernel bounce buffer of at most 64 KiB a chunk; `IoStatusBlock`, handles, `OBJECT_ATTRIBUTES` and names are never dereferenced in place, by-name services included.
> - Queries through one directory handle are serialised (`nt_dir_query_lock_for`), and each entry is copied once through `vfs_readdir_entry` (IXFS under its volume lock), which tells a read failure (`STATUS_IO_DEVICE_ERROR`) from the end.
> - A handle's position is chosen, used and advanced under its file object's `pos_lock` (taken before the node's `write_lock`).
> - A call that takes an Event proves all of its caller memory first (`nt_io_prepare`, `nt_dir_prepare`, NtLockFile): a status block is required, a source is read-touched (`ProbeForReadTouch`), a destination write-touched, FileName captured.
> - Decisions and their reversal costs: `todo/answers.md` Q131, Q133 to Q137 and Q139.
> - Not here: share and attribute effects (storage TODO-04 section 19), lock ownership by open and key (section 20), APC delivery (storage TODO-05 section 9), the FAT32 and NTFS driver fixes of round 3 (storage TODO-04 section 21, storage TODO-02 section 7, Q138).


> **Verified:** 2026-12-12 | code and record at `f4322608e` | 51/51 items | build OK | tests 42012 kernel + 17 user PASS | boot matrix 50/50 legs PASS
> **Quality reviewed:** 2026-12-12 | Astra, 25 passes (plan, round, performance, completion, reconciliation) | performance clean at `f4322608e`; last reconciliation P3, its two test findings and the round's in section 43 | scope: kernel-code-quality

- [x] Passing native FileAttributes to IXFS set_attr overwrites inode permissions
  - P1, plan pass at `70184f215`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1699`
  - Recommendation: Define the native attribute contract at the filesystem boundary. Preserve IXFS mode bits, implement the supported attributes, and reject unsupported requests before destructive supersede work. Verify both attributes and permissions after reopening the file.
  - Moved: storage TODO-04 section 19 owns the `set_attr` contract; section 35 does not call `set_attr`.
- [x] A granted byte-range lock still permits conflicting writes
  - P1, plan pass at `70184f215`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1701`
  - Recommendation: Track file-object identity with process and key, enforce overlapping locks on actual reads and writes, and release locks when their owning open is cleaned up. Test a second open in the same process, a conflicting write with unchanged file contents, and the shared holder's own write.
  - Moved: storage TODO-04 section 20 (lock owned by the open and key, enforced on reads and writes).
- [x] Share reservations can be lost on close or bypassed by simultaneous opens
  - P2, plan pass at `70184f215`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1699`
  - Recommendation: Reserve a share slot atomically against a stable file identity, retain that exact reservation with the open, and release it on final close or rollback. Propagate STATUS_SHARING_VIOLATION through the handle helper. Test reverse close order and simultaneous exclusive opens.
  - Moved: storage TODO-04 section 19. Section 43 delivered the explicit share mask (`VFS_O_SHARE_EXACT`, zero shares nothing) through both handlers; the one-step reservation stays in section 19.
- [x] Native desired access is mistranslated before the share check
  - P2, plan pass at `70184f215`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1699`
  - Recommendation: Map generic and specific desired-access rights to the native read, write and delete sharing categories. Keep metadata-only access distinct. Test FILE_WRITE_DATA, FILE_APPEND_DATA, DELETE and an attributes-only open against existing share reservations.
  - Moved: storage TODO-04 section 19.
- [x] A separate stat cannot determine which caller created the file
  - P2, plan pass at `70184f215`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1699`
  - Recommendation: Carry the disposition into the filesystem's serialized create/open operation and return the actual action taken. Use that result for IOSB.Information and attribute application. Race two FILE_CREATE calls and require one success and one STATUS_OBJECT_NAME_COLLISION.
  - Moved: storage TODO-04 section 19; the existing probe stays as it is until then.
- [x] RestartScan must retain the first search expression
  - P2, plan pass at `70184f215`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1700`
  - Recommendation: Capture the expression once per file object, including an initial NULL. Coordinate first capture with cursor initialization. Test that restarting with a different expression returns the first match of the original expression.
  - Fixed in the plan: the first call's expression, NULL included, is kept for the handle through restarts.
- [x] The ring-3 checkpoint bypasses the ntdll import path named in the user impact
  - P2, plan pass at `70184f215`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1706`
  - Recommendation: Keep the direct-call ABI tests and verify the named services through a PE import fixture. If callable ntdll imports belong to the runtime roadmap, identify that dependency and limit section 35's completion claim to the syscall boundary.
  - Fixed in part: the four missing names join the ntdll export table; callable stubs are `12-user-platform-sdk/TODO-04` section 1, and section 35 claims the syscall boundary only.

- [x] Shared-handle writes still select the same offset
  - P1, round pass at `ebf42ac5a`, `src/kernel/nt/nt_syscall.c:448-456`
  - Fixed: `FILE_OBJECT.pos_lock` held across choosing, using and storing the position (Q137); test `two handles of one file share one position`.
- [x] FAT32 can replace a live cluster chain after a transient read failure
  - P1, round pass at `ebf42ac5a`, `src/kernel/fs/fat32/fat32_ops.c:305-317`
  - Fixed: checked chain walks and `fat32_extend_chain`; owned by storage TODO-04 section 21 (Q138).
- [x] FAT32 directory refresh can redirect an existing file handle
  - P1, round pass at `ebf42ac5a`, `src/kernel/fs/fat32/fat32_dir.c:804-843`
  - Fixed: `finddir` nodes live in `open_files[]`, apart from the listing; storage TODO-04 section 21.
- [x] FAT32 still converts failed directory chain reads into exhaustion
  - P2, round pass at `ebf42ac5a`, `src/kernel/fs/fat32/fat32_dir.c:856-865`
  - Fixed: the listing walk returns an error on an unreadable FAT; storage TODO-04 section 21.
- [x] NTFS still reports an incomplete index walk as successful
  - P2, round pass at `ebf42ac5a`, `src/kernel/fs/ntfs/ntfs_io.c:1037-1040`
  - Fixed: a missing allocation, run map or INDX buffer fails the walk; storage TODO-02 section 7.
- [x] NTFS metadata lookup can overwrite the directory being enumerated
  - P2, round pass at `ebf42ac5a`, `src/kernel/fs/ntfs/ntfs_vfs.c:239-251`
  - Fixed: the pool never reuses a held node, the searched directory or a held node's parent; storage TODO-02 section 7.
- [x] Read and write completion can succeed without delivering the status block
  - P2, round pass at `ebf42ac5a`, `src/kernel/nt/nt_syscall.c:201-217`
  - Fixed: `nt_io_prepare` checks the status block and buffer before the Event is taken. A block another thread unmaps during the transfer is not written and the call returns what it did, as NT's I/O completion does.
- [x] A failed FAT32 write past EOF can still extend the file
  - P2, round pass at `ebf42ac5a`, `src/kernel/fs/fat32/fat32_ops.c:358-364`
  - Fixed: the size grows only by bytes stored; storage TODO-04 section 21.

- [x] Missing transfer arguments still produce successful completion
  - P2, plan pass at `443d68c8b`, `src/kernel/nt/nt_syscall.c:751-755`
  - Recommendation: Enforce the required native read/write arguments in nt_io_prepare before taking the Event. Add independent regression cases for a missing status block and a missing nonzero-length buffer, asserting failure, unchanged Event state and unchanged file position.
  - Fixed: `nt_io_prepare` refuses a missing status block, or a missing buffer for a nonzero Length, before the Event is taken; a zero Length needs none.

- [x] Concurrent FILE_CREATE calls can both report creation
  - P2, plan pass at `7ca2a9a19`, `src/kernel/nt/nt_syscall.c:297-341`
  - Recommendation: Carry the exclusive-create disposition into the serialized filesystem operation and return its actual action. Race two FILE_CREATE calls and require exactly one creation and one STATUS_OBJECT_NAME_COLLISION.
  - Moved: storage TODO-04 section 19 (item: "The filesystem create/open takes the disposition and reports what it did" at line 517); the VFS has no exclusive create to carry it yet.
- [x] The Event regression never independently tests buffer refusal
  - P3, plan pass at `7ca2a9a19`, `src/kernel/test/test_nt_file_native.c:974-989`
  - Recommendation: Exercise read and write with a valid writable user-mode status block, an invalid non-null buffer and an initially clear Event. Assert refusal, unchanged Event state, unchanged position and unchanged file contents independently for each call.
  - Fixed: `test_fileio` makes a clear Event and refuses a write from, and a read into, a kernel buffer with a writable status block; the Event stays clear (red-first: fails with the Event taken first).

- [x] An unmapped write source passes preparation and signals the Event
  - P2, plan pass at `52d1dcf05`, `src/kernel/nt/nt_syscall.c:756-759`
  - Recommendation: Establish readability of every source page with fault-recoverable user reads before taking the Event, retaining guarded copies during transfer. Add ring-3 regressions for an unmapped first page and an unmapped later chunk, checking the Event, status block, position and file contents.
  - Fixed: `ProbeForReadTouch` reads one byte of every source page through the guarded copy before the Event; ring-3 tests refuse a source that ends in, or starts in, a NOACCESS page.
- [x] Directory queries take the Event before validating their outputs
  - P2, plan pass at `52d1dcf05`, `src/kernel/nt/nt_syscall.c:1287-1293`
  - Recommendation: Require and probe the directory query status block and output buffer before taking the Event. Add independent ring-3 refusal tests with a clear Event and verify that the next valid query still returns the original first entry.
  - Fixed: `nt_dir_prepare` requires and proves the status block and output buffer and captures FileName before the Event; ring-3 tests refuse each, and the next query still finds the first entry.

- [x] Directory metadata read failures produce successful records with fabricated zero sizes
  - P2, plan pass at `a43d54314`, `src/kernel/nt/nt_syscall.c:993-999`
  - Recommendation: Return checked metadata with the directory entry under the filesystem's enumeration lock, or provide a status-bearing metadata lookup. Propagate storage failures without consuming the affected entry. Add a regression that fails the metadata read after successful entry retrieval.
  - Fixed: a failed finddir or stat stops the batch before the entry, which is not consumed; "a directory read failure is never a record" (red-first 8 FAIL).
- [x] Multi-entry enumeration suppresses a later directory read failure
  - P2, plan pass at `a43d54314`, `src/kernel/nt/nt_syscall.c:1126-1139`
  - Recommendation: Handle dir_error independently of entries_written. Preserve a retryable cursor and define consistent output and Information semantics for a failed batch. Add a multi-entry regression that injects a read failure after the first matching record.
  - Kept by design, now tested: the batch returns the entries before the failure and the cursor stays on it, so the next call reports it (NT returns what fits); same test.

- [x] NtCreateFile can truncate a file without a status block
  - P1, plan pass at `d3e27ea96`, `src/kernel/nt/nt_syscall.c:259-265`
  - Recommendation: Require and write-probe the status block before any open or create side effect. Add a ring-3 regression that attempts FILE_OVERWRITE with a null status block and verifies refusal, an unchanged handle slot and intact original contents.
  - Fixed: every file service requires its status block (nt_file_probe, nt_create_file), as on NT; ring-3 FILE_OVERWRITE and query with none are refused, file intact (red-first 5 FAIL).
- [x] Healthy IXFS directories can permanently stall enumeration at the vnode limit
  - P2, plan pass at `d3e27ea96`, `src/kernel/nt/nt_syscall.c:998-1004`
  - Recommendation: Return checked metadata from the IXFS enumeration operation using the inode it already reads, without allocating a persistent vnode for every listed child. Exercise an IXFS directory exceeding 128 live entries and verify complete enumeration, while retaining the injected read-failure tests.
  - Fixed: struct vfs_dirent carries the entry's stat (has_stat); IXFS fills it from the inode it reads, FAT32 from its record; the NT listing takes no vnode. Tested with all 128 slots held (red-first).
- [x] Later FileName values can incorrectly reject an established directory search
  - P2, plan pass at `d3e27ea96`, `src/kernel/nt/nt_syscall.c:1299-1304`
  - Recommendation: Separate caller-memory validation from expression conversion. Apply conversion only when establishing the first search expression, coordinated with the directory query lock. Test a readable non-ASCII replacement on both continuation and restart, retaining the original filter.
  - Fixed: a later FileName is captured as caller memory and converted only when it sets the first expression; the NT file tests pass a non-ASCII and an odd-length one and keep `*.txt`.

- [x] Malformed FileName bypasses the pre-Event memory check
  - P2, plan pass at `d4e8f4d4f`, `src/kernel/nt/nt_file.c:259-268`
  - Recommendation: Separate memory validation from deferred format rejection for malformed nonempty names. Prove the declared character range before returning successful capture while preserving the established expression for readable malformed replacements. Add ring-3 first-query and continuation regressions with an unreadable odd-length Buffer, asserting refusal, unchanged Event and status block, and unchanged enumeration position.
  - Fixed: nt_dir_name_capture proves the declared characters of a malformed or too-long name before the Event; ring-3 first-query and restart with an unreadable odd-length FileName refused untouched (red-first 3 FAIL).

- [x] IXFS read failures still reach NtReadFile as normal EOF
  - P2, plan pass at `e83cedd1d`, `src/kernel/fs/ixfs/ixfs_ops.c:73-96`
  - Recommendation: Preserve the block-read failure in ixfs_file_read and return a negative error when no bytes were transferred. Preserve valid partial progress when appropriate. Add a fault-injection regression using the existing IXFS failing-read fixture and verify NtReadFile returns STATUS_IO_DEVICE_ERROR, reports zero bytes and leaves the handle position unchanged.
  - Fixed: IXFS and FAT32 reads return -1 when the first block or cluster cannot be read (bytes before it still arrive); NtReadFile then gives IO_DEVICE_ERROR, 0 bytes, position kept (red-first 3 + 1 FAIL). NTFS already did.

- [x] A failed IXFS cache refill can corrupt an unrelated cached block
  - P1, plan pass at `7e13ee3c6`, `src/kernel/fs/ixfs/ixfs_core.c:152-157`
  - Fixed: ixfs_read_block unnames the victim slot before the disk read and names the new block only after it arrived; test with a full cache and a device that copies a sector then fails (red-first 1 FAIL).
- [x] Ring-3 refusal regressions do not verify the shared file position
  - P3, plan pass at `7e13ee3c6`, `user/test/test_fileio.c:312-361`
  - Recommendation: Query FilePositionInformation before and after each refused transfer with a valid status block, and compare all five original bytes after the refusal cases.
  - Fixed: the refused transfers run at the handle position (no ByteOffset), FilePositionInformation is compared before and after, and all five bytes are checked.

- [x] Zero-length transfers report success before validating the handle
  - P2, plan pass at `33dab0e97`, `src/kernel/nt/nt_syscall.c:448-451`
  - Recommendation: Resolve the handle and validate the operation before the zero-length success path in both handlers. Retain the optional buffer for zero-length transfers and add closed-handle regressions for reads and writes.
  - Fixed: nt_read_file and nt_write_file check the handle and its access before the zero-length success; kernel (Event handle) and ring-3 (closed handle) tests (red-first 2 + 2 FAIL).
- [x] Refusal regression checks position only after the group of transfers
  - P3, plan pass at `33dab0e97`, `user/test/test_fileio.c:322-360`
  - Recommendation: Capture a known position before the first refusal and assert it immediately after each refused read and write with a valid status block. Keep the final five-byte content check.
  - Fixed: the position is read before the first refusal and compared after each refused read and write, all at the handle position.

- [x] Premature FAT32 chain termination still appears as normal EOF
  - P2, plan pass at `1327f602f`, `src/kernel/fs/fat32/fat32_ops.c:190-199`
  - Recommendation: Treat premature EOC or a free cluster inside the recorded file length as an I/O failure when no bytes were transferred. Preserve partial progress otherwise. Extend the existing two-cluster regression with a premature EOC and verify the native status, zero Information and unchanged position.
  - Fixed: a FAT32 read inside the recorded size that moved no byte (chain ended or free) returns -1, which NtReadFile reports as IO_DEVICE_ERROR with the position kept (tested via IXFS); premature-EOC regression (red-first 1 FAIL).

- [x] NtOpenFile regression discards its status-block result
  - P3, plan pass at `85d0ad2ae`, `user/test/test_fileio.c:412-418`
  - Recommendation: Immediately after NtOpenFile, assert the status block reports STATUS_SUCCESS and FILE_OPENED, verify both surrounding guard words, and guard the returned handle independently.
  - Fixed: test_fileio asserts NtOpenFile status block (SUCCESS, FILE_OPENED), its guard words and guard words around the handle.

- [x] [plan-delivery] Successful transfers can still lose their status block
  - P2, completion pass at `c4a6ee52a`, `src/kernel/nt/nt_syscall.c:199-218`
  - Recommendation: Propagate final status-block copy failures through the completion helpers, preserve actual transfer progress, and add a regression covering a status block that becomes unavailable after preparation.
  - Rejected: NT's I/O completion writes the status block under an exception handler and the call keeps its status when that write faults; a block unmapped mid-transfer changes nothing the call did. Recorded on the earlier finding and in `nt_iosb`.
- [x] [plan-delivery] Directory enumeration consumes entries before delivering them
  - P2, completion pass at `c4a6ee52a`, `src/kernel/nt/nt_syscall.c:1343-1361`
  - Recommendation: Keep the proposed cursor separate from the committed cursor and publish it under the query lock only after successful output delivery. Test a failed delivery followed by a retry through the same file object.
  - Fixed: the copy to the caller runs under the query lock and a failed copy puts the cursor back; red-first, a retry after a failed delivery returns the lost entry.
- [x] [plan-delivery] Ring-3 assertions do not cover every promised output
  - P3, completion pass at `c4a6ee52a`, `user/test/test_fileio.c:646-675`
  - Recommendation: Guard each independent output, reset sentinels before each call, and assert both directory-object outputs on both calls, lock and unlock Information, and directory-file IOSB.Status.
  - Fixed: `test_fileio` guards Context and ReturnLength of both directory-object queries, asserts lock and unlock Information and the directory query's Status.
- [x] [record] Section 35 is marked complete without matching verification or review stamps
  - P3, completion pass at `c4a6ee52a`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:100-108`
  - Recommendation: Reconcile the section statuses with the actual completion evidence, update the suite count to sixteen, and record candidate-bound verification and review results when available.
  - Fixed: the stamps come with this section's review commit, as for every section; the runner note counts seventeen suites; section 43's row is `[/]` until its review.
- [x] [record] The master service registry still describes superseded argument layouts
  - P3, completion pass at `c4a6ee52a`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:366-381`
  - Recommendation: Synchronize the registry with the native argument positions and shared-lock support. Reconcile the earlier caller-memory items against the implemented helpers while retaining genuinely unresolved completion work.
  - Fixed: sections 5, 6, 13 and 17 describe the native arguments and shared locks; the three caller-memory items of section 6 are done by section 35.
- [x] [record] Follow-up ownership and dispatch references are stale
  - P3, completion pass at `c4a6ee52a`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1713-1722`
  - Recommendation: Describe the two dispatch paths accurately, correct the disposition and handle-width references, and record the implemented first-expression conversion fix alongside its finding.
  - Fixed: the notes name both dispatch paths, the disposition item is at line 517, handle widths are section 42's, and the later-FileName finding records its fix.

- [x] The directory-object regression accepts an empty second entry
  - P3, reconciliation pass at `f19e0a9d3`, `user/test/test_fileio.c:666-684`
  - Recommendation: Require both returned names to be nonempty and distinct. Reset and verify the adjacent row sentinel on both queries.
  - Fixed: both names must be non-empty and differ, and the second query is also checked to leave the next row alone.
- [x] Section 6 still contradicts the repaired native argument registry
  - P3, reconciliation pass at `f19e0a9d3`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:377-395`
  - Recommendation: Update the remaining ByteOffset reference to argument eight, distinguish historical behavior from current behavior, and reconcile the deferral note with the completed items and documented completion exception.
  - Fixed: ByteOffset is the eighth argument, the bounce-buffer note is marked as the state before section 35, and the notes say the four items are done.
- [x] Directory flags and handle-width ownership still have stale references
  - P3, reconciliation pass at `f19e0a9d3`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1245-1246`
  - Recommendation: Correct the directory argument positions and the remaining section 34 resolution note at line 1654. Preserve historical review recommendations verbatim.
  - Fixed: ReturnSingleEntry and RestartScan are the ninth and eleventh arguments; the timer note names section 42 for the handle width.
- [x] Failed fixture creation bypasses cleanup in the new retry regression
  - P3, reconciliation pass at `f19e0a9d3`, `src/kernel/test/test_nt_file_native.c:764-768`
  - Recommendation: Track successful fixture creation and route partial setup failures through cleanup that removes only entries created by this invocation.
  - Fixed: the test removes exactly what it made, on every path.


---

## 36. Review follow-up: NT service options, ALPC waits and timers

**Release:** 1

> **Spawned-by:** §34 (review)

> **User impact:** a program that asks for one of these options is told it worked when nothing was done; a program that waits for a message with a timeout can wait far past it, and a named timer that one program closes while another sets it may never fire.

The first four items: these handlers take an option and drop it, and this section builds the Windows behaviour. The wait and timer items: a first attempt at all of these was made and taken back in section 34 (`1fbf6c00b`, `f01d72113`); its two reviews say what it missed.

  - Fixed: nt_dir_name_capture proves the memory before the Event; only the query that sets the expression converts it. Non-ASCII and odd-length later names tested (red-first 5 FAIL).
- [ ] `FileBasicInformation` sets and returns `ChangeTime`: IXFS stores it and moves it with every change to a file; FAT has no field for it on disk, so there it follows the write time
- [ ] `NtSetTimer` with `ResumeTimer` arms a timer that wakes the machine (-> XREF: `02-kernel-core/TODO-26-power-management.md` section 13); until that section is built it arms it and returns `STATUS_TIMER_RESUME_IGNORED`
- [ ] `NtTraceControl` reports the bytes it wrote through `ReturnLength`
- [ ] `NtLockFile` with `FailImmediately` FALSE waits for a conflicting range to be unlocked instead of returning `STATUS_LOCK_NOT_GRANTED` (-> XREF: section 35)
- [ ] An ALPC receive or accept ends at its timeout however often it is woken with nothing to take, and takes no message that came later: one end for the whole wait, looked at before the event on every retry
- [ ] Closing the last handle of a named timer cannot cancel it after another process has opened and set it
  - `ObpFreeHandle` (`src/kernel/ob/handle_table.c`) decides on the last close and calls `on_close` with no lock held, and `timer_on_close` writes the timer after `nt_timer_detach` has let its lock go
- [ ] Many timers due at once do not hold the timer lock while all their waiters are woken; a timer set again or cancelled meanwhile is still signalled before that or not at all
- [ ] Commit: `"nt: an option asked for is done, a wait ends when it should and a timer fires"`

**Test checkpoint:** each call is made with the option set; its status is asserted, and what it did is read back. While a timer cannot wake the machine, `NtSetTimer` returns exactly `STATUS_TIMER_RESUME_IGNORED` and the timer is armed. A receive of 100 ms on an empty port whose event another thread keeps signalling times out on time. A named timer is opened and set between the last close and its callback, and fires.

---

## 37. Review follow-up: Thread lifetime

**Release:** 1

> **Spawned-by:** §34 (review)

> **User impact:** a thread that a debugger or a program has suspended runs anyway, as soon as what it was waiting for happens.

How a thread is made, suspended and ended, beyond its argument counts. Ending one inside a kernel call is `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md` section 15.

- [ ] A thread suspended while it waits stays suspended when its wait ends, and the last resume runs it only once the wait is over
  - `NtSuspendThread` and a wait both use `THREAD_BLOCKED`, and `task_wake_thread` does not look at `suspend_count`
- [ ] A boot does not run out of task slots: the test boot now and then logs `task_create: max tasks reached` at its end, so find which ended tasks keep their slot
- [ ] Once ended tasks give back their slots, the user-mode file test makes the restricted DELETE-only open through ring-3 dispatch and the harness sees its task end on the pledge violation (XREF: section 44, `user/test/test_fileio.c` part 1e)
- [ ] Making a thread with a large stack does not hold up the suspend, resume or end of another thread of the process
  - the stack is found, cleared and mapped under the process thread lock (performance pass at `6bae9cc0c`, P2)
- [ ] Commit: `"sched: a suspended thread stays suspended"`

**Test checkpoint:** a thread waits on an event and is suspended; the event is signalled and the thread does not run; it is resumed and runs. A second one is resumed first, and runs only once its event is signalled.

---

## 39. Review follow-up: Costs of a native call and ring-3 checks

**Release:** later

> **Spawned-by:** §34 (review)

> **User impact:** nothing a user sees today; each native call and token adjustment does a little more work than it needs (performance pass at `a8b7d0951`, all P3).

- [ ] A checked call of four arguments or fewer builds no 17-word array and no stack frame: `nt_syscall`/`nt_int2e` pick a register-only form from `ARGC_SSDT_*`, and a wider call's array is its own size
- [ ] Group adjustment checks a request once under the adjustment lock, and a reset with no PreviousState allocates nothing
- [ ] Token adjustment write-probes only the bytes of the record it will write, not the whole capacity the caller gave
- [ ] The six-argument kernel entry `ssdt_dispatch` clears no more than six words, and `ssdt_dispatch_words` reads its caller's array instead of copying 17 words
- [ ] Ring-3 tests: a volume query with a bad buffer and with a bad status block, a sentinel after `NtQueryTimer` ReturnLength, and `NtCreateKey` telling a new key from an opened one
- [ ] Disabling a registration helper call leaves the ABI fingerprint unchanged
  - P2, round pass at `7144c563f`, `scripts/gen-user-abi.py:1567-1580`
  - Recommendation: Verify the initialized table against the generated service presence and counts before exposing it to callers, or derive registration and the published contract from one table. Add the conditional helper-call fixture alongside the existing conditional macro fixture.
- [ ] Commit: `"nt: a native call does only the work it needs"`

**Test checkpoint:** the disassembly of a two-argument checked call has no memset and no frame; group and privilege adjustment tests still pass.

---

## 40. Review follow-up: Costs of a registry query

**Release:** later

> **Spawned-by:** §34 (review)

> **User impact:** enumerating a key with thousands of subkeys, as a registry editor or an installer does, takes time that grows with the square of the count (performance passes at `13b7eae8f` and `10117ed61`).

- [ ] `NtEnumerateKey` does not walk the siblings before its index (`nt_registry.c:530-532` via `RegEnumKeyEx`); a full-record sizing call answers from the parent's `child_count`
- [ ] `NtEnumerateKey` fills a full record from the child it selected, not by a second lookup by name (`nt_registry.c:578-581`, `reg_query_child_full_info`)
- [ ] A basic key record (`nt_registry.c:530-532`, `730-734`) and a value query or enumeration that will not fit say their length before reading a time or building the record
- [ ] A kernel test checks the exact `MaxNameLen`, `MaxValueNameLen` and `MaxValueDataLen` of a `NtQueryKey` full record
- [ ] Commit: `"registry: enumeration answers from the index"`

**Test checkpoint:** enumerating every subkey of a key with 2,000 children visits each child a bounded number of times, and the registry suites pass.

---

## 41. Review follow-up: Native signatures of thread and process creation

**Release:** 1

> **Spawned-by:** §35 (split)

`NtCreateThread` and `NtCreateProcess` were written when only registers arrived; a PE program that imports them from ntdll passes eight arguments the handlers do not read in that order.

- [ ] `NtCreateThread` and `NtCreateProcess` take their eight native arguments
- [ ] A PE thread routine gets its argument in RCX, on a stack with a return address and home space, and ends its thread when it returns
- [ ] Commit: `"kernel: nt -- the native signatures of thread and process creation"`

**Test checkpoint:** a ring-3 program creates a thread and a process with the native arguments; the thread sees its argument and its return ends it.

---

## 42. Review follow-up: Handle widths and the remaining native signatures

**Release:** 1

> **Spawned-by:** §35 (split)

A handle is eight bytes in the native ABI, and every registered service must take the argument count and order Windows gives it. Native counts come from a checked-in table generated from a permissive upstream header set, used as an oracle, not vendored.

- [ ] Every call that returns a handle writes all eight bytes the caller gave it (`NtOpenThreadTokenEx` writes four); a ring-3 test fills the place first
- [ ] A host check compares every registered service's argument count with the native table and fails on a difference that is not listed with its reason
- [ ] Every other registered service whose count or order differs from the native one takes the native signature
- [ ] Commit: `"kernel: nt -- handle widths and the remaining native signatures"`

**Test checkpoint:** the host check passes with no unexplained difference, and a ring-3 test sees eight-byte handles from every handle-returning call it makes.

---

## 43. Review follow-up 2: Native signatures of the file services

> **Spawned-by:** section 35 (review)

> **User impact:** Failed FAT mirror update can free a cluster already linked into a file, and the other findings below, stay in the shipped code until this section lands.

Section 35 (Review follow-up: Native signatures of the file services) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] Failed FAT mirror update can free a cluster already linked into a file
  - P1, round pass at `1a67edaaa`, `src/kernel/fs/fat32/fat32_ops.c:25-28`
  - Recommendation: Make link publication distinguish an untouched chain from a partially updated chain. Restore and verify the original link before freeing the allocation, or retain the allocation when rollback cannot be established. Inject a secondary-FAT failure and verify both chains after recovery.
  - Fixed: aeecf0772, fat32_extend_chain frees the cluster only once every FAT copy ends the chain again (recorded in 05-storage-filesystems/TODO-04 section 22)
- [x] Concurrent FAT32 lookups can claim the same open-node slot
  - P1, round pass at `1a67edaaa`, `src/kernel/fs/fat32/fat32_ops.c:477-515`
  - Recommendation: Serialize slot selection, initialization and acquisition of a retained node reference. Coordinate release with the same ownership mechanism. Add a concurrent two-file open regression that verifies independent contents after both writes.
  - Fixed: aeecf0772, slot chosen and filled under vol->lock; the lookup-to-open reference window is the open item of 05-storage-filesystems/TODO-04 section 22 (recorded in 05-storage-filesystems/TODO-04 section 22)
- [x] Truncate-on-open resets the file size after releasing the write lock
  - P1, round pass at `1a67edaaa`, `src/kernel/fs/vfs.c:590-597`
  - Recommendation: Publish the final size inside the locked truncate operation and remove the unlocked assignment. Exercise an actual truncate-on-open racing an extending write followed by an append, verifying the complete resulting contents.
  - Fixed: aeecf0772, vfs_truncate_node publishes the size under the write lock (recorded in 05-storage-filesystems/TODO-04 section 22)
- [x] NTFS still publishes fabricated metadata after a failed child record read
  - P2, round pass at `1a67edaaa`, `src/kernel/fs/ntfs/ntfs_vfs.c:364-423`
  - Recommendation: Return a failed lookup when required child metadata cannot be acquired, or supply checked metadata directly from the directory entry. Inject an MFT read failure for a nonempty child and verify that retry returns that same child with its actual size.
  - Fixed: aeecf0772, finddir fails when the child record cannot be read (recorded in 05-storage-filesystems/TODO-04 section 22)
- [x] FAT32 open nodes lose the parent required for delete-on-close
  - P2, round pass at `1a67edaaa`, `src/kernel/fs/fat32/fat32_ops.c:498-515`
  - Recommendation: Retain a stable parent for the lifetime of the open node or implement final deletion through its retained directory identity. Test final-close deletion in both the root and a nested directory after unrelated directory lookups.
  - Fixed: aeecf0772, node.parent set; a held node keeps its directory slot (recorded in 05-storage-filesystems/TODO-04 section 22)
- [x] A full NTFS node pool stalls an otherwise healthy directory listing
  - P2, round pass at `1a67edaaa`, `src/kernel/fs/ntfs/ntfs_vfs.c:297-303`
  - Recommendation: Populate checked NTFS directory metadata without consuming an open-node slot. Hold all pool slots during a real extended directory query and verify enumeration through exhaustion and restart.
  - Fixed: aeecf0772, readdir fills vfs_dirent.st from the index, no pool node (recorded in 05-storage-filesystems/TODO-04 section 22)

- [x] [P3, section 35 reconciliation] Adjacent-row assertions cannot detect zero-filled overwrites
  - P3, reconciliation pass at `f4322608e`, `user/test/test_fileio.c:658-674`
  - Recommendation: Initialize the adjacent row with a nonzero pattern before each query and verify every byte remains unchanged afterward.
  - Fixed: the next row is filled with 0x5C before both queries and every byte is checked after each.
- [x] [P3, section 35 reconciliation] Fixture cleanup failures remain silent
  - P3, reconciliation pass at `f4322608e`, `src/kernel/test/test_nt_file_native.c:788-794`
  - Recommendation: Check each attempted removal, continue cleanup after failures, and report any failed removal through the test harness.
  - Fixed: each removal the test makes is asserted to succeed.
- [x] A kept FileName format status is always reported as a failure (`nt_dir_name_expr`; clang-analyzer, push gate)

- [x] A failed delete-on-close open can delete an existing file
  - P1, plan pass at `2e50fcfa3`, `src/kernel/fs/vfs.c:564-574`
  - Recommendation: Publish delete-on-close only after the open succeeds, with synchronized rollback for every subsequent acquisition failure. Test a fifth open against the four-slot limit and verify the file survives.
  - Fixed: `vfs_open` marks the node only once the open has succeeded (red-first: "VFS: a failed delete-on-close open deletes nothing")
- [x] Final close releases the FAT32 parent before unlinking
  - P1, plan pass at `2e50fcfa3`, `src/kernel/fs/vfs.c:617-628`
  - Recommendation: Keep the child and its directory identity reserved through final unlink and backend close. Coordinate final release with FAT32 slot selection and exercise concurrent directory-slot eviction during close.
  - Fixed: `vfs_close` unlinks while the closing handle still holds the node, then drops the reference (red-first, same test)
- [x] FAT32 rename and listing-ownership (P1) and three backend test findings (P3) of the plan pass moved to 05-storage-filesystems/TODO-04 section 22
- [x] Mixed-access raw closes stranding share slots (P2, plan pass 5) moved to 05-storage-filesystems/TODO-04 section 22
- [x] Exclusive creation acquiring a replacement made between create and lookup (P1, plan pass 6, SMP) moved to 05-storage-filesystems/TODO-04 section 22
- [x] A backend lookup failure reported as a missing file (P2, plan pass 11) moved to 05-storage-filesystems/TODO-04 section 22
- [x] Exclusive creation in the drivers (IXFS create of an existing name succeeds, P1; FAT32 reports it as a plain failure, P2; plan pass 12) moved to 05-storage-filesystems/TODO-04 section 22

- [x] Failed native handle allocation still deletes the file
  - P1, plan pass at `dc4894731`, `src/kernel/fs/vfs.c:595-600`
  - Recommendation: Commit the delete disposition only after successful handle acquisition and delivery, or provide a rollback close that cancels this request while preserving any earlier disposition. Test object allocation failure, handle-table exhaustion and failed handle delivery.
  - Fixed: delete-on-close is the handle's, applied by `vfs_close_as` at its close; a failed allocation or delivery withdraws it first (red-first: "NT file: an undelivered delete-on-close open deletes nothing"). Superseded by the two-step open: `vfs_commit_open` applies it after delivery and `vfs_close_slot` releases the exact slot.
- [x] Failed truncate-on-open leaves an existing handle's share entry stranded
  - P2, plan pass at `dc4894731`, `src/kernel/fs/vfs.c:574-591`
  - Recommendation: Preserve existing handle bookkeeping across failed backend opens and truncations. Associate close with the acquired slot or restore the previous flags on rollback. Add a regression that repeats the mixed-access failure and verifies all slots are reusable.
  - Fixed: a failed open restores the node's flags, and a native handle closes its own entry by its access (red-first, "VFS: a failed delete-on-close open deletes nothing"). Superseded by the two-step open: `vfs_commit_open` applies it after delivery and `vfs_close_slot` releases the exact slot.
- [x] FAT32 slot can be recycled before backend close
  - P2, plan pass at `dc4894731`, `src/kernel/fs/vfs.c:630-634`
  - Recommendation: Keep the closing reference until the backend close callback returns, save its result, then release the reference. Exercise slot eviction between unlink and backend close and verify that the original callback runs exactly once.
  - Fixed: `vfs_close_as` drops the reference after the driver's close returns (red-first, same VFS test). Now `vfs_release` does it.

- [x] Failed native handle allocation still truncates existing files
  - P1, plan pass at `2e2e98fbc`, `src/kernel/ob/ob_file.c:109-115`
  - Recommendation: Reserve the resources required to return the native handle before destructive truncation and coordinate delivery with the commit. Add failure-injection tests using a nonempty file and verify its original bytes survive.
  - Fixed: redesign (open in two steps): `vfs_open_node` truncates and marks nothing; `vfs_commit_open` runs once the handle exists, and in NtCreateFile once it is delivered
- [x] Deferring delete disposition until close admits new writers whose data is subsequently deleted
  - P1, plan pass at `2e2e98fbc`, `src/kernel/fs/vfs.c:600-603`
  - Recommendation: Publish the pending disposition when the native open commits successfully. Track the requesting open separately so rollback cannot cancel an earlier disposition. Test a second ordinary open and DeletePending before closing the requesting handle.
  - Fixed: redesign (open in two steps): the commit makes the file delete-pending at once, so an ordinary open is refused and DeletePending reads true
- [x] Closing by access can release another handle's share restriction
  - P2, plan pass at `2e2e98fbc`, `src/kernel/fs/vfs.c:623-625`
  - Recommendation: Retain the acquired VFS slot identity in the file object and release that exact reservation on close and rollback. Test equal-access readers with different sharing permissions closed out of order.
  - Fixed: redesign (open in two steps): a native handle closes the exact share slot its open reserved (`vfs_close_slot`)
- [x] Native allocation rollback leaves a raw VFS holder's share entry stranded
  - P2, plan pass at `2e2e98fbc`, `src/kernel/ob/ob_file.c:113-116`
  - Recommendation: Make native rollback preserve the surviving opener's bookkeeping across object allocation, handle allocation and delivery failures. Add a mixed-access regression that forces each failure and verifies every slot is reusable.
  - Fixed: redesign (open in two steps): a native open never writes `node->flags`, so a raw holder's close still finds its own entry
- [x] The user-mode delivery regression exits before acquiring a handle
  - P3, plan pass at `2e2e98fbc`, `user/test/test_fileio.c:383-389`
  - Recommendation: Keep the invalid-pointer case as a probe regression and add deterministic allocation-failure and handle-table-exhaustion cases that verify file contents, deletion state and reservation cleanup.
  - Fixed: the ring-3 case is kept as the probe regression it is; the kernel test covers failure after the open, overwrite included

- [x] FILE_CREATE can acquire and delete an existing file
  - P1, plan pass at `c56504b02`, `src/kernel/nt/nt_syscall.c:308-332`
  - Recommendation: Enforce exclusive creation in the backend namespace operation and return its actual creation result. Distinguish absence from lookup and sharing failures. Test both a denied read probe and competing creators.
  - Fixed: FILE_CREATE opens with `VFS_O_EXCL` (an existing name fails in the VFS), and the existence probe is a lookup, not an open
- [x] Failed native opens still publish newly created files
  - P2, plan pass at `c56504b02`, `src/kernel/fs/vfs.c:525-550`
  - Recommendation: Validate disposition and access before creation. Make creation part of the commit or retain an identity-bound provisional creation that can be safely withdrawn on every failure.
  - Fixed: an open that would fail (truncate without write access) creates nothing; a failed handle or delivery after a create is the backend create-rollback item in 05-storage-filesystems/TODO-04 section 22
- [x] A raw close can consume a native handle's exact reservation
  - P2, plan pass at `c56504b02`, `src/kernel/fs/vfs.c:660-667`
  - Recommendation: Distinguish raw reservations from explicitly owned slots and prevent by-access cleanup from selecting explicitly owned entries. Add a mixed native-first, raw-second, equal-access close regression with different share modes.
  - Fixed: an exact slot is `owned`, and a by-access close skips owned entries
- [x] Another handle can cancel a committed delete-on-close request
  - P2, plan pass at `c56504b02`, `src/kernel/fs/vfs.c:598-603`
  - Recommendation: Track committed delete-on-close requests separately from mutable disposition requests. Derive DeletePending from the outstanding requests and allow cancellation only of the applicable disposition. Test two handles with opposing requests.
  - Fixed: FileDispositionInformation sets its own `delete_disposition`; DeleteFile FALSE never clears a committed delete-on-close
- [x] Final unlink failure silently discards delete-pending state
  - P2, plan pass at `c56504b02`, `src/kernel/fs/vfs.c:639-646`
  - Recommendation: Capture and propagate final-unlink failure through the close path and retain a recoverable deletion request until the backend confirms removal. Exercise a failed FAT32 directory read during final close.
  - Fixed: a refused unlink fails the close and is logged; the file stays and is no longer delete-pending, as on Windows
- [x] Native allocation failure regressions still do not exercise allocation failure
  - P3, plan pass at `c56504b02`, `src/kernel/test/test_nt_file_native.c:858-898`
  - Recommendation: Inject object allocation failure and exhaust the task handle table independently. Verify original file contents, pending disposition, surviving share restrictions and complete slot reuse after each failure.
  - Fixed: handle-table exhaustion is injected through `handle_limit`; object allocation failure releases through the same uncommitted slot

- [x] Native final close still reports success after a refused unlink
  - P2, plan pass at `ed1584065`, `src/kernel/ob/ob_file.c:22-27`
  - Recommendation: Propagate the final file-close result through the object manager and native close handler while still releasing the handle. Exercise a refused unlink through SSDT NtClose and verify the returned failure and surviving file.
  - Rejected: NtClose succeeds for a valid handle on Windows; a delete refused at cleanup is not its result (the I/O manager ignores the cleanup and close IRP status). The refusal is logged
- [x] Native ShareAccess never reaches the protected share slots
  - P2, plan pass at `ed1584065`, `src/kernel/nt/nt_syscall.c:420-436`
  - Recommendation: Carry ShareAccess through both native handlers into the VFS reservation, explicitly distinguishing zero sharing from the legacy default. Test restrictive and exclusive native opens through SSDT.
  - Fixed: NtCreateFile and NtOpenFile pass ShareAccess as the exact share mode (`VFS_O_SHARE_EXACT`, 0 shares nothing)
- [x] Competing creators still receive incorrect native results
  - P2, plan pass at `ed1584065`, `src/kernel/nt/nt_syscall.c:308-334`
  - Recommendation: Return an explicit created, opened, collision or failure outcome from the namespace operation and use it for NTSTATUS and IOSB.Information. Add a deterministic competing-creator regression.
  - Fixed: a FILE_CREATE that loses the race reports the collision; FILE_OPEN_IF's outcome needs the backend create result, moved to 05-storage-filesystems/TODO-04 section 22
- [x] The new unlink warning passes the filename as the log format
  - P2, plan pass at `ed1584065`, `src/kernel/fs/vfs.c:661-665`
  - Recommendation: Emit the warning while the closing reference still protects the node. Pass "vfs" as the subsystem, a fixed message format and the filename as its argument.
  - Fixed: the warning is logged with subsystem "vfs" while the closing reference holds the node

- [x] FILE_SHARE_DELETE restrictions do not prevent delete-on-close
  - P1, plan pass at `77248a35d`, `src/kernel/fs/vfs.c:439-455`
  - Recommendation: Map native delete access and delete-on-close into a distinct sharing access bit, retain it in each reservation and enforce it in both directions. Test that a reader withholding FILE_SHARE_DELETE preserves the file.
  - Fixed: a DELETE right or delete-on-close is the open's delete access (`VFS_O_DELETE`, `vfs_share_access`), shared only by FILE_SHARE_DELETE, both ways
- [x] FILE_CREATE reports a collision after its own handle allocation fails
  - P2, plan pass at `77248a35d`, `src/kernel/nt/nt_syscall.c:334-342`
  - Recommendation: Propagate an explicit exclusive-create collision result from the namespace operation through the object manager. Preserve allocation failures separately and test FILE_CREATE against an absent name with an exhausted handle table.
  - Fixed: `ob_file_open_uncommitted` says whether the VFS refused the open; no object or handle is STATUS_INSUFFICIENT_RESOURCES

- [x] DELETE-only opens acquire an unintended read reservation
  - P2, plan pass at `adabfac46`, `src/kernel/nt/nt_syscall.c:138-142`
  - Recommendation: Map DELETE-only access without an implicit read right. Add a native regression with an existing handle sharing delete alone and verify compatible opens in both orders.
  - Fixed: an open reads only when it asks for reading or for nothing at all; DELETE alone reserves deleting alone
- [x] GENERIC_ALL still omits write access
  - P2, plan pass at `adabfac46`, `src/kernel/nt/nt_syscall.c:138-167`
  - Recommendation: Expand GENERIC_ALL into read, write and delete before constructing the VFS flags. Exercise successful overwrite and write-sharing conflicts using GENERIC_ALL alone.
  - Fixed: GENERIC_ALL reads, writes and deletes; FILE_READ_DATA, FILE_WRITE_DATA and FILE_APPEND_DATA map too

- [x] Append-only access permits truncation and arbitrary overwrites
  - P1, plan pass at `8ba2bbc6d`, `src/kernel/nt/nt_syscall.c:142-143`
  - Recommendation: Preserve append-only access separately from unrestricted writing while counting both for sharing. Reject destructive dispositions without write-data access and force append-only writes to EOF under the node write lock. Test both cases against existing contents.
  - Fixed: FILE_APPEND_DATA alone is not writing, so it neither truncates nor overwrites; a true append-only handle is filed in 05-storage-filesystems/TODO-04 section 22
- [x] Write-data handles can bypass delete-sharing restrictions
  - P1, plan pass at `8ba2bbc6d`, `src/kernel/nt/nt_file.c:568-579`
  - Recommendation: Require granted DELETE access for FileDispositionInformation and retain the corresponding delete reservation. Add a native regression where a reader shares writing but refuses deletion and a write-data-only handle attempts to mark the file for deletion.
  - Fixed: FileDispositionInformation takes the DELETE right (`VFS_O_DELETE`), whose open holds the delete reservation
- [x] DELETE-only opens bypass pledge path permissions
  - P1, plan pass at `8ba2bbc6d`, `src/kernel/nt/nt_syscall.c:144-147`
  - Recommendation: Map VFS_O_DELETE into the appropriate pledge and unveil path permission categories independently of the sharing mask. Test DELETE-only opens from a stdio-only task and verify that compatible delete-sharing opens still succeed for authorized callers.
  - Fixed: deleting needs `cpath` and an unveiled create path (`pledge_file_categories`, `unveil_perms_for_vfs`)

- [x] Append-only opens acquire an unintended read reservation
  - P2, plan pass at `5399841eb`, `src/kernel/nt/nt_syscall.c:143-148`
  - Recommendation: Represent append access separately from unrestricted write permission, count it as write access for sharing, and prevent the read fallback. Test compatible writer and append-only opens in both orders.
  - Fixed: FILE_APPEND_DATA maps to `VFS_O_APPEND`, which shares as writing and never reads

- [x] A competing creator can disappear before its collision is reported
  - P2, plan pass at `5a2a9581f`, `src/kernel/nt/nt_syscall.c:353-359`
  - Recommendation: Propagate the exclusive-create collision detected by the VFS through ob_file_open_uncommitted as a distinct outcome. Return that outcome without another namespace lookup and add a regression where the winning name disappears before native error reporting.
  - Fixed: `vfs_open_node` says why it refused (`VFS_OPEN_E*`), carried through `ob_file_open_uncommitted`; NtCreateFile maps it with no second lookup (collision, sharing violation, delete pending)

- [x] Concurrent disappearance returns inconsistent IOSB.Information
  - P2, plan pass at `433541e54`, `src/kernel/nt/nt_syscall.c:360-367`
  - Recommendation: Map VFS_OPEN_ENOENT to FILE_DOES_NOT_EXIST alongside its native status, and add a deterministic regression where the first lookup succeeds and the open lookup misses. Assert both NTSTATUS and IOSB.Information.
  - Fixed: a refusal for want of the file reports FILE_DOES_NOT_EXIST, as the probe does
- [x] A second delete-on-close open of a delete-pending file is refused with STATUS_DELETE_PENDING (round 1)
- [x] NTFS, mounted read-only, refuses append, delete and delete-on-close opens as it does writes (round 1)
- [x] A handle that cannot be delivered reports its status in the IOSB (round 1)
- [x] Tests: an open with no file object and an overwrite the driver cannot truncate change nothing (round 1)
- [x] An overwrite or supersede of a directory collides (STATUS_OBJECT_NAME_COLLISION, as FastFAT) and keeps no hold on it (round 2)
- [x] A read-only volume refuses a changing open as STATUS_MEDIA_WRITE_PROTECTED: a driver open returns `-VFS_OPEN_EROFS` (round 2)
- [x] The rollback tests count the one truncate attempt and check the file is not held and no share slot is kept (round 2)
- [x] FILE_SUPERSEDE replaces the file as a delete: it reserves delete (`VFS_O_SUPERSEDE`), so a reader not sharing delete refuses it, and needs no write access (round 3)
- [x] FILE_DELETE_ON_CLOSE without DELETE (or GENERIC_ALL) is STATUS_INVALID_PARAMETER before any file is looked at (round 3)
- [x] FAT32 on a read-only volume refuses changing opens and creates, and a create refused as read-only is STATUS_MEDIA_WRITE_PROTECTED (round 3)
- [x] A supersede's delete reservation lasts only through the replacement: the slot keeps the handle's own access after (round 4)
- [x] FILE_OPEN_IF of an existing file opens on a read-only volume: the VFS creates, then asks the driver only to open (round 4)
- [x] Round 4 findings moved to 05-storage-filesystems/TODO-04 section 22: the read-only file attribute (P1) and directory sharing (P2)
- [x] IXFS on a read-only volume refuses changing opens and creates as write-protected (round 5)
- [x] An overwrite or supersede of a directory collides (VFS_O_NONDIR) before a read-only driver's open policy (round 5)
- [x] Round 5 finding filed in section 44 when the review chain stopped: FileAttributes matching the hidden and system bits on replace (P1)
- [x] An open walks its path once: no lookup before it, and the IOSB says created from what the open did (performance)
- [x] A supersede or overwrite-if that creates the file truncates nothing; a create lost to another creator collides or opens theirs (performance)
- [x] Performance driver findings filed: FAT32 create under the lock (TODO-04 section 17), one parent walk (TODO-04 section 22), IXFS create costs (TODO-07 section 16)
- [x] Round 1 storage findings (FAT32 recreate during close, cluster zeroing and FAT ordering, IXFS inline overwrite, NTFS metadata, concurrent final close) moved to 05-storage-filesystems/TODO-04 section 22
- [x] Round 1 lane script findings (lane 10 and 14 restart over unpushed commits, steer delivery on a failed capture) moved to 00-infrastructure/TODO-11 section 41

- [x] [plan-delivery] Native opens ignore the requested object type
  - P2, completion pass at `80563a569`, `src/kernel/nt/nt_syscall.c:153-176`
  - Recommendation: Carry the requested object type through open and creation, reject contradictory options, and return the appropriate native type-mismatch status. Add SSDT regressions for both handlers and both mismatches.
  - Fixed: `VFS_O_DIRECTORY` and `VFS_O_NOTDIR` give STATUS_NOT_A_DIRECTORY and STATUS_FILE_IS_A_DIRECTORY before the driver, a directory create makes a directory, contradictory options are STATUS_INVALID_PARAMETER
- [x] [plan-delivery] Read-only directory regression never invokes the read-only policy
  - P3, completion pass at `80563a569`, `src/kernel/test/test_nt_file_native.c:1520-1528`
  - Recommendation: Install the read-only open callback on the directory operations table and verify that replacement collisions occur without invoking it. Include an ordinary directory open that proves the callback is connected.
  - Fixed: the directory's ops carry the counted read-only open; collisions call it 0 times, the plain open once
- [x] [record] Completed rollback notes describe mechanisms removed by the redesign
  - P3, completion pass at `80563a569`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2093-2101`
  - Recommendation: Identify these entries as superseded intermediate fixes or update them to reference the final two-step commit and exact-slot release implementation.
  - Fixed: the three entries name what replaced them

- [x] [plan-delivery] FAT32 directory delete-on-close always leaves the directory behind
  - P2, completion pass at `3bc70f2e2`, `src/kernel/fs/vfs.c:716-724`
  - Recommendation: Dispatch directory cleanup through the parent's rmdir operation while retaining the closing reference. Add a FAT32 regression that creates an empty directory with delete-on-close, closes it and verifies its absence, plus a nonempty-directory preservation case.
  - Fixed: `vfs_release` deletes a directory through its parent's rmdir (empty only), a file through unlink ("fat32: directory delete-on-close removes only an empty one")
- [x] [plan-delivery] The object-type regression never exercises NtOpenFile
  - P3, completion pass at `3bc70f2e2`, `src/kernel/test/test_nt_file_native.c:1549-1571`
  - Recommendation: Dispatch SSDT_NtOpenFile directly against the same file and directory fixtures with each mismatched option and contradictory options. Assert the returned status, unchanged handle and released references.
  - Fixed: the object-type cases dispatch SSDT_NtOpenFile too, both mismatches and both options at once
- [x] [record] ShareAccess remains recorded as awaiting implementation
  - P3, completion pass at `3bc70f2e2`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:1739-1742`
  - Recommendation: Mark the explicit share-mask plumbing as delivered by section 43 in both records. Keep atomic reservation, metadata-only access and other unfinished storage work open.
  - Fixed: section 35's note and storage section 19's first item say section 43 delivered the explicit mask

- [x] [plan-delivery] Directory deletion regression bypasses the open and commit path
  - P3, completion pass at `c69cb9bee`, `src/kernel/test/test_fat32.c:2442-2458`
  - Recommendation: Open both fixture directories through the actual open and commit path with delete-on-close, then close them and verify that only the empty directory disappears.
  - Fixed: a native DELETE open of a directory with FILE_DELETE_ON_CLOSE closes through rmdir, not unlink (`test_nt_file_native.c`)
- [x] [plan-delivery] DELETE-only pledge regression tests helpers without exercising the native gate
  - P3, completion pass at `c69cb9bee`, `src/kernel/test/test_nt_file_native.c:1227-1228`
  - Recommendation: Exercise a DELETE-only native open under a restricted user-mode task and verify the pledge refusal, an unveil refusal without create permission, and an authorized control.
  - Fixed: `nt_file_open_gate`, the gate NtCreateFile runs, refuses a DELETE-only open's flags under a stdio pledge, a pledge without cpath and an unveil without create; not run through user-mode dispatch
- [x] [record] Storage section 19 still says ShareAccess has no effect
  - P3, completion pass at `c69cb9bee`, `todo/05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md:511-515`
  - Recommendation: Update the introduction and user-impact statement to distinguish delivered explicit share masks from outstanding atomic reservation, metadata-only access and attribute work.
  - Fixed: section 19's introduction and user impact name what section 43 delivered and what stays

- [x] Authorized unveil control can pass without installing its rule
  - P3, reconciliation pass at `422e9edd1`, `src/kernel/test/test_nt_file_native.c:1260-1269`
  - Recommendation: Assert STATUS_SUCCESS from both unveil_add calls before evaluating the corresponding gate results.
  - Fixed: both `unveil_add` calls are asserted STATUS_SUCCESS before the gate is asked

- [x] FAT32 directory deletion regression still bypasses open and commit
  - P3, plan pass at `39c7bc652`, `src/kernel/test/test_fat32.c:2442-2458`
  - Recommendation: Mount the FAT32 fixture and open both directories through the actual delete-on-close path. Close them and verify that the empty directory disappears and the nonempty directory retains its child.
  - Moved: section 44 (item: "FAT32 directory delete-on-close through a mounted FAT32 volume"); needs a mounted FAT32 fixture
- [x] DELETE-only pledge regression still bypasses user-mode dispatch
  - P3, plan pass at `39c7bc652`, `src/kernel/test/test_nt_file_native.c:1240-1271`
  - Recommendation: Exercise a DELETE-only native open through user-mode dispatch with restricted pledge permissions, an unveil rule lacking create permission, and an authorized control. Verify the expected refusal or successful handle acquisition.
  - Moved: section 44 (item: "A DELETE-only native open through user-mode dispatch"); needs a ring-3 test harness
- [x] A cyclic FAT32 directory chain hangs every open through it (performance pass at `caa01de87`, P1)
  - Fixed: `fat32_chain_visit` bounds each directory walk by the volume's cluster count; listing, size update, stat and short-name probe fail on a loop
- [x] A one-cluster directory cycle still cost a pass over the whole volume (performance pass at `d9c5633fb`, P2)
  - Fixed: `fat32_chain_visit` adds Brent's cycle check (a few reads, asserted); truncate-by-name, first-cluster attach and the empty-directory check use it too (P3)
- [x] A full FAT32 listing still read every later directory cluster (performance pass at `82161c7a9`, P2)
  - Fixed: the listing stops once its cache is full; a name past the cache is filed in 05-storage-filesystems/TODO-04 section 22
- [x] An empty FAT32 listing was re-read on every lookup, and a full one read one cluster too many (performance pass at `2ce1c073f`, P2 + P3)
  - Fixed: `dir_cache_valid` marks a listing whatever its count (`fat32_dir_cache_invalidate`); the walk ends at the slot that fills the cache
- [x] A FAT32 overwrite dropped the listing, and a long-name create scanned the directory once per alias tail (performance pass at `8f02ec587`, P2 x2)
  - Fixed: a write drops the listing only when it touches the entry; `sfn_scan_tails` finds every taken tail in one walk
- [x] The one-walk alias scan missed a taken tail behind a literal tilde, and growth dropped another directory's listing (performance pass at `f358ff39d`, P1 + P2)
  - Fixed: the tail is read from the right; growth drops only its own directory's listing. Per-directory listings filed in 05-storage-filesystems/TODO-04 section 22
- [x] Every FAT32 append walked the parent directory to update the size (performance pass at `6d39d5026`, P2)
  - Fixed: the node records where its entry is (`dirent_cluster`, `dirent_offset`), checked by short name and first cluster before use; a stale place falls back to the walk
- [x] The size update moved a whole cluster, and a failed read of the recorded place fell back to a walk (performance pass at `05d37dfbf`, P2 x2)
  - Fixed: the update reads and writes the one sector holding the entry; a failed read fails the update and keeps the place
- [x] A small FAT32 write moved its whole data cluster, and the size update allocated a cluster buffer (performance pass at `fd25f47fc`, P2 + 2 P3)
  - Fixed: a write reads and writes only the sectors it touches (no read for whole sectors); the recorded-place update uses 512 bytes; the test counts writes and return values
- [x] An unaligned FAT32 write read every sector it overwrote, and a small write took a cluster-sized buffer (performance pass at `7d98beb6f`, P2 + P3)
  - Fixed: only a partly covered boundary sector is read; the scratch buffer is sized to the sectors the request spans
- [x] FAT32 reads and first-cluster links still moved whole clusters or walked the directory (performance pass at `d95a27785`, 2 P2 + 2 P3)
  - Fixed as one class: reads fetch the sectors they need; `fat32_link_first_cluster` links at the recorded place, one sector; scratch fits the span; adjacent partial sectors read once
- [x] A FAT32 read near 4 GiB passed its end, a zero-length read failed, and fresh clusters were zeroed then written (performance pass at `4de5f7f43`, 3 P2 + P3)
  - Fixed: the end cut cannot wrap; size 0 returns 0; a fresh cluster is written once, data and zeros, then linked; the first link records the size in the same sector write
- [x] A first FAT32 link could reach disk before its allocation, and aligned appends, failed links and missing FSInfo cost I/O (performance pass at `ac2920096`, P1 + 3 P2 + P3)
  - Fixed: the FAT is flushed before an entry names a new cluster; the last skip step takes a fresh cluster; an unwritten link frees it; the allocator always uses its hint; a full fresh cluster is written from the caller
- [x] A retried append could publish its size before an earlier failed flush, and an unreadable FAT sector was read once per entry (performance pass at `4bcc625b0`, P1 + P2 + P3)
  - Fixed: every size extension flushes the FAT cache first; allocation stops at the first unreadable FAT sector; a fresh cluster is built in the caller scratch
- [x] FAT scans read the FAT an entry at a time, and a free count over a bad sector was published short (performance pass at `60844c505`, 2 P2 + P3)
  - Fixed as one class: allocation and the free count read each FAT sector once from a checked snapshot; an unreadable FAT leaves the count unknown; a fresh write grows its scratch
- [x] An unreadable FAT read as a full volume and could delete BlackBox logs, and a cyclic chain could hang its release (performance pass at `9c58e5b0f`, 2 P1 + P3)
  - Fixed: free space returns a status, and cleanup runs only on a known count; fat32_free_chain is bounded and stops at an entry it cannot clear; fresh scratch is freed before it grows
- [x] A stale FSInfo count after repair could still trigger log deletion, a cyclic shrink freed a kept cluster, and free space was counted twice and scanned thrice (performance at `2d9fd50ad`, 2 P1 + 2 P2)
  - Fixed: an unclean mount recounts the free count; a shrink frees nothing from a chain that does not end; release stops at a free entry; one post-cleanup count, a scan is kept under the lock
- [x] An unreadable dirty marker or a pre-prune count could still delete BlackBox logs; mirror failures, double scans and a double tail walk (performance at `25c463077`, 2 P1 + 3 P2 + P3)
  - Fixed: cleanup prunes WER first and decides on a FAT count; unreadable marker is dirty; partial FAT updates unknown the count; fsck count kept; tail freed from recorded runs
- [x] fsck freed bad clusters and recursed forever on a directory cycle; half-done updates left FSInfo stale; repeat FAT scans and mirror compares (performance at `d013befa1`, 2 P1 + 4 P2)
  - Fixed: bad and reserved entries kept; the walk is iterative and drops a second path to a walked directory; lost counts persist as unknown; counted values trusted; one mirror compare; runs grow in chunks
- [x] fsck looped on an unreadable directory chain and dropped a live directory on a file collision; cycles, failed FAT sectors, shrinks and FSInfo still repeated I/O (performance at `78d77e3f8`, 2 P1 + 4 P2)
  - Fixed: only marked directories are queued and a failed walk stops; collisions are refused; directory scans use the cycle guard; one read per FAT sector; runs freed in cluster order; clean marker waits for FSInfo
- [x] fsck cut a directory chain at a file's cluster and passed two files on one chain; failed walks and FSInfo flushes retried reads (performance at `ebb681d94`, 2 P1 + 3 P2)
  - Fixed: walk_chain refuses every directory or first-cluster intersection (nothing cut or freed, repair fails); a failed walk stops; an unread FSInfo is retried before the clean marker; flush reports FSInfo
- [x] A failed loop cut let fsck rescan into a live name, free-marked live clusters passed repair, and alias and collision checks re-read FAT and directories (performance at `0fd56c755`, 2 P1 + 2 P2 + 2 P3)
  - Fixed: a failed cut stops the walk; a free or off-volume link ends the chain; chain_holds only for directories; a per-directory name set replaces the owner rescan; the scan stops before its next link
- [x] fsck ended a multi-cluster file at a free link and freed its tail, and passed bad or reserved links a write took for clusters (performance at `78efa3d16`, 2 P1 + 1 P2 + 1 P3)
  - Fixed: a chain end is repaired only where the size says the file ends; short chains and bad, reserved or broken directory links are refused; checked successors reject non-clusters; a failed drop stops
- [x] Loop cuts and duplicate drops could lose a file's sized clusters, and an entry naming cluster 1 or a bad marker was read or written (performance at `0ee91cdfc`, 3 P1 + 2 P2)
  - Fixed: file cuts and duplicate drops require the size's clusters; fsck and file read/write refuse invalid first clusters; the lost pass and fsck's mirror compare stop at the first failure
- [x] Duplicates of different sizes and data entries with no first cluster could lose data; chain re-walks, mirror retries and cluster-1 writes remained (performance at `44aaab153`, 2 P1 + 3 P2)
  - Fixed: a duplicate is dropped only when both names record one size (no re-walk); a data entry without a cluster is refused; the mirror compare stops on a failed write; writes refuse cluster 1
- [x] A write over a free or looping link, or into a size with no chain, could overwrite data, and fsck matched names in quadratic time
  - Fixed: only an end marker grows a chain, a write past the old size checks the chain ends, truncate grows with zeros, fsck keys names in a hash (performance pass, round 49).
- [x] A cycle inside the size, a growth publishing its size before its link, and whole-chain walks per write could corrupt data or cost quadratic time
  - Fixed: writes walk a chain proven clean from a per-file cursor kept by a FAT generation; growth reuses surplus, zeros only exposed bytes and flushes its link first (round 50).
- [x] A retried growth could publish its size before a failed link reached disk, and every growth walked the whole chain
  - Fixed: the reuse path flushes; the proof keeps the chain length and tail, checked by one FAT read (round 51).
- [x] Section 44 holds every finding this section's last passes left open
  - Done: `review_spawn.py --cap` filed the three performance findings and the completion pass's stale first-cluster cache in section 44 (moved there, not fixed here: watcher steer, 2026-12-12); since split, the performance findings are in section 46 and the cache in section 45.
- [x] The closing passes' findings (cluster 1 accepted as a successor on reads, first cluster written twice on create, zero-then-rewrite past the end, two read-modify-writes per sector) are filed once each in section 44 (now in sections 45 and 46)
  - Done: `review_spawn.py --cap` at 58 of 58 passes; duplicates of one finding across passes merged, two items section 43 already fixed (rounds 5) dropped.

> **Test runner:** `bash scripts/test.sh SUITE=fs` runs the `FAT32:` and `NT file:` suites in `src/kernel/test/test_fat32.c` and `src/kernel/test/test_nt_file_native.c`; `scripts\debug\kernel\run-fs-tests.bat` on Windows.
> **Verified:** 2026-12-12 | code at `9fd08d855`, record at HEAD | 107/107 items | build OK | tests 42903 kernel + 17 user PASS | boot matrix 50/50 legs PASS | static analysis clean
> **Quality reviewed:** 2026-12-12 | Astra, 58 passes (plan, rounds, performance, completion; pass_cap 55 + closing 3 spent) | closed at the cap by watcher steer: the open P2 findings and the all-or-nothing FAT32 repair rule are filed in section 44 | scope: kernel-code-quality

---

## 44. Review follow-up 3: Native signatures of the file services

> **Spawned-by:** section 43 (review)

> **User impact:** Supersede destroys hidden and system FAT32 files without matching attributes, and the other findings below, stay in the shipped code until this section lands.

Section 43 (Review follow-up 2: Native signatures of the file services) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case. Split 2026-12-13 (20 items): the FAT32 chain-trust items moved to section 45 and the FAT32 write-path performance items to section 46.

- [x] An overwrite or supersede of a hidden or system FAT32 file without those bits in FileAttributes is STATUS_ACCESS_DENIED and keeps the file (`fat32_replace_entry`)
  - Checked at the driver open, rechecked under the volume lock at commit (`vfs_ops.replace`); `VFS_ATTR_*` and `vfs_ops.replace` are the interface 05-storage-filesystems/TODO-04 section 22 reuses.
- [x] FAT32 directory delete-on-close through a mounted FAT32 volume removes only the empty directory (`test_fat32_native_replace_and_dir_delete`)
- [x] A DELETE-only native open from ring 3 opens for an unrestricted task and is refused by the handler's gate under an unveil without create (`test_fileio.exe` 1e, which deletes only a file it created itself)
  - The gate's pledge half, which ends the task, is tested in the kernel (`nt_file_open_gate` under `stdio rpath wpath`): a forked child would take a task slot later binaries need. The ring-3 pledge case is open in section 37.
- [x] Read-only IXFS refuses changing opens: verified, `test_ixfs_read_only_refuses_changing_opens` passes
- [x] A directory overwrite or supersede on a read-only volume collides as FILE_EXISTS before the driver's open: verified in `test_nt_file_native.c` (the read-only directory case)
- [x] [record] The closing handoff omits three outstanding performance findings
  - Done: the three are the first three items of section 46, split from this section.
- [x] A failed replace keeps the file: attributes, zero size and zero first cluster go out in one directory-entry write, and the old chain is freed only after it (`test_fat32_failed_replace_keeps_file`)
  - A write the device applied but reported failed is read back and counted as done, so the node never disagrees with the disk (round).
- [x] The old chain becomes free space only after a device sync made the empty entry durable; a failed sync keeps it allocated for fsck (`test_fat32_replace_frees_after_sync`, round)
- [x] The check and the replace act on one entry: a walk of the whole directory that refuses two matches, whatever place the file recorded (`test_fat32_replace_refuses_ambiguous_entry`)
- [x] The packed attributes never reach a handle's granted access (`ob_file_open_uncommitted` strips them; asserted in the native test)
- [x] Both end-to-end regressions run: native refusal with no handle, kept contents and no share left, and a refusal at commit through NtCreateFile is STATUS_ACCESS_DENIED with the delivered handle cleared (`test_nt_file_native.c`)
- [x] The walk refuses a damaged directory: a second live entry with the file's short name, or another name on its first cluster (`test_fat32_replace_refuses_ambiguous_entry`, three shapes; round 1)
- [x] An entry write that errs and cannot be read back stops writes and marks the volume for repair (`needs_repair`, read-only; `test_fat32_replace_unverifiable_write`; round 1)
  - Limit (round 7 P1) closed on 2026-12-14: the next mount's repair keeps the chain allocated, never frees it; naming it in `FOUND.NNN` is section 45.
- [x] A kept chain, or a free that did not reach the device, marks the volume for repair, so the unmount writes no clean marker (`fat32_mark_clean`; asserted in `test_fat32_replace_frees_after_sync`; round 1)
- [x] A hidden system file is refused when only one of the two bits is asked for (`test_fat32_replace_keeps_hidden_and_system`; round 1)
- [x] An unmount while a replace waits on its sync leaves no clean marker, and a free whose FAT write-back fails marks the volume for repair (`reclaims_pending`; `test_fat32_replace_reclaim_window`; round 2)
- [x] A volume that turned read-only writes nothing back from its sector cache (`scache_flush`, `scache_evict`; asserted in `test_fat32_replace_unverifiable_write`; round 2)
- [x] Lock-free readers cannot corrupt a replace: FAT walks read into a private buffer and a read never writes a dirty sector back (`scache_evict_clean`; `test_fat32_reads_leave_writers_alone`; round 4)
- [x] A staged clean marker seals the volume against a replace until it is marked in use (`vol->sealed`; `test_fat32_replace_refused_when_sealed`; round 4)
- [x] A file an overwrite-or-create open makes reaches the driver without a truncate, so no overwrite check runs on it (`vfs_open_node`; `test_vfs_created_file_is_not_truncated`; round 4)

> **Test runner:** `bash scripts/test.sh SUITE=fs` runs the `fat32:` and `NT file:` suites in `src/kernel/test/test_fat32.c` and `src/kernel/test/test_nt_file_native.c`, and `test_fileio.exe` runs in the user-mode pass of `bash scripts/test.sh`; `scripts\debug\kernel\run-fs-tests.bat` on Windows.
> **Notes:**
> - NtCreateFile carries FileAttributes on a truncating open as `VFS_O_NTATTRS` plus bits 31:24 of the VFS flags; nothing else reads those bits, and Ob strips them from granted access.
> - FAT32 checks the stored hidden and system bits at the open (no change yet) and again at commit, where one sector write sets the asked attributes plus archive, size 0 and first cluster 0; the chain is freed after a device sync: Windows FastFAT behaviour.
> - A driver without `replace` keeps the plain truncate, so IXFS and NTFS overwrite as before.
> - Scope: FAT32 only; the NTFS and IXFS attribute model is 05-storage-filesystems/TODO-04 section 22.

- [x] The plan pass after the rebase (`310fc4ab8`) found both round 6 races closed by the volume lock (05-storage-filesystems/TODO-04 section 17)
- [x] Its P1, a lookup's node slot reused before the VFS claims it, is filed in its owner: 05-storage-filesystems/TODO-04 section 23 (item: "A lookup reserves the slot it returns under the volume lock")
- [x] Its P3, the restricted DELETE-only pledge through ring-3 dispatch, is filed in section 37: a user-mode test that ends its task needs ended tasks to give back their slots
- [x] The open's early attribute check reads only the recorded entry when it is still the file's; the commit keeps the whole-directory walk (performance P2; `test_fat32_replace_reads_directory_in_runs`)
- [x] The ownership walk reads a cluster in runs of up to eight sectors, one device request each, and keeps the owner's sector (`FAT32_OWN_WALK_SECTORS`; performance P2; same test)
- [x] Its third P2, the old chain freed under one long volume-lock hold, is filed in section 46 (item: "A replace frees a large old chain in bounded batches")
- [x] An ATA write or cache flush that ends with ERR or DF fails, and the ata0 device registers a real flush, so a failed sync keeps the old chain (`ata_command_result`, `ata_flush`; `test_ata_command_result_reads_errors`; plan P1)
- [x] A failed entry write whose read-back is neither the old nor the new sector (a torn write) marks the volume for repair and read-only (`test_fat32_replace_torn_entry_write`; plan P1)
- [x] On one-sector clusters the ownership walk reads consecutive directory clusters in one request of up to eight sectors (`test_fat32_replace_reads_small_clusters_in_runs`; performance P2)
- [x] The ownership walk reads each FAT sector once through a private snapshot, even with every cache slot dirty (`fat32_own_fat_entry`; `test_fat32_replace_walk_reads_fat_once_dirty_cache`; performance P2)

- [x] Concurrent ATA flush can redirect a write to the wrong sector (fixed: one channel gate per read, write and flush, `ata_channel_take`; `test_ata_channel_serializes`)
  - P1, plan pass at `3c567700f`, `src/kernel/drivers/ata.c:388-397`
  - Recommendation: Serialize complete read, write and flush transactions with one ATA channel lock, including register programming, data transfer and completion polling. Test an interleaved flush against a write with nonzero upper LBA bits.
- [x] Dirty-mount repair can free the original chain after a torn replacement (fixed: fsck keeps lost chains allocated; `test_fat32_torn_entry_survives_remount`)
  - P1, plan pass at `3c567700f`, `src/kernel/fs/fat32/fat32_dir.c:1908-1918`
  - Recommendation: Make uncertain replacement recovery durable across remount. Preserve sufficient original-entry and chain information to recover safely, or refuse destructive automatic repair when ownership cannot be established. Add a torn first-cluster regression that remounts and verifies the original data remains recoverable.
- [x] Fragmented directory walks repeatedly read the same FAT sectors (fixed: a walk-local FAT sector store, `fat32_own_fat_entry`; `test_fat32_replace_walk_alternating_fat_sectors`)
  - P2, plan pass at `3c567700f`, `src/kernel/fs/fat32/fat32_dir.c:1737-1748`
  - Recommendation: Retain previously visited FAT sectors across nonconsecutive references for the duration of the ownership walk. Add an alternating-sector fragmented directory fixture with a fully dirty cache and assert the device-read count against distinct FAT sectors.
- [x] An ATA write or flush completes only with BSY and DRQ both clear, after the 400 ns settle; ERR or DF still fails at once (`ata_command_result`; stale-DRQ cases in `test_ata_command_result_reads_errors`; round P1)
- [x] The round P1 on a lookup's node slot reused before the VFS claims it stays with its owner: 05-storage-filesystems/TODO-04 section 23 (item: "A lookup reserves the slot it returns under the volume lock")
- [x] The FOUND.NNN recovery is taken out: rounds 1 and 2 found five defects in it (incomplete recovery reported clean, stale free count, size, publication before a durable allocation, order lost on a reread); lost chains are kept and reported (Q151)
  - `test_fat32_fsck_keeps_lost_chains`; the recovery is rebuilt on section 45's proven volume map (item: "Recover lost chains to `FOUND.NNN`").
- [x] An ATA command ending with DRDY clear (0x00: no device) is not a completion, and a channel left mid-transfer is reset once and refused, never given the next command (`ata_channel_idle`; round 2 P1, P2)
- [x] The ownership walk keeps every distinct FAT sector it read, up to the 4096 a legal directory reaches (`fat32_own_fat_entry`; nine-sector cycle in `test_fat32_replace_walk_alternating_fat_sectors`; round P2)
- [x] The round P2 on a failed create closing a reused handle number is filed in its owner: 02-kernel-core/TODO-05 section 3 (item: "A failed NtCreateFile closes the handle it delivered under the table lock")
- [x] The round's other findings are filed with their owners
  - Concurrent final close (P2): 05-storage-filesystems/TODO-04 section 22 (item: "One final closer").
  - ATA interleave test (P3): 04-drivers-hardware/TODO-13 section 3 (item: "An ATA transaction test runs through a fake register backend").
- [x] The wait for a busy ATA channel is bounded by elapsed time on the monotonic clock, not a count of tick-long sleeps (`ata_channel_take`; `test_ata_channel_wait_is_elapsed_time`; performance P2)
- [x] The ownership walk's FAT sector store grows a PMM frame at a time, so fragmented memory keeps every sector (`fat32_own_grow`; `test_fat32_replace_walk_fragmented_memory`)
- [x] A waiter that wakes past its ATA channel budget gives up even if the channel just came free (`ata_channel_expired`; `test_ata_channel_late_release_times_out`; performance P2)
- [x] A waiter that wins the ATA channel past its budget gives it back and fails (post-CAS check; `test_ata_channel_preempted_past_budget`; performance P2)
- [x] The ownership walk's hash grows from one frame as the store fills, and a failed growth frees its frames (`fat32_own_grow`; `test_fat32_replace_walk_scarce_frames`; performance P2)
- [x] A caller preempted before its first CAS past the budget gives the ATA channel back (`ata_channel_take`; `test_ata_channel_first_cas_past_budget`; performance P2)
- [x] A failed hash doubling keeps the walk storing to three-quarters load, not reading from scratch (`FAT32_OWN_FAT_FULL`; `test_fat32_own_store_failed_growth_keeps_storing`; performance P2)
- [x] The ATA channel is a priority-inheriting mutex, so a higher-priority waiter no longer starves its owner (`ata_channel_take`; `test_ata_channel_owner_not_starved`; performance P2)
- [x] An ATA waiter with interrupts off (a syscall) blocks; one that cannot sleep tries once (`ata_channel_can_block`; `test_ata_channel_irqs_off_waiter_blocks`; performance P1)
- [x] An ATA channel reset is logged after the channel is given back, not under it (`ata_report_reset`; `test_ata_reset_logged_after_channel_given`; performance P2)
- [x] A replace's ownership walk stops at the 2 MiB a FAT directory holds, so a damaged chain is never scanned whole under the volume lock (`fat32_dir.c`; `test_fat32_replace_walk_stops_at_directory_limit`; performance P2)
- [x] One elapsed-time deadline covers an ATA transaction from the wait for the channel to its completion (`ata_poll_again`; `test_ata_slow_flush_completes`, `test_ata_no_command_after_the_deadline`; performance P2)

- [x] [plan-delivery] Failed ATA test setup can overwrite a real disk sector
  - P1, completion pass at `50843765a`. Fixed: a test whose holder does not own the channel stops, and `test_ata_channel_serializes` runs against a stand-in port that never goes idle.
- [x] [plan-delivery] Dirty-mount repair declares retained lost chains fixed
  - P2, completion pass at `50843765a`. Fixed: kept lost clusters set `needs_repair`, so no clean marker goes over them and `fat32_is_dirty` reports them; the volume stays writable (Q155).
- [x] [plan-delivery] The promised torn-write remount regression bypasses mounting
  - P3, completion pass at `50843765a`. Fixed: `test_fat32_torn_entry_survives_remount` mounts fresh volumes over the same device, twice.
- [x] [record] Section 44 still points its three performance findings to the wrong section
  - P3, completion pass at `50843765a`. Fixed: both records name sections 45 and 46.
- [x] [record] Ownership-walk implementation references are stale
  - P3, completion pass at `50843765a`. Fixed: the items name `fat32_own_fat_entry` and `fat32_own_grow`.

- [x] Failed fixture lookup can turn the remount test into an arbitrary kernel-memory write
  - P1, reconciliation pass at `50843765a`, `src/kernel/test/test_fat32.c:6494-6506`. Fixed: the test stops unless the file has a cluster inside the fixture.
- [x] Partial fixture allocation can free uninitialized directory-index pointers
  - P1, reconciliation pass at `50843765a`, `src/kernel/test/test_fat32.c:169-173`. Fixed: `fx_open_sized` zeroes the volume as soon as it is allocated. A refused second allocation has no injected test: the page allocator offers no fault hook here.
- [x] A transient marker read failure can leave retained chains marked clean on disk
  - P2, reconciliation pass at `50843765a`, `src/kernel/fs/fat32/fat32_fsck.c:774-778`. Fixed: the repair that keeps lost clusters writes the in-use marker itself when the mount could not confirm it (`test_fat32_kept_chain_marks_unread_marker`).
- [x] BlackBox reports lost clusters after an ordinary mirror repair
  - P2, reconciliation pass at `50843765a`, `src/kernel/fs/partition.c:1011-1013`. Fixed: the line is gone; `fat32_init` reports what its repair left.

- [x] [plan-delivery] The replacement dirty marker can disappear on power loss
  - P2, completion pass at `ad813b4d9`, `src/kernel/fs/fat32/fat32_fsck.c:774-782`. Fixed: a mount whose repair left something syncs the device before it succeeds, and is refused when that fails (`test_fat32_kept_chain_marks_unread_marker`).
- [x] [plan-delivery] A failed repair can still report the volume usable
  - P2, completion pass at `ad813b4d9`, `src/kernel/fs/fat32/fat32_fsck.c:808-814`. Fixed: a repair that could not be written reports "Errors remain"; the same test reads the report.
- [x] [plan-delivery] Restricted DELETE-only pledge coverage still bypasses ring-3 dispatch
  - P3, completion pass at `ad813b4d9`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2369-2370`. Not built here, and not claimed: the ring-3 case is the open item of section 37 (it waits on ended tasks giving back their slots), and the item above says so.
- [x] [record] Section 47 describes removed recovery behavior as still shipped
  - P3, completion pass at `ad813b4d9`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2528-2555`. Fixed: the impact line and the commit references are corrected.

- [x] ATA transfers data while the device is still busy
  - P1, reconciliation pass at `7b969519e`, `src/kernel/drivers/ata.c:350-358`. Fixed: a data phase starts only with BSY clear (`test_ata_drq_while_busy_moves_no_data`).
- [x] ATA recovery violates the software-reset timing requirements
  - P2, reconciliation pass at `7b969519e`, `src/kernel/drivers/ata.c:323-330`. Fixed: one reset helper, for recovery and for the probe at boot, holds SRST 5 us and waits 2 ms before the status is read (`test_ata_reset_keeps_the_standard_times`).
- [x] A failed marker sync still produces a usable-volume report
  - P2, reconciliation pass at `7b969519e`, `src/kernel/fs/fat32/fat32_ops.c:1865-1873`. Fixed: fsck reports "Lost clusters kept for repair", and only the mount, after its sync, calls the volume usable.
- [x] The durability regression does not establish write-before-sync ordering
  - P3, reconciliation pass at `7b969519e`, `src/kernel/test/test_fat32.c:6597-6616`. Fixed: the fixture keeps what the last good sync left of both markers, and the remount starts from that.

- [x] A stalled clock can hang ATA reset indefinitely
  - P1, reconciliation pass at `4eb477a29`, `src/kernel/drivers/ata.c:264-275`. Fixed: the wait moved to the timer layer (`timer_stall_us()`, shared with `pci_pm.c`), and a clock that stops ends it as a failure (`test_timer_stall_is_measured_or_fails`).
- [x] The reset delay still permits premature status access
  - P2, reconciliation pass at `4eb477a29`, `src/kernel/drivers/ata.c:253-290`. Fixed: the wait reads a hardware clock directly and no ATA port, and the fixture watches both status registers (`test_ata_reset_keeps_the_standard_times`).
- [x] A remount can accept a marker whose previous flush failed
  - P2, reconciliation pass at `4eb477a29`, `src/kernel/fs/fat32/fat32_ops.c:1865-1878`. Fixed: a mount that keeps lost clusters always syncs the device, also when it read the marker rather than wrote it.
- [x] Recovery treats an idle channel as a successful reset despite failed diagnostics
  - P2, reconciliation pass at `4eb477a29`, `src/kernel/drivers/ata.c:389-392`. Fixed: a reset counts once the diagnostic code and the ATA signature say it passed; until then no command is issued (`test_ata_reset_is_proven_by_the_diagnostic`).

- [x] A stopped clock can still strand the next ATA owner indefinitely
  - P1, reconciliation pass at `934760476`, `src/kernel/drivers/ata.c:359-377`. Fixed: after a reset that was not measured no owner reads a status or waits; the next one resets again (`test_ata_unmeasured_reset_is_not_trusted`).
- [x] The shared monotonic floor can shorten a hardware reset interval
  - P2, reconciliation pass at `934760476`, `src/kernel/timer.c:148-155`. Fixed: the wait adds up steps of one hardware counter, and a TSC step counts only between two reads on one CPU (`test_timer_stall_ignores_another_cpus_tsc`).
- [x] A failed timing proof is forgotten on channel handoff
  - P2, reconciliation pass at `934760476`, `src/kernel/drivers/ata.c:362-377`. Fixed: the channel state tells a reset that is due from a measured one under way.
- [x] Reset validation omits the Device/Head signature register
  - P2, reconciliation pass at `934760476`, `src/kernel/drivers/ata.c:324-327`. Fixed: the master and head 0 must be selected too; QEMU's IDE disk leaves exactly this signature on KVM and TCG.
- [x] Repeated callers can continually restart a legitimate slow reset
  - P2, reconciliation pass at `934760476`, `src/kernel/drivers/ata.c:356-375`. Fixed: a measured reset is waited for across owners and started over only after the 31 s the standard allows (`test_ata_reset_is_proven_by_the_diagnostic`).

- [x] A coarse timestamp can restart a legitimate reset before 31 seconds
  - P2, reconciliation pass at `5be0e922d`, `src/kernel/drivers/ata.c:288-296`. Fixed: the reset is dated and aged on `mono_ns()`, read after the release, never on the cached `uptime_ns()`. No test: the machines the suite runs on do not use the PM timer as their clock.
- [x] An already overdue reset consumes another caller's entire deadline
  - P2, reconciliation pass at `5be0e922d`, `src/kernel/drivers/ata.c:371-379`. Fixed: a wait ends when the reset's time is up, and the caller that finds it overdue resets again itself (`test_ata_reset_is_proven_by_the_diagnostic`, shown red first).
- [x] A stopped PM timer adds millions of port reads to storage discovery
  - P2, reconciliation pass at `5be0e922d`, `src/kernel/timer.c:185-206`. Fixed: a counter is given up after a limit of reads that prove nothing, 1,024 for any of them, about 1.5 ms at most (`test_timer_stall_is_measured_or_fails` covers the limit on a stopped counter).
- [x] Zero-delay PCI transitions can poison power management without a clock
  - P3, reconciliation pass at `5be0e922d`, `src/kernel/drivers/pci_pm.c:443-445`. Fixed: a wait of no time succeeds before any clock is asked (`test_timer_stall_is_measured_or_fails`).
- [x] The timer regression expects success on a supported no-source fallback
  - P3, reconciliation pass at `5be0e922d`, `src/kernel/test/test_irq_timer.c:368-373`. Fixed: the test asks for the same counters as `timer_stall_us` and expects -1 where there is none.

- [x] Preemption can shorten an inherited reset wait and fail a valid transaction
  - P2, reconciliation pass at `eb4946e04`, `src/kernel/drivers/ata.c:379-388`. Fixed: the reset keeps one absolute time at which it is overdue, and every wait and check compares with that; nothing is computed from two clock reads (`test_ata_reset_is_proven_by_the_diagnostic`).
- [x] ATA recovery tests still require a hardware counter on the supported fallback
  - P3, reconciliation pass at `eb4946e04`, `src/kernel/test/test_storage.c:1354-1355`. Fixed: the recovery tests say themselves whether a wait is measured, and the timing test expects a refusal where there is no counter.
- [x] A reset is begun only with the time its waits can take, and a wait whose counter is given up moves to the next one
  - P2 x 2, performance pass at `c1cc71a80`. A reset needs 4 ms left, since its two waits take 3 ms where no counter measures them (`test_ata_reset_fits_the_deadline`, shown red first).
  - A TSC demoted during a wait ends that wait at once and the whole wait runs again on the new source (`test_timer_stall_starts_again_on_the_next_counter`, `timer_stall_us()`).
- [x] A clock that stops for good while a reset is waited for is replaced by the clock layer, so the wait ends (Q156)
  - P1, performance pass at `c1cc71a80`, `src/kernel/drivers/ata.c:364-373` -> XREF: `02-kernel-core/TODO-08-time-filetime-management.md` section 18 (item: "An active clock that stops after boot is noticed and replaced")
  - P1 again, performance pass at `e02b9975b`, `src/kernel/drivers/ata.c:168-185`. Fixed: the tick interrupt moves the clock off a source that has stopped (`mono_clock_stall_check()`, `test_mono_stopped_clock_is_replaced`).
- [x] A clock change late in the reset's wait can use more time than was set aside for it
  - P2, performance pass at `e02b9975b`, `src/kernel/timer.c:216-221`. Fixed: the reset is admitted with 5 ms left, which covers the second wait run twice.
- [x] A reset is admitted on a clock value that may be old
  - P2, performance pass at `e02b9975b`, `src/kernel/drivers/ata.c:422-427`. Fixed: the driver reads one precise clock for its deadline, its polls and the admission (`ata_now_ns()`).
- [x] The clock layer remembers a source it found stopped, and neither the clock nor a timed sleep chooses it again
  - Cross-CPU waits, the virtio poll and the panic countdown still read the raw TSC, each with a limit of its own. The TPM steps and the boot prompt have none yet: they are the open item in [the clocksource section](TODO-08-time-filetime-management.md#18-clocksource-quality-watchdog).
  - P1, performance pass at `4bb68317b`, `src/kernel/time/mono_clock.c:817-823`. Fixed: the tick count replaces the last counter whichever timer ticks, the PIT included (`test_mono_stopped_clock_is_replaced` stops each source in turn).
  - P2, same pass, `src/kernel/drivers/ata.c:262-281`. Fixed: waits that read the PM timer themselves drop it once it is found stopped, a reset whose first wait failed skips the second, and a reset is admitted with 8 ms left.
  - P2, same pass, `src/kernel/time/mono_clock.c:820-821`. Fixed: the interrupt only switches; the watchdog job logs it.
  - P2, same pass, `src/kernel/time/mono_clock.c:745-751`. Fixed: a demotion names the source it judged, and does nothing once the clock has left it.
  - P3, same pass, `src/kernel/time/mono_clock.c:801-808`. Fixed: the check reads the PM timer value the tick has just banked, not the port again.
  - P1, performance pass at `8a57b5b7b`, `src/kernel/timer.c:73-116`. Fixed: an interrupts-off sleep passes over a stopped TSC as well, and every such wait ends after a bounded number of reads (`test_sleep_poll_span_is_bounded`).
  - P2, performance pass at `f47658c07`, `src/kernel/timer.c:126-129`. Fixed: the measured wait fails at once when there is no counter, so a reset nothing can time releases the channel at once and is not trusted (`test_mono_stopped_clock_is_replaced`).
  - P2, performance pass at `da6db6159`, `src/kernel/drivers/ata.c:278-286`. Fixed: the trial wait that the previous fix put before a reset is gone, so nothing waits between judging the time left and starting it.
  - P2, performance pass at `202cc1b89`, `src/kernel/drivers/ata.c:432-441`. Fixed by the same removal: a caller with no time left waits for nothing.
  - P2, performance pass at `b26826483`, `src/kernel/drivers/ata.c:434-443`. Fixed: any counter is given up after 1,024 reads that do not move (it was 65,536 on the HPET), and the build refuses a reset allowance smaller than what that can cost.

- [x] TLB shootdown can hang after the clock layer rejects a stopped TSC
  - P1, reconciliation pass at `a279c82c4`, `src/kernel/mm/tlb.c:186-244`. Fixed for the class: one wait type in `src/kernel/smp/smp.c` ends by time, or after a bounded number of looks at a counter that does not move.
  - The shootdown, the rendezvous, the AP startup IPIs and the AP startup delays all use it. With the bound taken out, `test_cross_cpu_wait_always_ends` failed and the suite with `test_tlb_shootdown_ends_on_a_stopped_tsc` never finished.
  - P2, performance pass at `9ca183169`, `src/kernel/smp/smp.c:490-502`. Fixed: a wait that has ended stays ended when its counter runs again (`test_cross_cpu_wait_always_ends`).
  - The virtio block poll and the panic countdown are limited the same way, in place and without a test of their own. The TPM and the boot prompt are filed in [the clocksource section](TODO-08-time-filetime-management.md#18-clocksource-quality-watchdog).
- [x] Timer regression rejects the supported stopped-PMTMR fallback
  - P2, reconciliation pass at `a279c82c4`, `src/kernel/test/test_irq_timer.c:385-390`. Fixed: the test expects no counter when the PM timer was found stopped. `test_mono_stopped_clock_is_replaced` asks for a measured wait with the port present and the timer rejected.
- [x] The cited regression never exercises a measured wait restarting on another source
  - P3, reconciliation pass at `a279c82c4`, `src/kernel/test/test_irq_timer.c:405-413`. Fixed: `test_timer_stall_starts_again_on_the_next_counter` replaces the source part way and sees the whole wait run on the new one, and failed with the retry taken out.

- [x] A recovered TSC can cut AP startup delays short
  - P2, reconciliation pass at `7fab355a4`, `src/kernel/smp/smp.c:475-519`. Fixed: a counter that stands still while its rate is measured, or reads slower than any TSC, gives the longest waits (`test_tick_rate` measures a stopped counter).
- [x] The AP calibration regression still fails on a stopped TSC
  - P2, reconciliation pass at `7fab355a4`, `src/kernel/test/test_ap_bringup.c:205-220`. Fixed: a zero budget ends the measurement whatever the counter does, and the comparison with the loader is skipped when the TSC does not run.
- [x] Clock recovery fixture clears genuine stopped-source state
  - P2, reconciliation pass at `7fab355a4`, `src/kernel/time/mono_clock.c:1014-1025`. Fixed: the fixture no longer clears what the kernel had found for itself.
- [x] Q156 and section 44 still promise more than the implementation
  - P3, reconciliation pass at `7fab355a4`, `todo/answers.md:1159`. Fixed: both now say which waits the clock layer ends, which have a limit of their own and which are still open.

- [x] Intermittent TSC stalls still shorten AP startup delays
  - P2, reconciliation pass at `6b293a43c`, `src/kernel/smp/smp.c:425-442`. Fixed: an AP startup delay is shown to have passed by a counter (`timer_stall_us()`), or, when none can show it, runs at the loader's TSC rate, and at the fastest possible with no such rate. The rate measured against the tick only times waits that give up on another CPU (`test_tick_rate`).
  - P2, performance pass at `317adc5ec`, `src/kernel/smp/smp.c:526-536`. Fixed: the pause between two looks for an answer is no minimum and reads the raw TSC as before, so a dead PM timer is not tried once a millisecond. No test of its own; the abandoned-AP and late-AP boots of the matrix run it.
  - P2, performance pass at `8d1840799`, `src/kernel/smp/smp.c:536-543`. Declined, with the numbers in Q157: a stopped TSC and a CPU that never answers, together, add about a second to one boot.
- [x] Fixture teardown erases genuine fallback failures discovered during injection
  - P2, reconciliation pass at `6b293a43c`, `src/kernel/time/mono_clock.c:1025-1029`. Fixed: the fixture undoes only the sources it froze, so a failure the kernel finds meanwhile is kept (`test_mono_stopped_clock_is_replaced`).
- [x] Calibration regression still fails when the TSC stops after its initial probe
  - P2, reconciliation pass at `6b293a43c`, `src/kernel/test/test_ap_bringup.c:212-228`. Fixed: a failed measurement is told apart from a rate, and the comparison is skipped when one failed. A counter that stops on the way has its own case.

- [x] AP startup still trusts an intermittently stalled loader calibration
  - P2, reconciliation pass at `7f50fb47f`, `src/kernel/smp/smp.c:526-530`. Declined: a loader rate taken from a TSC that stalls and resumes within a millisecond is outside the failures Q158 covers. The comment and the record that claimed more are corrected.
- [x] Freeze ownership can race genuine clock replacement
  - P2, reconciliation pass at `7f50fb47f`, `src/kernel/time/mono_clock.c:1002-1028`. Declined: it needs the clock to fail by itself in the instant a test stops it (Q158).
- [x] Intermittent counter stalls still fail the live calibration regression
  - P2, reconciliation pass at `7f50fb47f`, `src/kernel/test/test_ap_bringup.c:229-244`. Declined: a live comparison that fails on a TSC that loses time is right to fail (Q158).

> **Test runner:** `bash scripts/test.sh SUITE=fs` runs the `FAT32:` and `NT file:` suites in `src/kernel/test/test_fat32.c` and `src/kernel/test/test_nt_file_native.c`; `scripts\debug\kernel\run-fs-tests.bat` on Windows.
> **Verified:** 2026-12-15 | code at `a71a74a38`, record at HEAD | 103/103 items | build OK | tests 76433 kernel + 17 user PASS | boot matrix 50/50 legs PASS | static analysis clean
> **Quality reviewed:** 2026-12-15 | Astra, 58 passes by the dispatcher's count (plan, rounds, performance, completion, reconciliation; pass_cap 55 + closing 3 spent) | closed at the cap: performance clean at `7f50fb47f`, the last reconciliation there found three P2, declined in Q158 and open in section 47 with the pass that has yet to judge them | scope: kernel-code-quality

## 45. FAT32 chain trust: one repair rule and checked successors

**Release:** 1

> **Spawned-by:** §44 (split)

The chain-correctness half of section 44: fsck stops repairing case by case, and reads and growth trust only successors the volume map can prove.

- [ ] Replace case-by-case FAT32 chain repair with one rule: fsck repairs a chain only when the whole volume map proves it consistent; otherwise it reports it and changes nothing
  - Why: section 43's last 25 commits each closed one repair case the previous fix opened (watcher steer, 2026-12-12); the class closes only with the rule.
  - Done when: one volume-wide cluster-owner map decides every repair, the per-case repair branches in `src/kernel/fs/fat32/fat32_fsck.c` are gone, and a regression covers an ambiguous map (two owners, a cycle, a short chain) changing nothing on disk.
- [ ] [plan-delivery] FAT32 reads still accept cluster 1 as a chain successor
  - P2, completion pass at `3ecd3cf4a`, `src/kernel/fs/fat32/fat32_core.c:501-507`
  - Recommendation: Reject cluster 1 as a successor and add a regression covering both a read starting in the affected cluster and a read spanning the preceding cluster.
- [ ] [plan-delivery] Failed FAT32 growth leaves the first-cluster cache stale
  - P2, completion pass at `f9da0d054`, `src/kernel/fs/fat32/fat32_ops.c:1052-1063`
  - Recommendation: Invalidate the affected directory listing when first-cluster publication succeeds or has an uncertain outcome. Add a regression starting with a zero-cluster file, failing the subsequent size update, closing and reopening, then verifying retry reuses the allocation and fsck finds no lost chain.
- [ ] Recover lost chains to `FOUND.NNN\FILENNNN.CHK` as chkdsk /f does, once the volume map proves each chain whole
  - Done when: the directory's allocation is durable before its entry is published; an unreadable FAT stops the recovery with chain order kept; an append cursor avoids rescans; a remount test reads a recovered file back.
  - Until then a volume with lost chains is never marked clean, so every mount runs the full repair pass (Q155); done when a recovered volume mounts clean.
- [ ] A FAT link cut short inside its four bytes is told from a good one: the mirror compare takes the copy that keeps the chain valid instead of always the first
  - From `05-storage-filesystems/TODO-04` section 24 (review, 2026-12-16): a directory growing from cluster 2 to 300 can leave `0x0FFFFF2C` in the first FAT, which the repair copies over the good second one, and the volume is then refused.
  - Done when: a power cut at each byte of a link, in either FAT copy, leaves a volume that mounts with every file.
- [ ] A cluster allocated for growth and not yet linked when the power fails is given back by the repair, so a full volume does not lose its last one
  - From the same review: growth now allocates on the device before it links. Done when: a crash sweep on the last free cluster ends with the free count whole and the volume clean.
- [ ] Two files on one chain on a volume marked clean: a truncate, delete or replace of one does not free or overwrite the other's data
  - From `05-storage-filesystems/TODO-04` section 25 (round 3, 2026-12-16): a scan of one directory was tried there and removed. It missed other directories, left a cut file writable and read the directory again for each delete.
  - Done when: the volume's owner map answers it without a directory read per delete, and a regression with the two files in different directories keeps both.
- [ ] Releasing a chain reports what it could not free (`fat32_free_chain` returns its result), so a replace or truncate that left clusters allocated records it for fsck instead of losing them silently (section 44 round)

## 46. FAT32 write-path performance: growth, gaps and first clusters

**Release:** 1

> **Spawned-by:** §44 (split)

The performance half of section 44: each item names the redundant FAT lookup or data-sector write to remove, and the duplicates close with the item they name.

- [ ] Incremental growth through surplus clusters still walks from the beginning
  - P2, performance pass at `4eec68e14`, `src/kernel/fs/fat32/fat32_ops.c:985-1012`
  - Recommendation: Keep the cursor at the last cluster actually zeroed when reusing surplus capacity. Preserve the physical tail separately. Add a regression that fails size publication after a large growth, then measures successor lookups during incremental recovery.
- [ ] A failed cached-tail read triggers a full-chain retry
  - P2, performance pass at `4eec68e14`, `src/kernel/fs/fat32/fat32_ops.c:318-328`
  - Recommendation: Return distinct results for a usable extent, a stale or absent extent, and an I/O failure. Fail growth immediately on the I/O failure. Test a cold cache with an unreadable proven tail and assert bounded FAT reads.
- [ ] Alternating header updates and appends repeatedly traverse the entire file
  - P2, performance pass at `4eec68e14`, `src/kernel/fs/fat32/fat32_ops.c:466-480`
  - Recommendation: When the requested index reaches or exceeds the proven tail index, start from chain_tail instead of an earlier cursor and follow checked successors as needed. Measure FAT lookups while alternating header overwrites with single-cluster appends.
- [ ] Creating and filling a FAT32 file still writes its first cluster twice
  - P2, performance pass at `3ecd3cf4a`, `src/kernel/fs/fat32/fat32_write.c:79-95`
  - Recommendation: Publish empty regular files with first_cluster zero and defer allocation to the existing fresh-cluster write path. Add a create-through-VFS regression that counts data-sector writes across creation and the first aligned write.
- [ ] Writes beyond EOF zero and rewrite the newly allocated destination cluster
  - P2, performance pass at `3ecd3cf4a`, `src/kernel/fs/fat32/fat32_ops.c:407-414`
  - Recommendation: For a newly allocated destination cluster, combine the zero-filled gap and payload using fat32_fill_fresh_cluster before linking it. Preserve the existing allocation and publication ordering. Add a sector-count regression for repeated writes with a one-sector gap beyond aligned EOF.
- [ ] Small gapped writes perform two read-modify-write cycles on the same sector
  - P2, performance pass at `3ecd3cf4a`, `src/kernel/fs/fat32/fat32_ops.c:912-917`
  - Recommendation: Defer zeroing the gap portion of the payload's first sector to the payload read-modify-write operation. Test repeated padded records within existing clusters and assert one data-sector read and write per record.
- [ ] Creating and filling a FAT32 file writes its first cluster twice
  - Close with: same finding as "Creating and filling a FAT32 file still writes its first cluster twice" in this section.
- [ ] Creating and filling a file writes its first cluster twice
  - Close with: same finding as "Creating and filling a FAT32 file still writes its first cluster twice" in this section.
- [ ] Writes beyond EOF zero and rewrite newly allocated destination clusters
  - Close with: same finding as "Writes beyond EOF zero and rewrite the newly allocated destination cluster" in this section.
- [ ] A file's chain proof survives frees of other chains: invalidate per chain (chain epochs or a cluster-owner map), not by the volume-wide `fat_gen`, so an appender beside deletes walks no chain
  - Moved from 05-storage-filesystems/TODO-04 section 17 (Q150); test: an append after an unrelated delete does no FAT lookup before the tail.
- [ ] Writes beyond EOF zero and rewrite fresh destination clusters
  - Close with: same finding as "Writes beyond EOF zero and rewrite the newly allocated destination cluster" in this section.
- [ ] Small gapped writes perform two read-modify-write cycles per sector
  - Close with: same finding as "Small gapped writes perform two read-modify-write cycles on the same sector" in this section.
- [ ] Create and rename read the whole directory several times under the volume lock
  - P2, performance pass of 05-storage-filesystems/TODO-04 section 24: separate walks look for the name, the 8.3 tail and the free slots (`src/kernel/fs/fat32/fat32_write.c`, `src/kernel/fs/fat32/fat32_dir.c`); a nearly full directory costs thousands of reads per new file.
  - Done when: one checked walk finds all three, with the end-of-directory scrub and orphan handling kept, and a test counts one read of each directory sector per create.
- [ ] A replace frees a large old chain in bounded batches
  - P2, performance pass at `d90986de9`, `src/kernel/fs/fat32/fat32_ops.c:1458-1467`: `fat32_free_chain` and `scache_flush` run under one volume-lock hold, so replacing a large fragmented file stalls every other user of the volume.
  - Release the lock between batches; keep successor checks, pending-reclaim accounting and repair marking; test that a competing metadata operation runs during the reclaim.

---

## 47. Review follow-up 4: Native signatures of the file services

> **Spawned-by:** section 44 (review)

> **User impact:** a PC with no PM timer whose TSC stalls and resumes within a millisecond while the loader measures it may start with fewer CPUs. Two other findings touch tests only, and six are fixed in the tree but no round has read the fixes.

Section 44 (Review follow-up 3: Native signatures of the file services) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

> **NTFS is not reviewed here.** The NTFS changes this section's rounds led to (`83f5480ee..6419d6fa3`), their items and their open findings are section 8 of the NTFS roadmap, with its own plan pass and its own full review -> XREF: 05-storage-filesystems/TODO-02 section 8. The passes here read everything else: the clock, the HPET, the loader's rates, ATA, kernel stacks, FAT32 and the yield benchmark.

- [x] Recovery can publish FOUND before its allocation is durable
  - Fixed at `a0b8f5afc`, confirmed by this section's plan pass (2026-12-22): the recovery is removed, lost chains stay allocated, Q151; rebuilt in section 45
  - P1, round pass at `95dcb0ab8`, `src/kernel/fs/fat32/fat32_fsck.c:747-769`
  - Recommendation: Make the recovery directory allocation and initialization durable before publishing its parent entry. Apply the same ordering to directory extensions and repaired chain links. Inject a primary FAT write failure, discard the volume instance and verify a fresh mount can recover the original data.
- [x] A transient FAT read failure destroys the original recovery chain order
  - Fixed at `a0b8f5afc`, confirmed by this section's plan pass (2026-12-22): no recovery rewrites a chain; `test_fat32_fsck_keeps_lost_chains`
  - P1, round pass at `95dcb0ab8`, `src/kernel/fs/fat32/fat32_fsck.c:726-735`
  - Recommendation: Distinguish a failed chain read from a completed traversal and stop salvage before the cycle pass whenever a chain is incomplete. Preserve the repair marker and test a transient reread failure on a nonmonotonic chain across remount.
- [x] An absent ATA device still satisfies command completion
  - Fixed at `a0b8f5afc`, confirmed by this section's plan pass (2026-12-22): done needs DRDY; zero-status cases in `test_ata_command_result_reads_errors`
  - P1, round pass at `95dcb0ab8`, `src/kernel/drivers/ata.c:141-148`
  - Recommendation: Reject an absent-device status before accepting completion. Add status-sequence assertions for zero immediately and zero following BSY or DRQ.
- [x] A timed-out ATA data phase is handed to the next transaction
  - Fixed at `a0b8f5afc`, to be confirmed by this section's round: `ata_channel_idle`, one SRST, then refusal
  - The boot probe was left out: it asked the slave after the master's IDENTIFY had timed out. Since 2026-12-22 `ata_probe_drives` stops at a master that failed (`Storage: the ATA probe leaves a failed channel alone`)
  - P2, round pass at `95dcb0ab8`, `src/kernel/drivers/ata.c:429-447`
  - Recommendation: Require an idle channel before programming another command and put a timed-out transaction through bounded recovery or mark the channel unavailable. Assert that a second transaction cannot program registers while the previous DRQ remains asserted.
- [x] Incomplete recovery still reports a clean filesystem to callers
  - Fixed at `a0b8f5afc`, confirmed by this section's plan pass (2026-12-22): there is no recovery to be incomplete; since `ad813b4d9` a volume with kept chains is also not marked clean
  - P2, round pass at `95dcb0ab8`, `src/kernel/fs/fat32/fat32_fsck.c:919-924`
  - Recommendation: Propagate a distinct incomplete-recovery result through fsck and mount, retain the dirty indication, and report outstanding recovery accurately while allowing the intended degraded mount. Assert the public dirty result and actual remount behavior.
- [x] Recovery repeatedly rescans the entire growing directory
  - Fixed at `a0b8f5afc`, confirmed by this section's plan pass (2026-12-22): removed; the append cursor is in section 45's recovery item
  - P2, round pass at `95dcb0ab8`, `src/kernel/fs/fat32/fat32_write.c:123-135`
  - Recommendation: Use a recovery-specific append cursor for the newly created directory and its monotonically generated short names. Retain checked allocation and publication ordering. Add a many-orphan fixture with a device-read bound proportional to the recovered entries.

- [x] The reconciliation pass of section 44's last state is owed: Q158, and the commit that corrects the startup delay comment
  - Read by this section's completion pass at `fe7721059`: the comment is right, the benchmark is superseded by `99349e04b`, and Q158's three limits hold
  - The pass cap ended the chain before any pass judged them. Q158 declines the three findings below, so a pass first says whether its limits hold; a finding it upholds is fixed here.
  - It also covers `b0a55fc5e`, which no pass has read: `user/test/test_perf_syscall.c` takes rounds for 10^9 cycles and judges the best, because one round at the start measured the CI engine and not the kernel.
- [x] AP startup still trusts an intermittently stalled loader calibration
  - One stall is fixed: the loader's Stall measurement counts only samples that agree, where it took the smallest (`boot_recovery: TSC calibrated against Stall, or unknown`). A counter that stalls again and again is declined by Q158
  - P2, reconciliation pass at `7f50fb47f`, `src/kernel/smp/smp.c:526-530`
  - Recommendation: Use the conservative maximum for minimum delays whenever no independent counter proves elapsed time. Add a regression covering a plausible but underestimated loader rate followed by recovery.
- [x] Freeze ownership can race genuine clock replacement
  - Declined by Q158, which the plan pass found defensible: a test fixture need not survive a genuine clock failure in the instant it injects one
  - P2, reconciliation pass at `7f50fb47f`, `src/kernel/time/mono_clock.c:1002-1028`
  - Recommendation: Serialize fixture ownership and restoration with real clock transitions, and distinguish synthetic rejection from genuine rejection. Exercise a real replacement between source selection and freeze publication.
- [x] Intermittent counter stalls still fail the live calibration regression
  - Declined by Q158, which the plan pass found defensible: a live calibration test that fails on a TSC that loses time is right to fail
  - P2, reconciliation pass at `7f50fb47f`, `src/kernel/test/test_ap_bringup.c:229-244`
  - Recommendation: Separate calibration arithmetic assertions from live counter qualification. Detect interrupted progress and exclude invalid samples before asserting against the loader. Add a deterministic intermittent-stop-and-recovery case.
- [x] Plan pass: `test_perf_syscall` ends when the TSC stops and counts no round of no cycles (`measure`, four cases on a counter it drives itself)
- [x] Round 1: an ATA read, and IDENTIFY, counts only once the command ended without error; a disk that vanished inside the last sector had its made-up words returned as good data (`Storage: an ATA read counts once it ended`)
- [x] Round 1: a disk that ran out of time ready, its data never offered, has its channel reset before the next command (`Storage: late ATA data answers no other command`)
- [x] Round 1: the loader no longer trusts the first PM timer sample, nor Stall samples that disagree (rule replaced in round 2)
- [x] Round 1: a startup minimum trusts a measured TSC rate only when the TSC is invariant (`smp_delay_hz`)
- [x] Round 1: the kernel finds the PM timer by the loader's rule, `X_PM_TMR_BLK` first (`acpi_get_pmtimer_port`)
- [x] Round 1: the clock test's freeze takes the PM timer's writer lock, so no tick banks a newer count than the frozen one
- [x] Round 1: `test_perf_syscall` stops after one to two seconds whatever the TSC rate
- [x] Round 1: the FAT32 page and `fat32_run_fsck` say lost clusters are kept, and `tests/perf-baseline.json` describes what the benchmark measures
- [x] Round 2: any read that ran out of time has its channel reset first, one still busy at the end included; its late data could answer the next read (`Storage: late ATA data answers no other command`)
- [x] Round 2: the loader publishes a TSC rate only once five windows in a row agree on it to 1/32, as their median, against the PM timer and Stall alike (`boot_rate_add`); a window that measured nothing is passed over
- [x] Round 2: a disk read or write of more than one command holds on the ATA driver is split; the count was cut to 8 bits and the rest reported as done (`Storage: an ATA read of any count`)
- [x] Round 2: `test_perf_syscall` gates on the eighth fastest yield (the tenth since the redesign after round 4), and its stopped counter test runs with a stopped clock too
- [x] Round 2: the ATA tests give the ports back before an assertion logs, and `tests/perf-baseline.json` holds measured values with a unit each
- [x] Round 3: a fake ATA disk takes the channel ready and gives the real one its state back, a reset still owed included (`ata_test_set_io`), and its resets are not logged to a disk
- [x] Round 3: a write of any count is tested through a disk that checks each word, and one refused part way sends no more (`Storage: an ATA write of any count`)
- [x] Round 3: too few yields to tell is a failure of `test_perf_syscall`, and only a counter that stopped before it could be told is a skip
- [x] Round 3: both rate estimators are tested as a class, one interruption at every position and of several lengths; two in one measurement are out of scope (`todo/answers.md` Q158)
- [x] Found by that work: started on the HPET, the clock stood still until the HPET caught up with the boot ticks (about a second), so waits on it ended early (`mono_clock_init`)
- [x] Found by that work: a new kernel stack still held what a dead program left in its frames; `kstack_alloc` clears it. The same writes made a yield five times as slow under TCG
- [x] Round 4: a 32-bit HPET count goes on past its wrap (`hpet_extend`, kept by the timer tick); a wrap under the new anchor could have stopped the clock
- [x] Redesign after round 4: a pass of `test_perf_syscall` proves eight truly quick yields whatever one standstill did, swept over 0 to 12 of them; one that leaves too few to tell is a skip
- [x] Round 4: a new kernel stack is cleared after its guard is in place, and the guard page is never written

- [x] HPET rollover can permanently freeze monotonic time
  - Fixed at `dab893d3c`: `hpet_extend` carries a 32-bit count past its wrap (the round 4 item above); round 5 read it and named nothing there
  - P1, round pass at `d6f8f18e4`, `src/kernel/time/mono_clock.c:281-287`
- [x] A damaged NTFS run can prevent read progress indefinitely
  - Fixed at `dab893d3c`; reviewed with the rest of NTFS -> XREF: 05-storage-filesystems/TODO-02 section 8
  - P1, round pass at `d6f8f18e4`, `src/kernel/fs/ntfs/ntfs_io.c:107-115`
  - Recommendation: Validate run extents during decoding and calculate the remaining byte span with checked arithmetic. Reject any selected run that cannot produce a positive chunk. Add a damaged-run regression that requires an error.
- [x] One counter pause still changes the yield gate from failure to success
  - Fixed at `99349e04b`: the redesign after round 4 above, swept over 0 to 12 quick yields
  - P2, round pass at `d6f8f18e4`, `user/test/test_perf_syscall.c:114-126`
  - Recommendation: Use independently corroborated measurements or classify measurements whose verdict depends on either potentially shortened sample as inconclusive and repeat them. Add the six-quick-yield reproduction with the production span and ceiling.
- [x] Nonresident NTFS reads ignore the initialized data boundary
  - Fixed at `dab893d3c`; reviewed with the rest of NTFS -> XREF: 05-storage-filesystems/TODO-02 section 8
  - P2, round pass at `d6f8f18e4`, `src/kernel/fs/ntfs/ntfs_io.c:263-264`
  - Recommendation: Read only the requested intersection with initialized data and zero the remaining logical bytes. Test reads wholly beyond init_size and reads crossing it inside an 8 KiB cluster.
- [x] Performance: one ATA command takes 256 sectors, its count sent as 0, so a 128 KiB write is one command and one cache flush (`Storage: an ATA write of any count`)
- [x] Performance: a 32-bit HPET reader writes the shared count only once it is 1/256 of a wrap old, so a gap of nearly a whole wrap between reads still counts; the tick renews it for an HPET that is not the clock (`hpet_count_from`)
- [x] Performance 2: a 32-bit HPET reader held up for a whole wrap reads again (`HPET: a 32-bit counter goes on`)
- [x] Performance: the PM timer's port and width are read from the FADT once, when the table is taken

- [x] [record] The yield baseline describes the superseded eighth-fastest gate
  - Fixed: the text names the tenth fastest and its limits, and the expected values are measured again, two runs on each engine
  - P3, completion pass at `fe7721059`, `tests/perf-baseline.json:33-35`
  - Recommendation: Describe the tenth-fastest statistic and both measurement limits. Verify or refresh the expected values using the redesigned benchmark and mark the earlier checklist descriptions as superseded.
- [x] [plan-delivery] The ATA write fixture checks only one word per sector
  - Fixed: every word carries its place, in the read test too; a driver that repeats the first word fails (`Storage: an ATA write of any count`)
  - P3, completion pass at `fe7721059`, `src/kernel/test/test_storage.c:1430-1435`
  - Recommendation: Initialize every word with a deterministic pattern incorporating its sector and position, then compare every received word against that pattern while retaining the partial-refusal and flush assertions.
- [x] [record] Calibration agreement is over valid samples, not consecutive windows
  - Fixed: skipping a window that measured nothing is meant; Q158, the loader page and the Round 2 item above say so
  - P3, completion pass at `fe7721059`, `include/boot/boot_recovery_helpers.h:858-866`
  - Recommendation: Specify five agreeing nonzero samples in the record and documentation if skipping invalid windows is intentional. Otherwise reset the agreement history on rejected windows and cover the interrupted sequence.

- [x] Performance pass on `45012fa45`: an ATA read that ran out of time as it ended left the next command half its time to wait before a reset
  - Fixed: the channel is due for a reset at once (`ata_end_command`), as it is for data still asked for after a write or a flush (`Storage: an ATA command that never ended`)
  - Performance pass on `c1f23e4e8`: the same wait after an error with data still asked for. The next command looks once, then resets (`ata_command_failed`), in both waits
  - Performance pass on `33dbe7ed5`: the boot probe of a slave left the same waits to the master. Every failed command now leaves the channel through two functions, and the probe selects the master again (`Storage: a failed ATA slave holds up no master`)
  - Performance pass on `9d14735a5`: a disk gone between two sectors was waited for until the deadline. A status of 0, read twice, now ends the wait (`Storage: a vanished ATA disk is not waited for`); a floating bus (0xFF) reads as a busy disk and keeps the deadline
  - Performance pass on `2870b520e`: the second read of a passing 0 is itself the answer, so a disk ready on it is not given up at the deadline
  - One function for every wait and reset, with a test of the class: `04-drivers-hardware/TODO-13` §13
  - Declined for a disk still busy with a write or a flush: it may be storing, and a flush may take longer than the 5 s a caller waits, so a reset each time would never let it end
- [x] The yield baseline incorrectly promises a skip whenever fewer than ten yields are timed
  - Fixed: a skip only when the counter was seen to stand still, a failure otherwise; the span is 10^9 cycles or two changes of the uptime second
  - P3, reconciliation pass at `5a84ea7ea`, `tests/perf-baseline.json:33`
  - Recommendation: Describe the one-billion-cycle span and uptime bound. State that fewer than ten timed yields skip only when a counter standstill was observed, otherwise they fail.

- [x] A null ATA read buffer selects the write path (P3, reconciliation pass at `ed705fa2e`): no caller passes one; filed in 04-drivers-hardware/TODO-13 section 13

**Test checkpoint:** the storage, boot, X86 and filesystem suites pass on KVM and TCG, and the boot matrix passes but for `map:tcg-96M`.

> **Test runner:** `scripts/debug/kernel/run-storage-tests.bat` and `scripts/debug/run-all-tests.bat` | expected: 0 failed
> **Notes:**
> - Every ATA command that fails leaves the channel through `ata_command_failed` or `ata_command_abandoned`; the next command finds it ready, looks once, or resets it.
> - Loader rates need five windows that agree (`boot_rate_add`); the yield benchmark judges the tenth fastest of its samples (Q158).
> - A 32-bit HPET counts on across wraps in `hpet_count_from`, renewed by the tick when it is not the clock.
> - Limits: one function for every ATA wait is 04-drivers-hardware/TODO-13 section 13; the LAPIC rate from one sample is `02-kernel-core/TODO-08` section 23; NTFS is 05-storage-filesystems/TODO-02 section 8.
>
> **Verified:** 2026-12-22 | code at `ed705fa2e` | 47/47 items | build OK | tests 116660 kernel + 17 user PASS, smoke PASS, static analysis clean | at `2870b520e`, one ATA fix earlier: TCG 116619 + 17 PASS, boot matrix 52/53 legs PASS, `map:tcg-96M` fails its wallpaper decode for want of one 14 MiB run
> **Accepted:** [M] A large image decode needs one run of frames and fails on a small machine -> XREF: 03-memory-concurrency/TODO-03 §3 (item: "Image decoding (`src/kernel/image.c`) and the accessibility tree's pool (`src/desktop/ui_access_tree.c`) take their large buffers from vmalloc" at line 437)
> **Quality reviewed:** 2026-12-22 | Astra, 21 returned passes (3 plan, 5 round, 10 performance, 1 completion, 2 reconciliation) | round chain stopped by the spiral detector, its NTFS findings filed in section 53 and 05-storage-filesystems/TODO-02 section 8; performance clean and reconciliation at P3 on `ed705fa2e` | scope: kernel-code-quality

---

## 48. File names in every script through the native calls

> **Spawned-by:** root

> **User impact:** a program that lists a folder gets Cyrillic, Chinese or accented names as wrong characters, and cannot open, create, rename or delete such a file by its real name, though the disk holds it correctly.

The file systems and the VFS use UTF-8, and FAT32 stores every script since 05-storage-filesystems/TODO-04 section 25. The native file calls still copy one byte to one UTF-16 unit, or refuse a unit above 0x7F (`src/kernel/nt/nt_file.c`, the directory query in `src/kernel/nt/nt_syscall.c`).

- [x] Names in: paths for create, open, delete, attribute queries and the current directory go through `nt_wname_to_utf8` (`src/kernel/nt/nt_unicode.c`) into `VFS_MAX_PATH` buffers
  - A rename's new name converts into `VFS_MAX_NAME`; the directory pattern stays UTF-16, checked and folded by `nt_dir_name_expr` (`src/kernel/nt/nt_file.c`)
- [x] Names out: directory records, the file name query, the volume label and the current directory are UTF-16 through `nt_utf8_to_wname`; records are sized in units
- [x] A record's short name is the stored 8.3 alias, OEM decoded with its case, in `vfs_dirent.short_name[VFS_SHORT_NAME_MAX]` (asserted equal to `FAT32_SFN_STR`)
- [x] A file name query reads `vfs_node_name()` (`src/kernel/fs/vfs.c`), copied under the FAT32 or IXFS volume lock its rename takes
- [x] The PEB strings are UTF-16 from UTF-8 through `peb_build_ustr` (`src/kernel/sched/task.c`), bounded by the page end, the same conversion as the native query
- [x] The volume label is the handle's own volume's (`vfs_volume_label`: FAT32 OEM-decoded, IXFS `s_volume_name`), empty with no op
- [x] The pattern is folded UTF-16 by the compiled table (`rtl_upcase_char`, as FAT32 lookup folds), names fold the same way, and `?` is one UTF-16 unit
- [x] The one conversion is `src/kernel/nt/nls_cp.c`; the byte copies in `src/kernel/nt/nt_file.c` and the directory query are gone
- [x] A ring-3 test (`user/test/test_fileio.c`) creates, lists, opens in another case, renames and deletes a Cyrillic, Chinese and emoji name on X:, and creates, lists, opens and deletes it on C:
- [x] Rename takes the DELETE right on the handle, as on Windows, not write access
- [x] Commit: `"nt: file names in every script through the native calls"`

→ XREF: 05-storage-filesystems/TODO-04 §25 (the names on the disk), §27 (names and paths as long as Windows allows); 02-kernel-core/TODO-14 §4 (item: "UTF-16 decode for `UNICODE_STRING` inputs (kernel-wide)", the registry and object names); 05-storage-filesystems/TODO-06 §3 (item: "Names in every script", the C: case fold, collision policy and native rename); 02-kernel-core/TODO-05 §3 (item: "Add `ObpReferenceObjectByHandle`", a query racing the last close of its handle)

**Test checkpoint:** the ring-3 test passes on both volumes, and fails with the byte-per-unit copy put back; kernel tests refuse an unpaired surrogate and an embedded NUL, size a record in units, fold an accented pattern, and read the file name, the current directory and the PEB folder back as the UTF-16 written.

> **Test runner:** `scripts/debug/kernel/run-fs-tests.bat` (fat32: names in every script through the native calls), `run-abi-tests.bat` (PEB/TEB: process strings in every script), and `test_fileio.exe` on boot

> **Notes:**
> - Names cross the native calls as UTF-16 and live as UTF-8 in the VFS, converted only in `src/kernel/nt/nt_unicode.c` over `nls_cp.c`.
> - Directory records carry the stored 8.3 alias; a pattern matches the long name or the alias, one record per entry.
> - `vfs_ops` gained `name` and `volume_label`, implemented by FAT32 and IXFS under their volume locks.
> - Rename needs the DELETE right, as on Windows; its destination is refused past `VFS_MAX_PATH`.
> - One decoder, `nt_file_oa_path`, reads every native path; a volume root is named `\`.
> - Volume serial, sizes, file system name and the root-entry label are section 49's; `NtDeleteFile` on a folder and handle-relative names are section 50's.

- [x] FAT32 short-name conversion overruns the proposed 13-byte field: the field is `VFS_SHORT_NAME_MAX` (38)
  - P1, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2709`
  - Recommendation: Store the rendered alias in a field sized for FAT32_SFN_STR and convert it from UTF-8 exactly once. Test a full-width extended-OEM alias with an accompanying long name and verify adjacent storage remains intact.
- [x] IXFS lookup disagrees with the Unicode pattern fold: filed in 05-storage-filesystems/TODO-06 §3 (item: "Names in every script")
  - P2, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2710-2712`
  - Recommendation: Include IXFS comparison and hashing in the plan, using identical Unicode folding for both. Define handling for existing names that become equivalent and exercise genuine Cyrillic case changes in both linear and indexed directories.
- [x] UTF-8 expansion lets an IXFS create or rename truncate a name: refused here (`ixfs_name_storable`); its own status is 05-storage-filesystems/TODO-06 §12 (item: "Reject over-length names")
  - P2, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2707`
  - Recommendation: Reject encoded components exceeding each filesystem's actual storage capacity before any create or rename mutation. Test the IXFS byte boundary with multibyte names and verify rejection preserves the original directory entry.
- [x] Renaming in an indexed IXFS directory leaves the new name unreachable: the hash is dropped on rename here; the indexed test is 05-storage-filesystems/TODO-06 §3 (item: "A native rename reaches IXFS")
  - P2, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2712`
  - Recommendation: Include IXFS rename index invalidation under the existing volume lock. Run the Unicode lifecycle test in a directory above the hash threshold with old and new names in different buckets, then immediately reopen and delete the renamed file.
- [x] Fold-equivalent IXFS entries can cause deletion of the wrong file: filed in 05-storage-filesystems/TODO-06 §3 (item: "Two existing entries equal under the fold")
  - P1, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2722-2724`
  - Recommendation: Define a non-destructive collision policy for existing equivalent names. Resolve exact spellings consistently across indexed and linear lookup and mutation, reject ambiguous destructive requests, and test two distinct pre-existing files containing different data above and below the threshold.
- [x] Native IXFS rename cannot reach IXFS: `ixfs_finddir` sets the parent here; the handle rename test on C: is 05-storage-filesystems/TODO-06 §3 (item: "A native rename reaches IXFS")
  - P2, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2728-2730`
  - Recommendation: Include IXFS parent and open-file identity management in the plan. Maintain a valid parent relationship under the volume lock and implement rename by stable open-file identity. Exercise the actual native handle rename on C: in both directory sizes.
- [x] Rename can create a second entry equal to an existing destination: filed in 05-storage-filesystems/TODO-06 §3 (item: "Rename refuses a destination")
  - P2, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2725-2730`
  - Recommendation: Check folded destination uniqueness and source identity within the same IXFS volume-lock acquisition as the rename. Allow a case-only rename of the same entry, reject a different existing destination with a collision status, and verify both files survive rejection.
- [x] Changing ObjectName encoding breaks existing native-call test clients: every producer migrated to UTF-16
  - P2, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2707`
  - Recommendation: Inventory existing native file-call producers and migrate their ObjectName buffers and byte counts to genuine UTF-16 in the same change. Preserve the existing assertions and run the affected native and FAT32 suites alongside the new ring-3 test.

- [x] Concurrent rename can produce a torn UTF-16 file name: the name is copied under the volume lock
  - P2, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2708`
  - Recommendation: Specify a VFS name snapshot synchronized with the filesystem's rename operation. Convert and size that immutable snapshot once. Test overlapping queries and renames between different multibyte names, accepting only either complete name.
- [x] A Unicode current directory is corrupted when the process environment block is rebuilt: `peb_build_ustr` decodes it
  - P2, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2708`
  - Recommendation: Include the PEB current-directory producer in the migration. Decode cwd_snap through nls_cp.c with bounded destination capacity and correct counted lengths. Add an exec regression comparing the initial PEB directory with the native query.
- [x] An existing registered test explicitly requires valid Unicode patterns to fail: now an accented fold succeeds
  - P3, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2710-2712`
  - Recommendation: Explicitly replace the obsolete ASCII rejection assertion with a successful accented-character fold assertion. Preserve malformed-input coverage using an unpaired surrogate, and update the direct matcher fixtures for the new UTF-16 representation.

- [x] FAT32 short-name storage can overrun adjacent fields: `_Static_assert(VFS_SHORT_NAME_MAX == FAT32_SFN_STR)`
  - P1, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2709`
  - Recommendation: Make the FAT32_SFN_STR capacity an explicit implementation requirement and test an extended-OEM alias with adjacent-storage canaries.
- [x] The native current-directory setter still rejects the planned Unicode folder: set and read back in Cyrillic
  - P2, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2707-2711`
  - Recommendation: Include NtSetCurrentDirectory in the STRICT conversion migration. Exercise native chdir, exec, PEB readback and NtQueryCurrentDirectory against the original UTF-16 path.
- [x] The existing FAT32 alias renderer changes the spelling stored on disk: `fat32_short_name_stored` keeps it
  - P2, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2709`
  - Recommendation: Separate faithful OEM alias decoding from listing presentation. Verify the exact UTF-16 short-name spelling in both directory information classes against a known raw alias.
- [x] UTF-8 replacement decoding cannot recover the FAT32 volume label: decoded from OEM at the file system
  - P2, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2708`
  - Recommendation: Specify a handle-bound volume-label source and decode FAT32 OEM bytes at the filesystem boundary. Test a non-ASCII mounted label, its exact UTF-16 byte count and an undersized reply.

- [x] Filesystem locking does not protect the queried node from concurrent close: owned by 02-kernel-core/TODO-05 §3 (item: "Add `ObpReferenceObjectByHandle`")
  - P1, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2710-2712`
  - Recommendation: Specify an acquisition protocol that keeps both the file object and its open VFS node alive through snapshot completion. Coordinate with TODO-05 section 3 and test a last-handle close and reuse paused between lookup and callback for both queries.
- [x] UTF-8 expansion makes a successfully created path impossible to delete or query by name: every path buffer is `VFS_MAX_PATH`
  - P2, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2707`
  - Recommendation: Require consistent VFS_MAX_PATH byte capacity for native path destinations, with independent UTF-16 capture bounds. Add a nested multibyte path regression crossing 259 UTF-8 bytes that creates, reopens, queries attributes and deletes the same file.

- [x] Rename can create a destination beyond the native path limit: `STATUS_NAME_TOO_LONG`, old name kept
  - P2, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2707`
  - Recommendation: Require validation of the complete UTF-8 destination independently of unveil before rename mutates the directory. Test a nested FAT32 path with a multibyte replacement crossing the limit, checking rejection and preservation of the old name.
- [x] Legacy directory enumeration can consume a truncated Unicode name: whole name or `STATUS_BUFFER_OVERFLOW`, cursor kept
  - P2, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2708`
  - Recommendation: Specify the class 0 encoding and preserve its existing caller ABI. Require a complete encoded name and terminator before advancing the cursor, and test a short buffer ending inside a multibyte character followed by a successful retry.

- [x] Directory searches can miss an entry by its stored 8.3 name: `dirq_entry_matches` tries both, one record
  - P2, plan pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2709-2713`
  - Recommendation: Require both enumeration paths to match the captured expression against the long name or the decoded stored alias, returning each entry once. Test an alias-only exact match, an alias-only wildcard match and a pattern matching both names. Ensure record-size optimizations remain valid when the alias matched.

- [x] Open and delete resolve the same native name on different drives: one decoder, `nt_file_oa_path`, for create, open, delete and the attribute query
  - P1, round pass at `44d8c16eb` (tree), `src/kernel/nt/nt_file.c:87-114`; test "its \??\ name is found by the attribute query"
- [x] Ring-3 Unicode tests can delete files they did not create: the test touches only names its exclusive create made
  - P1, round pass at `44d8c16eb` (tree), `user/test/test_fileio.c:781-863`
- [x] Empty counted names can delete the current directory: an empty name is `STATUS_OBJECT_NAME_NOT_FOUND` in the shared decoder
  - P2, round pass at `44d8c16eb` (tree), `src/kernel/nt/nt_file.c:103-114`; test "an empty name deletes nothing"
- [x] Rename validates the destination against a stale parent path: filed in 05-storage-filesystems/TODO-04 §27 (item: "Renaming a folder checks its open descendants' paths")
  - P2, round pass at `44d8c16eb` (tree), `src/kernel/nt/nt_file.c:707-728`; the class is a renamed parent lengthening every open descendant's path
- [x] Directory DELETE opens do not acquire the promised share reservation: owned by 05-storage-filesystems/TODO-04 §22 (item: "Directory opens honour native ShareAccess")
  - P2, round pass at `44d8c16eb` (tree), `src/kernel/nt/nt_file.c:565-572`
- [x] IXFS name snapshots return the most recent lookup spelling: `ixfs_finddir` names the node with the stored entry
  - P2, round pass at `44d8c16eb` (tree), `src/kernel/fs/ixfs/ixfs_ops.c:370-395`; test "ixfs: a lookup in another case keeps the file's own spelling"
- [x] FAT32 root name queries report the wrong drive: `vfs_node_name` names a mount root `\`
  - P2, round pass at `44d8c16eb` (tree), `src/kernel/fs/fat32/fat32_ops.c:2010-2029`
- [x] Changing from a Unicode folder back to its root fails: `NtSetCurrentDirectory` takes any directory, a mount root included
  - P2, round pass at `44d8c16eb` (tree), `src/kernel/nt/nt_process.c:1110-1116`
- [x] PEB command lines truncate UTF-8 before measuring UTF-16: the line is built in bytes and cut between characters where its UTF-16 fills (`nt_utf8_fit_units`)
  - P2, round pass at `44d8c16eb` (tree), `src/kernel/sched/task.c:3709-3723`; test "PEB/TEB: the command line is cut between characters"
- [x] FAT32 labels and aliases break under the supported UTF-8 OEM policy: each run of bytes past ASCII is decoded whole
  - P2, round pass at `44d8c16eb` (tree), `src/kernel/fs/fat32/fat32_parse.c:96-110`; test "fat32: an 8.3 name and a label are decoded whole in the OEM page"
- [x] FAT32 volume queries ignore the root-directory volume label: filed in section 49 (item: "The FAT32 label is the root directory's volume-label entry")
  - P2, round pass at `44d8c16eb` (tree), `src/kernel/fs/fat32/fat32_ops.c:2032-2048`
- [x] Alias matches invalidate the minimum record-size optimization: on a volume with aliases (`vfs_ops.short_names`) the bound is one unit
  - P3, round pass at `44d8c16eb` (tree), `src/kernel/nt/nt_syscall.c:1155-1158`; test "and the batch holds the second entry too"
- [x] Partial file-name replies can end with an unpaired high surrogate: a cut pair is left out
  - P3, round pass at `44d8c16eb` (tree), `src/kernel/nt/nt_file.c:471-476`
- [x] The C: ring-3 listing assertion can silently skip or accept stale data: the open is asserted, the reply poisoned and every unit compared
  - P3, round pass at `44d8c16eb` (tree), `user/test/test_fileio.c:843-854`
- [x] The stored-alias tests use the result as their own oracle: known raw aliases decoded in two code pages (UTF-8 and 437), and `_~1.T` asserted through an alias-only wildcard listing
  - P3, round pass at `44d8c16eb` (tree), `src/kernel/test/test_fat32.c:11047-11090`
- [x] The rename snapshot and extended-record overflow contracts lack targeted regressions: a one-unit-short emoji record overflows and the retry returns it whole
  - P3, round pass at `44d8c16eb` (tree), `src/kernel/test/test_fat32.c:11184-11198`; an overlapping rename needs a pause inside the rename that no test hook offers, so the lock is held by review

- [x] The shared path decoder ignores RootDirectory: a name relative to a directory handle is `STATUS_NOT_SUPPORTED`, as rename already refuses it; relative names are section 50's
  - P1, round pass 2 at `44d8c16eb` (tree), `src/kernel/nt/nt_file.c:101-119`; test "a name relative to a directory handle is refused"
- [x] The new IXFS spelling test deletes an existing file after a create collision: it touches nothing unless its exclusive create made the file
  - P1, round pass 2 at `44d8c16eb` (tree), `src/kernel/test/test_fat32.c:11028-11044`
- [x] PEB command lines still truncate before UTF-16 sizing: `peb_build_cmdline_cwd` sizes the UTF-8 three bytes a unit (a page run above 4 KB) and sets aside the directory's units, not its bytes
  - P2, round pass 2 at `44d8c16eb` (tree), `src/kernel/sched/task.c:3709-3730`; test "PEB/TEB: a long command line in any script is whole"
- [x] NtSetCurrentDirectory can select a different drive from native open: it normalizes through `nt_file_path_normalize`, as every native path does
  - P2, round pass 2 at `44d8c16eb` (tree), `src/kernel/nt/nt_process.c:1090-1099`; test "a device-prefixed folder on the fixture becomes current"
- [x] Native metadata queries still classify mounted roots as ordinary files: every reply tests the directory bit
  - P2, round pass 2 at `44d8c16eb` (tree), `src/kernel/nt/nt_file.c:1125-1130`; tests "and name a directory", "as a directory"
- [x] Exact-fit PEB command lines lose their final character: the line takes every unit left after the directory and both NULs
  - P2, round pass 3 at `44d8c16eb` (tree), `src/kernel/sched/task.c:3632-3651`; test "PEB/TEB: a command line that fills its room is whole"
- [x] Allocation failure silently replaces argv with the image name: the buffer is sized from the quoted argv, and a failed one fails the exec (`peb_alloc_for_task` returns NULL)
  - P2, round pass 3 at `44d8c16eb` (tree), `src/kernel/sched/task.c:3636-3656`; same test, "a buffer that cannot be had fails the build"
- [x] IXFS name queries remain stale after a completed VFS rename: `ixfs_rename` renames the cached node and drops the folder's hash index, under the volume lock
  - P2, round pass 3 at `44d8c16eb` (tree), `src/kernel/fs/ixfs/ixfs_ops.c:370-394`; test "ixfs: a rename names an open file, and delete-on-close deletes"
- [x] IXFS delete-on-close deleted nothing: `ixfs_finddir` records the folder as the node's parent, the one `vfs_release` unlinks through, as FAT32 does
  - Found writing the rename test; the hash-indexed rename case waits on 05-storage-filesystems/TODO-06 section 10 (128 inodes leave no folder of 65)
- [x] Native IXFS rename can make a file unreachable: the native rename refuses a separator, "." and ".." (`STATUS_OBJECT_NAME_INVALID`); IXFS refuses any name Windows refuses (`ixfs_name_storable`)
  - P1, round pass 4 at `44d8c16eb` (tree), `src/kernel/fs/ixfs/ixfs_ops.c:621-623`; test "a rename to a path or a dot name is refused", "a name with a reserved character is not stored"
- [x] Directory delete-on-close can orphan children after a read failure: a missing or unreadable listing block refuses the delete
  - P1, round pass 4 at `44d8c16eb` (tree), `src/kernel/fs/ixfs/ixfs_ops.c:856-878`; test "IXFS: a folder with an unreadable listing is not deleted"
- [x] Invalid rename targets return the wrong NTSTATUS: a control character or any of `" * : < > ? |` is `STATUS_OBJECT_NAME_INVALID` too, whatever `ReplaceIfExists` says
  - P2, round pass 5 at `44d8c16eb` (tree), `src/kernel/nt/nt_file.c:738-742`; IXFS create and rename guards and a missing listing block now have tests of their own (two P3s)
- [x] Control-character rejection has its own test: a name with U+001F is refused by the native rename (both `ReplaceIfExists` values) and by IXFS create and rename
  - P3, round pass 6 at `44d8c16eb` (tree), `src/kernel/test/test_fat32.c:11059-11071`
- [x] FAT32 can scan an entire directory after the last possible record fits: an expression longer than an 8.3 alias (12 units) bounds the batch on an aliased volume
  - P2, performance pass at `44d8c16eb` (tree), `src/kernel/nt/nt_syscall.c:1103-1108`; test "and reads no entry once no other match could fit" (4 reads before, 1 after)
- [x] The other performance findings: FAT32 renders the alias after the volume lock, PEB sizes the line exactly (`argv_cmdline_len`), IXFS reads each listing block once and stops at a child
  - Three P3s, performance pass at `44d8c16eb` (tree); the double decode of a matched name is filed in section 50
- [x] Zero-capacity encoding returns 0 again: `argv_to_cmdline` with no room counts nothing, NULL or not; counting is `argv_cmdline_len` alone
  - P3, round pass 7 at `44d8c16eb` (tree), `src/kernel/env.c:1344-1347`; a second P3 (count cache-hit block reads) rejected: no device-level count sees a cached read
- [x] A literal that cannot be an 8.3 alias (ten letters with no dot, a four-letter extension) bounds the batch too: `dirq_alias_can_match` checks the 8.3 shape
  - P2, performance pass 2 at `44d8c16eb` (tree), `src/kernel/nt/nt_syscall.c:1117-1121`; and `argv_cmdline_len` stops counting at the room the PEB has (P3)
- [x] The alias bound follows what the renderer can emit (a damaged base may hold dots), and a capped count returns the moment it reaches the cap
  - Two P3s, performance pass 3 at `44d8c16eb` (tree), `src/kernel/nt/nt_syscall.c:1008-1010` and `src/kernel/env.c:1306-1335`
- [x] The counter returns as its count reaches the cap, and an 8.3-shaped literal (`ABCDEFGH.TXT`) is tested to keep a batch reading
  - Two P3s, round pass 8 at `44d8c16eb` (tree), `src/kernel/env.c:1284-1286` and `src/kernel/test/test_nt_file_native.c:2208-2257`
  - Round pass 9 clean; performance pass 4 P3 (one argument read past a full cap) rejected: at most 4,095 bytes once per exec, the bytes the writer copies anyway

- [x] [plan-delivery] The X: listing test lists by the whole lower-case name, so no earlier entry on X: can answer first
  - P3, completion pass at `44d8c16eb`, `user/test/test_fileio.c:804-811`
  - Recommendation: Use the complete case-varied component as the expression, or continue enumeration until the created name is found or the directory is exhausted.
- [x] [record] The UTF-16 conversion item names its three paths: full paths, the rename component (`VFS_MAX_NAME`) and the folded pattern
  - P3, completion pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2709`
  - Recommendation: Describe full paths, rename components and folded directory expressions separately, using their actual buffer limits and conversion functions.
- [x] [record] The kernel-wide UTF-16 cross-reference names 02-kernel-core/TODO-14 section 4, where the item is
  - P3, completion pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2721`
  - Recommendation: Change the TODO-14 cross-reference to section 4.
- [x] [record] IXFS follow-ups name what shipped here (parent link, hash drop, the name check) and keep what is left in TODO-06 sections 1 and 3
  - P3, completion pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2741-2752`
  - Recommendation: Reconcile the section 48 dispositions and TODO-06 items with the delivered checks, parent wiring and index invalidation. Retain the outstanding error mapping, collision policy and native or indexed test obligations.
- [x] [record] The commit item checked before the commit exists: rejected, the commit that it names ticks it (`implement-todo-section` step 19)
  - P3, completion pass at `44d8c16eb`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2719`
  - Recommendation: Treat the commit item as pending until the section commit lands and verify its subject against the checklist.

- [x] [plan-delivery] FAT32 lookup and native directory matching fold the same way: pattern and names use the compiled `rtl_upcase_char`, never a loaded NLS table
  - P2, completion pass at `8856372cd`, `src/kernel/nt/nt_file.c:158-162`
  - Recommendation: Use the same invariant fold for native filename expressions, candidate names and FAT32 lookup. Add a regression with a differing loaded UPCASE mapping above U+00FF.
- [x] [record] The IXFS follow-up names both formatter defaults (256 in the kernel, 128 in `mkfs-ixfs`, which makes C:)
  - P3, completion pass at `8856372cd`, `todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md:252-254`
  - Recommendation: Record the two formatter defaults separately and identify the actual free-inode constraint on the C: fixture. Keep the indexed rename test with its assigned owner.
- [x] [record] The alias regression item says two code pages, UTF-8 and 437, as the test does
  - P3, completion pass at `8856372cd`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2830-2831`
  - Recommendation: Add a distinct CP850 or CP1252 alias with independently specified expected characters, or correct the disposition to two code pages.
- [x] [record] The volume follow-up names 05-storage-filesystems/TODO-03 section 6, where `GetVolumeInformationW` is
  - P3, completion pass at `8856372cd`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2907`
  - Recommendation: Change the GetVolumeInformationW cross-reference to 05-storage-filesystems/TODO-03 section 6.

- [x] The fold regression puts back the NLS table it replaced: `nls_test_set_active` returns the previous descriptor
  - P3, reconciliation pass at `541ffd6a2`, `src/kernel/test/test_nt_file_native.c:74-83`
  - Recommendation: Make the test publication helper return the previous descriptor through an atomic exchange, then restore that descriptor after the assertions. Verify restoration with a pre-existing non-null table.
- [x] A command line cut for room drops a pair whole, never as a replacement character: the PEB count reads three bytes past `avail * 3`
  - P3, round pass 10 at `c46d1857d`, `src/kernel/sched/task.c:3641-3657`
- [x] The fold test checks the restore against a known predecessor table, not only that its own table was taken off
  - P3, round pass 10 at `c46d1857d`, `src/kernel/test/test_nt_file_native.c:75-85`

> **Verified:** 2026-12-17 | code at `eb9b3bcc1`, record at HEAD | 78/78 items | build OK | tests 93402 kernel + 17 user PASS | boot matrix 50/50 legs PASS
> **Quality reviewed:** 2026-12-17 | Astra, 30 passes (8 plan, 13 round, 5 performance, 2 completion, 2 reconciliation) | round 11 clean, reconciliation complete at `eb9b3bcc1`; performance pass 5 P3 (capped count scan, bounded per exec) rejected | scope: kernel-code-quality

## 49. Volume facts from the volume: serial, sizes and file system name

> **Spawned-by:** §48 (review)

> **User impact:** a program asking for free space or the file system of X: gets a fixed 1 GiB / 512 MiB and "IXFS" on FAT32, so installers and Explorer-style views report the wrong space and type.

`NtQueryVolumeInformationFile` (`src/kernel/nt/nt_file.c`) answers `FileFsSizeInformation`, the serial in `FileFsVolumeInformation` and `FileFsAttributeInformation` from constants. Section 48 made the label the volume's own; the rest still is not.

- [x] `vfs_ops.volume_info` / `vfs_volume_info()`: units, free units and geometry from FAT32 (FAT count) and IXFS (allocator count), for size and full-size classes (7 added)
- [x] Serial from FAT32 `BS_VolID` (only with the 0x29 signature), IXFS `s_serial`, NTFS low half; IXFS `s_create_time` via `filetime_from_unix_seconds_checked`
  - Both IXFS fields sit at 132 and 136, outside the checksummed bytes; `mkfs-ixfs` and `ixfs_format` write them, older volumes read 0 (no time).
- [x] FAT32 label: the root's volume-label entry (`fat32_root_label`, LFN slots skipped), read once under the volume lock; `BS_VolLab` when the root has none
- [x] `FileFsAttributeInformation` from the volume: name, flags (case preserved, Unicode, read-only when sealed) and limit (255, IXFS 251); no case-sensitive claim
  - `vfs_query_volume_flags` (no callers, a name-sniffing stub) removed; `VFS_FS_*` pinned to the `FILE_*` values by `_Static_assert`.
- [x] Tests: `test_fat32_native_volume_facts`, `test_nt_volume_facts_of_c`, `test_ixfs_volume_facts`, the two NTFS count tests, the BS_VolID, seal, format and FILETIME checks
- [x] Commit: `"nt: volume facts from the volume"`

→ XREF: 05-storage-filesystems/TODO-03 §6 (item: "`GetVolumeInformationW`", the Win32 caller); 05-storage-filesystems/TODO-05 (`GetDiskFreeSpaceExW`, the Win32 caller of the sizes)

**Test checkpoint:** a FAT32 fixture with a known `BS_VolID`, size and free count reports them through the native call, and C: reports IXFS.

- [x] IXFS reports incorrect geometry on native 4K devices (fixed: device sector size, `IXFS_DEV_SECTORS_PER_BLK`)
  - P2, plan pass at `46b08bfef`, `include/kernel/fs/ixfs.h:32-37`
  - Recommendation: Use vol->dev->sector_size and IXFS_DEV_SECTORS_PER_BLK(vol->dev). Test both 512-byte and 4096-byte devices through the native calls.
- [x] NTFS can return fabricated or incomplete free-space counts (fixed: `free_exact` set only by a whole count)
  - P2, plan pass at `46b08bfef`, `src/kernel/fs/partition.c:1043-1057`
  - Recommendation: Track successful completion of the entire bitmap count independently of mount success. Reject size queries with STATUS_IO_DEVICE_ERROR when the count is unavailable or incomplete, while retaining identity and attribute queries.
- [x] Variable-length overflow replies violate FastFAT semantics (fixed: prefix copied, Information = bytes written)
  - P2, plan pass at `46b08bfef`, `src/kernel/nt/nt_file.c:1064-1111`
- [x] FAT32 exact free count can exceed the advertised total (fixed: `fat32_bpb_last_cluster` one range)
  - P2, plan pass at `46b08bfef`, `src/kernel/fs/fat32/fat32_core.c:852-876`
  - Recommendation: Use one authoritative usable-cluster range for counting, allocation and repair, or reject unsupported geometry at BPB validation. Exercise the boundary with a synthetic geometry fixture.
- [x] FAT32 read-only reporting misses failure-induced write protection (fixed: `vol->read_only` under the lock, seal test)
  - P2, plan pass at `46b08bfef`, `src/kernel/fs/fat32/fat32_write.c:391-396`
  - Recommendation: Read the effective vol->read_only state under the volume lock. Extend an existing rename or replacement failure test to query the volume attributes after sealing.
- [x] The existing FILETIME conversion cannot represent IXFS creation time correctly (fixed: checked 64-bit conversion)
  - P2, plan pass at `46b08bfef`, `src/kernel/nt/nt_file.c:71-81`
  - Recommendation: Specify a checked 64-bit Unix-to-FILETIME conversion for volume creation time, preserve zero as absent and reject or treat out-of-range disk timestamps as unavailable. Test a known epoch through the native handler, including zero and a value beyond UINT32_MAX.
- [x] Round 1 (P1): the NTFS `$Bitmap` buffer holds whole clusters (`ntfs_bitmap_buffer_bytes`); an 8 KiB cluster no longer reads past it
- [x] Round 1-2 (P1): the C: volume test writes nothing; allocation against the free count is tested on an IXFS fixture
- [x] Round 1-2 (P2): NTFS counts only the bitmap bytes its runs held and the mount recount takes the load's count; NTFS sizes are refused until the loader proves the bitmap
- [x] Round 1-3 (P2): IXFS reports what its allocator gives, the lesser of the bitmap's and the superblock's counts; metadata is never counted free
- [x] Round 1 (P2): FAT32 reports read-only when sealed for shutdown, takes `BS_VolLab` only with the 0x29 signature (`NO NAME` is none), and walks the root chain through the FAT first, refusing a broken, cyclic or over-long one
- [x] Round 5: one bounded root walk keeps what the entries said until the chain ends; a sealed or read-only FAT32 count schedules no FSInfo write; NTFS gives no partial count
- [x] Round 6: the partition scan registers no extent past its disk or over another (`partition_extent_inside`, `partition_extents_overlap`), so no FAT32 size counts missing clusters or a second mount
- [x] Round 7: the EBR walk is bounded in EBRs read and computes LBAs in 64 bits; logical numbers run on across extended containers
- [x] Performance pass: a broken FAT32 root is not walked again per query; the EBR walk ends on its first revisit; NTFS counts its bitmap once; extents checked per disk
- [x] Performance pass 2: NTFS refuses a short bitmap before counting it; one extended container listed twice is walked once (`mbr_extended_first`)
- [x] Round 1 (P3): byte-safe `BS_VolID` store, IXFS layout comment, storage docs and the Win32-caller note corrected

> **Test runner:** `scripts/debug/kernel/run-fs-tests.bat` (and `run-abi-tests.bat` for the FILETIME check); all PASS.

> **Notes:**
> - Shipped: one `vfs_volume_info()` query that FAT32 and IXFS answer fully and NTFS for its identity, under all four volume classes of `NtQueryVolumeInformationFile`.
> - Replies follow the FAT driver of Windows: a short fixed part is `STATUS_INFO_LENGTH_MISMATCH`, a cut name or label is an overflow with what fit written.
> - FAT32 now counts its data clusters in one range (`fat32_bpb_last_cluster`) for sizes, allocation, fsck and FSInfo; `fat32_format` gives each volume its own serial.
> - The Win32 callers (`GetVolumeInformationW`, `GetDiskFreeSpaceExW`, not yet built) now specify these replies, not Registry copies.
> - Not here: NTFS sizes and its label (05-storage-filesystems/TODO-02 section 5 items), and label writes.

- [x] Completion: a damaged FAT32 label (bytes after a NUL, a control byte) is refused, not cut; BS_VolLab's is no label (`fat32_label_from_field`)
- [x] Completion: IXFS sizes for 512 and 4096-byte sectors and its creation time are checked through `NtQueryVolumeInformationFile` (`test_ixfs_volume_facts`)
- [x] Completion: the OS Comparison row says NTFS gives identity and attributes only, sizes after 05-storage-filesystems TODO-02 section 5

- [x] Reconciliation: the IXFS native test queries through C:'s root handle and makes no file; the read-failure test leaves an existing fixture name alone
- [x] Reconciliation: `NO NAME` padded with NULs is no label (compared after the field is trimmed)
- [x] Reconciliation: damaged root and boot labels are checked through `NtQueryVolumeInformationFile` (an I/O error, an empty label)
- [x] Reconciliation 2: the IXFS read-failure and volume-facts tests borrow C:'s root handle and make no file on C:
- [x] Reconciliation 2: a damaged BS_VolLab is parsed and then queried natively: an empty label, not its first part
- [x] Reconciliation 3: an IXFS create refuses a name it finds or cannot rule out, so an exclusive create never claims a file; the section 48 tests on C: skip on a collision
- [x] Reconciliation 4: an IXFS create refuses a listing that ends inside an entry and grows a full folder before it takes an inode
- [x] Reconciliation 4: an IXFS create checks every write, the inode before the name and the name before the size, and undoes the inode and child block on a failure
- [x] Redesign (the watcher's steer after reconciliation 4): a driver `create_node` returns the node it made, held, and `vfs_open` opens that node with no second lookup; IXFS has it
- [x] Redesign: an IXFS create is all or nothing: scratch ready first, the name published by the last write that can fail, a failure undone in reverse, a failed undo seals the volume read-only
- [x] Redesign: the made node is named and parented as a lookup names it; a full node table, an aligned oversized listing and an append block that aliases the listing are refused
- [x] Redesign: a folder hash index covers every entry or is not kept, so a name past an unreadable block or hole is found once it can be read
- [x] Redesign, filed in owners: an unlink rechecking open and creation references under the driver lock (05-storage-filesystems TODO-04 section 22); durable IXFS metadata ordering (TODO-06 section 1)
- [x] Performance 6: a create finds its inode a table block at a time in its own scratch (`ixfs_find_free_inode`), and a create by name walks to its folder once
- [x] Completion 2: a folder grows only onto a block that is none of its listing's, even when the bitmap calls one of them free
- [x] Completion 2: the free inode is found before a full folder grows, and a create that fails after the growth takes it back
- [x] Completion 2: a superblock whose checksum fails at mount is mounted read-only and gives no sizes (`sb_damaged`)
- [x] Performance 8-9 (watcher redesign): a create reserves its blocks from the allocator before it reads the inode table, so a full volume fails at the reservation with no count to go stale
  - A failure undone gives the blocks back; a failed undo seals the volume read-only and keeps them
- [x] Performance 10: a reusable slot's block is read only once the reservations hold, and an unchanged checksum entry leaves its table block clean
- [x] Completion 3: a new folder's own block is checked against every block of the parent's listing and the append block, and a refused one is given back
- [x] Completion 4: an append into a part-filled block that is also an earlier listing block is refused
- [x] Completion 4: a reservation refused before it was written is cancelled with its checksum kept (`ixfs_cancel_block`)
- [x] Performance 12: a folder out of inline extents cancels the block it was handed, keeping that block's checksum
> **Verified:** 2026-12-18 | commit `65c7f349c` | 49/49 items | build OK | tests 93842 kernel PASS | boot matrix 50/50 legs PASS
> **Quality reviewed:** 2026-12-18 | Astra, 35 passes (5 plan, 8 round, 13 performance, 5 completion, 4 reconciliation) | performance pass 13 clean at `65c7f349c`; rounds stopped by the spiral detector, the damaged-metadata class and its open findings in section 51 | scope: kernel-code-quality

## 50. Native file paths the Windows way: NtDeleteFile and handle-relative names

**Release:** 1

> **Spawned-by:** root

> **User impact:** a program that deletes an empty folder with `NtDeleteFile` gets "not found" and the folder stays; deleting a file another program has open says "not found" instead of a sharing violation; and a name relative to a directory handle, as the Windows loader and many installers pass it, is refused.

`NtDeleteFile` (`src/kernel/nt/nt_file.c`) calls `vfs_unlink`, which refuses a directory and any open file, and every refusal is `STATUS_OBJECT_NAME_NOT_FOUND`. Windows opens the name with `DELETE` and `FILE_DELETE_ON_CLOSE` and closes it, so the delete follows the open's rules. Found while building section 48.

- [ ] `NtDeleteFile` deletes through the open path: `DELETE` access, `FILE_DELETE_ON_CLOSE`, every share mode, then the close, so an empty folder is removed and a non-empty one is `STATUS_DIRECTORY_NOT_EMPTY`
- [ ] A file open without `FILE_SHARE_DELETE` is `STATUS_SHARING_VIOLATION`; one open with it is deleted at its last close; a read-only file is `STATUS_CANNOT_DELETE`
- [ ] A missing name is `STATUS_OBJECT_NAME_NOT_FOUND` and a missing parent `STATUS_OBJECT_PATH_NOT_FOUND`
- [ ] `OBJECT_ATTRIBUTES.RootDirectory` names a directory handle the path is relative to, for create, open, delete, the attribute query and rename; section 48 refuses it with `STATUS_NOT_SUPPORTED` until then
- [ ] A rename to a full path moves the file to another folder, as `MoveFileEx` does; section 48 takes one name in the same folder and refuses a separator
- [ ] A directory query decodes each candidate name to UTF-16 once, matches the expression on that, and packs the record from the same units
  - From section 48's performance pass (P3): a matching name is now decoded twice, once to match and once to pack, and an alias once more for the classes that return it
- [ ] Kernel tests on a FAT32 fixture and on C: for each case, and the ring-3 test deletes a folder it made
- [ ] Commit: `"nt: native file paths the Windows way"`

→ XREF: 05-storage-filesystems/TODO-04 §22 (item: "Directory opens honour native ShareAccess", the share accounting the open uses)

**Test checkpoint:** an empty FAT32 folder deleted by `NtDeleteFile` is gone, and a file held open without delete sharing survives with `STATUS_SHARING_VIOLATION`.

---

## 51. Review follow-up: Volume facts from the volume: serial, sizes and file system name

> **Spawned-by:** section 49 (review)

> **User impact:** a damaged or crash-torn C: can hand a new file an inode or a folder block that something else still names, so a create overwrites another file's name or contents.

Section 49 (Volume facts from the volume: serial, sizes and file system name) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

The partition findings moved to 05-storage-filesystems/TODO-03-volume-management-automount.md §9 and the FAT32 ones to 05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md §6, the components that own them (2026-12-18).

- [x] A writable IXFS volume is checked once at mount: folder extent maps disjoint and allocated, every entry naming a live inode, no inode an entry names handed out again
  - Redesign of the damaged-metadata class completion passes 2 to 5 of section 49 each found in a new shape; the per-create checks of section 49 stay as defence
  - `ixfs_mount_check()` in `ixfs_fsck.c`, run by `ixfs_mount_volume` (the mount `ixfs_init` publishes) after `ixfs_mount_tables`, on a writable volume only; it shares the layout guards and `ixfs_fsck_scan_extents` with `ixfs_fsck_volume`
  - Its scratch (block bitmap, inode byte table, folder queue) is sized with checked arithmetic against a 16 MiB budget; a volume past it mounts read-only with a line saying so (Q170)
  - Free inodes are counted from inode 2, as the allocator and `mkfs-ixfs` count them (0 is reserved, 1 is the root), in the mount check and in `ixfs_fsck_volume`
  - The shared guard bounds the inode count by the inode table's capacity (`s_inode_blocks` x inodes a block, 64-bit), not by the block count, so a small volume (`mkfs-ixfs` gives 64 blocks 128 inodes, the kernel format 256) stays writable
  - One pass over the inode table a block at a time records each inode in one byte (free, file, folder, bad, and a named bit) and marks extents in a block bitmap (no refcount buffer); the folder queue is sized by the folders that pass counted
  - One free-inode rule, the allocator's (`i_mode == 0`), for `ixfs_find_free_inode`, the mount check and every fsck pass (`ixfs_inode_is_free`)
  - The folder walk reads the blocks lookup reads: `i_size` entries, every listing block mapped inside the data region; a hole, a short entry or a block outside it is damage
  - The walk only reads; an inode block, listing block or target it cannot read stops the check, read-only, nothing written
  - A stored name is used only when a NUL ends it inside `d_name` (`ixfs_dirent_name_ok`): the mount check calls one without it damage, and the hash index, lookup and readdir skip it
  - Within a folder every name is unique as lookup folds it (`ixfs_fnv1a` and `ixfs_strcmp`): the folded hashes are sorted and every pair in a run of equal hashes compared by name (a run past 64 is incomplete)
  - Each folder has one "." naming itself and one ".." naming the folder that named it; an entry naming an inode past the table, a listing past `i_blocks` and an inline folder or over-long inline file are damage
  - A rename onto a name another entry holds is refused (`ixfs_rename`), so normal use never makes two alike names; a declared refcount table that cannot be read mounts read-only
  - An extent map not covering exactly `i_blocks` blocks is damage; the repair tool reads the journal and the data checksums before any write, and a journal out of contract or not yet replayed stops every repair and is left as it is
  - An inline inode owning an extent or a block is damage; a journal header without its signature is damage unless all zero (`ixfs_journal_header_state`, shared with the mount); the cross-link count saturates
  - A repair only ever adds: it marks blocks in use and recounts free space, and clears, frees or lowers nothing, so a wrong read of the table costs space and never a name (Q166); the one known way it can still cost data is section 52
  - A folder or snapshot block failing its checksum is counted in the error total (`listing_checksum_errors`); a checksum table shorter than the volume is refused at mount, and one the mount could not load whole leaves the report incomplete (`tables_incomplete`); the scratch the check holds is counted and pinned to the budget formula
  - The error totals are summed in 64 bits (`ixfs_fsck_error_total`, `ixfs_fsck_unrepaired`)
  - Writable only when nothing else is wrong: no cross-link, bad inode, inode named twice, folder reached twice, two names alike in one folder, damaged listing or unfinished walk; otherwise read-only, with a line naming what was found
  - Then blocks in use are set in the bitmap, the groups rebuilt and both free counts taken from the bitmap and the table (`fsck_mark_and_recount`, shared with the repair tool)
  - A read-only volume writes nothing: `ixfs_disk_write` refuses as `ixfs_write_block` does; a failed repair or undo write calls `ixfs_enter_read_only`, which marks the cache clean and clears the checksum dirty map, so reads go on and nothing more is written; what landed is a prefix the next mount finishes
  - An inode with an overflow extent block is damage (nothing writes one), and a zero superblock checksum is sound, as the mount reads it
  - An entry naming a free inode is kept: it opens nothing, can be deleted, and its inode is withheld from the allocator in memory until the next mount (`ixfs_inode_withheld`, at most 512, more mounts read-only)
  - Orphans and blocks marked but unused are reported and left; giving that space back, and a name left by a crash between an unlink and a reuse, wait for the redo journal -> XREF: 05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md §15 (item: "Recovery gives back what a crash leaked")
  - `ixfs_fsck_volume` and the mount check repair only on complete evidence: a failed first flush (the scan would read stale listings), one unreadable inode, listing block or target, or one cross-link, and they report without writing anything
  - A flush stops at its first failed write (`ixfs_cache_flush`, `ixfs_checksum_flush`), so a repair that fails leaves a prefix of its writes and nothing after
  - A zero mode over any other non-zero field is damage, not a free inode (every free path zeroes the whole inode)
  - A name past a folder's end is damage unless it is the only one and sits in the first slot past the end, where a create torn before its size leaves it; that one mounts writable
  - A failed write latches `tables_incomplete` with read-only (`ixfs_enter_read_only`): until the next mount a check is incomplete and `ixfs_scrub_volume` refuses, as it does for a table not loaded whole
  - A name in the first slot past a folder's end is a torn create only when its inode is as a create leaves it (an empty inline file, or a folder holding only its first block); any other target is damage (round 14)
  - A volume that declares no checksum table mounts read-only and a scrub reports it unverifiable, not clean; `ixfs_scrub` runs under the volume lock after a flush (`ixfs_scrub_live`) (round 14)
  - A folder in the first slot past the end counts as a torn create only when its block holds just "." and ".."; the layout and inode count are checked before the mount check's budget lets a large volume skip it (round 15)
  - The repair reads every block it is about to mark in use; a flush after a volume turned read-only on a failed write reports failure (`writes_lost`); `ixfs_fsck` runs under the volume lock (round 15)
  - One default-deny gate (`fsck_gate`) decides every writable mount and every repair write: it allows only on positive evidence (every read made, tables whole, no write lost, every folder block read with a stored checksum, every folder reached from the root, the on-disk superblock equal byte for byte, every snapshot followed whole, no ownership damage); a block with no stored checksum counts as `unverified_blocks` (round 15 redesign)
  - A listing that fails its checksum still mounts writable: a torn flush and damage look the same until the redo journal (Q169) -> XREF: 05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md §1 (item: "Once a listing and its checksum commit as one record")
  - A hive save rewrites its file in place now that a rename onto it is refused: each copy reaches the device before the next is touched, so a save cut after any write still loads the old hive or the new one whole (`hive_save`, `hive_finish_journal`)
  - The rest of the registry hive recovery written here (format 2, unreadable copies) left for its owner before this shipped -> XREF: 02-kernel-core/TODO-14-registry-completion.md §17
- [x] [plan-delivery] A dangling directory entry can claim a newly created file
  - P1, completion pass at `65c7f349c`, `src/kernel/fs/ixfs/ixfs_inode.c:81-85`
  - Fixed: the mount check withholds the inode an entry names from every create (`test_ixfs_mount_check_repairs`)
- [x] [plan-delivery, record] The checked test item omits part of the original native-query checkpoint
  - P3, completion pass at `65c7f349c`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:2930`
  - Recommendation: Add a successful read-only C: full-size query and short-buffer assertions for both variable fields, checking status, lengths and returned prefixes. Restore the explicit coverage commitment in the section record.
  - Fixed: `test_nt_volume_facts_of_c` runs on C: with no skip: full-size query and both short-buffer replies, lengths and prefixes
- [x] A crash can leave two names for one live inode
  - P1, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3042-3045`
  - Recommendation: Count non-dot directory references independently of traversal visitation. Refuse writable mounting on ambiguous multiple ownership under IXFS's current unlink semantics. Add a crash fixture with two parents naming the same live inode and address durable unlink ordering before allowing reuse.
  - Fixed: an inode named twice is damage: the volume mounts read-only
- [x] The directory walk can miss entries visible to lookup
  - P1, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3042-3045`
  - Recommendation: Validate directory size, extent coverage and block counts together before repair. Require every block visible to namespace operations to be checked, reject holes and inconsistent coverage, and test a dangling entry in an underreported second block.
  - Fixed: the walk reads `i_size` entries; a hole or block outside the data region stops it, read-only
- [x] Existing preen logic deletes names on read failure or ambiguous block ownership
  - P1, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3044-3045`
  - Recommendation: Complete structural and ownership validation before issuing any repair. Distinguish unreadable targets from proven-free targets. Use a second repair walk or a bounded repair list and verify that injected read failures and cross-links produce zero repair writes.
  - Fixed: no repair clears a name or frees a block any more
- [x] Bitmap repair leaves allocation and volume-query counts inconsistent
  - P2, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3042-3045`
  - Recommendation: Rebuild group descriptors from the final bitmap and reconcile the allocator's free count from that bitmap, preserving allocated-but-unclaimed blocks. Test exact native free counts and subsequent allocation after repair and remount.
  - Fixed: groups rebuilt and both free counts taken from the final bitmap and the inode table
- [x] Mount mode lacks a bounded boot-memory design
  - P3, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3042`
  - Recommendation: Omit the refcount buffer in mount mode, bound queue and bitmap memory against validated geometry, and specify a maximum-volume measurement of peak allocation and device reads. Reuse compact inode classification data during the directory walk.
  - Fixed: scratch is one byte an inode plus a block bitmap, capped at 16 MiB (`ixfs_mount_check_scratch`)
- [x] The checkpoint does not exercise the principal recovery failures
  - P3, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3053`
  - Recommendation: Require negative controls for damaged fixtures, retain the clean mount as a compatibility control, and add repair-failure and remount checks. Require an executed C: test with successful full-size information and both truncated variable fields, including status, lengths and prefixes, then restore the explicit §49 coverage record.
  - Fixed: RAM-disk tests mount through `ixfs_mount_volume` for each repair, damage and failure case
- [x] Commit: `"fs: an IXFS volume is checked at mount, and a crash costs space, never a name"`

**Test checkpoint:** RAM-disk volumes mounted through `ixfs_mount_volume`, the path `ixfs_init` takes.
- A block in use but free in the bitmap is marked, with exact free counts; an entry naming a free inode stays listed, opens nothing, is not reused by a create, can be deleted without a double count, and the next mount is clean.
- A file's inode read once as free keeps its name, block and contents, through the mount check and through the repair tool.
- A repair run leaves orphans, names, stray marked blocks and high refcounts, reports them and fails; a refcount of 0 or 1 both mean "not shared".
- Each damage fixture (shared blocks, an inode named twice, holes, alike or unterminated names, bad inline or overflow inodes, unreadable blocks, a superblock unlike its copy, damaged snapshots) mounts read-only with nothing written; a torn create still mounts writable.
- A repair whose write fails mounts read-only, the device sees no later write, uncached files still read, and the next mount finishes the repair.
- The gate test takes away one piece of evidence at a time and sees no repair write and a read-only mount, with a control that does repair.
- A clean volume mounts writable with no write and 254 free inodes, 253 after a create; a volume past the scratch budget mounts read-only with its line.
- A hive save cut after each device write in turn loads whole, old or new, on a volume that mounts writable, and saves again.
- C:'s full-size query and both short-buffer queries pass, with no skip.

- [x] Duplicate names can make lookup and unlink select different inodes
  - P1, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3043-3047`
  - Recommendation: Require per-directory name uniqueness using IXFS lookup's case folding. Refuse writable mounting on collisions and add a fixture above the hash threshold with two case-equivalent names targeting distinct live inodes.
  - Fixed: two names alike as lookup folds them in one folder are damage: read-only
- [x] Failed repair can leave dirty cache entries writable after read-only fallback
  - P2, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3048`
  - Recommendation: Specify how failed mount repairs discard or reconcile dirty cache entries and pending checksum updates before publication. Inject a transient device failure, force subsequent cache eviction and verify no further writes occur.
  - Fixed: a failed repair clears every dirty flag and owed checksum block, keeps the cached bytes readable (`ixfs_enter_read_only`, Q166), and `ixfs_disk_write` refuses on a read-only volume
- [x] The checkpoint requires zero writes after a potentially partial repair
  - P3, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3076`
  - Recommendation: Require zero writes for validation failures. For repair failures, inject first and later device-write failures, require read-only fallback and verify safe recovery from the persisted prefix on remount. Check exact free counts and subsequent allocation on a fresh mount.
  - Fixed: the test counts device writes after the failed one, for each write a repair makes

- [x] Folded-name validation can read beyond a damaged directory block
  - P1, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3045-3048`
  - Recommendation: Require bounded termination validation before hashing or comparing any stored name, including during read-only lookup. Add an unterminated final-slot fixture and verify safe fallback.
  - Fixed: a name is hashed or compared only when `ixfs_dirent_name_ok` finds its NUL
- [x] Dropping the block cache does not discard pending checksum repairs
  - P2, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3049-3050`
  - Fixed: the checksum dirty map is cleared too, and a read-only volume writes no checksum block

- [x] Preen can free live blocks after an inode-table read failure
  - P1, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3053`
  - Recommendation: Require preen to abort all destructive repairs when ownership or reachability evidence is incomplete. Inject an inode-table read failure during the ownership pass and verify that no repair writes occur and the live blocks remain allocated.
  - Fixed: an unreadable inode block makes the evidence incomplete: nothing is repaired or freed
- [x] Reloading checksums does not guarantee a write-free read-only fallback
  - P2, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3051`
  - Recommendation: Specify that failed recovery disables checksum writeback independently of reload success and dirty-map availability. Discard incomplete reloads and test a failed repair followed by reload failure, dirty-map allocation failure and check-only fsck with zero subsequent device writes.
  - Fixed: replaced by the device-layer refusal: `ixfs_disk_write` writes nothing on a read-only volume

- [x] An unreadable owner can conceal a cross-link from preen
  - P1, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3053`
  - Recommendation: Require complete ownership and traversal evidence before any destructive preen repair, including directory-entry clearing. Add a fixture with an unreadable owner sharing a directory block and verify zero repair writes.
  - Fixed: any unreadable inode block stops the repair; inodes are classified from the table, never guessed
- [x] Failed repair can permanently obstruct read-only cache misses
  - P2, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3051`
  - Recommendation: Specify how mount-private dirty repair entries are discarded or reconciled before read-only publication. Exercise cache pressure after an injected write failure and require successful reads of uncached, unaffected files with zero further device writes.
  - Fixed: cached blocks stay, marked clean, so eviction drops one without a write and a read past the cache misses to the disk (tested: an uncached file reads)
- [x] The checkpoint omits the revised preen and listing-read failure paths
  - P3, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3079`
  - Recommendation: Add an unreadable listing-block mount fixture and separate writable ixfs_fsck_volume repair fixtures for ownership, target and listing read failures and cross-links. Verify unchanged names, allocation state and device-write counts.
  - Fixed: tests cover an unreadable listing in both the mount check and `ixfs_fsck_volume`

- [x] Preen can scan stale directory evidence after a failed initial flush
  - P1, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3053`
  - Recommendation: Require preen to abort before destructive repair on any failed initial coherence flush. Add a fixture with a dirty listing containing a live name, fail its flush, and verify that the inode and its blocks remain allocated.
  - Fixed: a failed first flush marks the evidence incomplete; the repair tool then writes nothing
- [x] Existing flush loops continue writing after the first repair failure
  - P2, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3050-3051`
  - Recommendation: Specify fail-fast mount-repair writeback inside both loops, including eviction and nested bitmap or superblock flushes. Require the fixture to count device attempts from the first failed write, including attempts before the outer flush returns.
  - Fixed: `ixfs_cache_flush` and `ixfs_checksum_flush` stop at their first failed write
- [x] The unterminated-name checkpoint does not exercise read-only enumeration
  - P3, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3079`
  - Recommendation: Exercise readdir on the unterminated final-slot fixture after fallback and require bounded name validation before copying, with a defined error or skip result.
  - Fixed: the damaged folder lists its other entry on the read-only volume and skips the bad one

- [x] Shared fsck geometry guard rejects valid small volumes
  - P2, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3042`
  - Recommendation: Specify a shared inode-count bound against validated inode-table capacity using checked arithmetic, retaining independent allocation limits. Add a clean 256 KiB formatter-compatible fixture that mounts writable without repair writes and supports creation.
  - Fixed: the inode count is bounded by the inode table capacity; a 64-block volume with 256 inodes mounts writable

- [x] Free-inode reconciliation counts reserved inode zero
  - P2, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3045-3050`
  - Recommendation: Count allocatable free inodes from inode 2 in both checks. Assert 126 before creation and 125 afterward on the formatter fixture, including a clean preen and remount.
  - Fixed: free inodes are counted from inode 2 in both modes (`fsck_free_inodes`)
- [x] Inode-table capacity does not establish the promised boot-memory budget
  - P3, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3043-3044`
  - Recommendation: Specify an independent scratch-memory budget, checked queue sizing and read-only fallback before excessive allocation. Add the maximum-volume peak-memory and device-read checkpoint.
  - Fixed: the budget is computed from the counts in 64 bits before anything is allocated

- [x] Free-inode checkpoint misses preen and remount
  - P3, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3083`
  - Recommendation: Run clean preen before and after creation, remount, and assert the persisted counts remain 126 and 125 respectively.
  - Fixed: the clean test checks the count through a create, two repair runs and a remount
- [x] Scratch-budget checkpoint proves only the bypass
  - P3, plan pass at `d1de0ec3f`, `todo/02-kernel-core/TODO-12-native-api-ssdt.md:3043-3051`
  - Recommendation: Account for all simultaneously live scratch allocations and add a largest-checked-volume checkpoint measuring peak allocation and device reads, alongside the existing over-budget fixture.
  - Fixed: the budget test also checks the largest volume with 65536 inodes fits the budget

---

> **Test runner:** `scripts/debug/kernel/run-fs-tests.bat`; all PASS (the IXFS mount-check, power-cut and free-inode suites, and the C: volume facts).

> **Notes:**
> - Shipped: `ixfs_mount_check()`, one read-only scan (inode table a block at a time, then every folder) shared with `ixfs_fsck_volume` through `struct fsck_scan`.
> - A crash costs space, never a name: blocks in use are marked, a name with no file behind it is kept and its inode withheld; other damage or an unfinished scan mounts read-only, writing nothing (Q166).
> - `fsck_gate()` alone allows a writable mount or a repair write, on positive evidence only (Q170); flushes stop at their first failed write, and a read-only volume writes nothing at the device layer.
> - Lookup, readdir, the hash index, create, unlink and rename skip a stored name with no end; free inodes count from inode 2 everywhere.
> - Not here: crash ordering and reclaiming leaked space (05-storage-filesystems/TODO-06 sections 1 and 15), and registry hive recovery (TODO-14 section 17).

- [x] The scratch-budget bypass admits unchecked writable volumes
  - an over-budget volume mounts read-only with a line saying why (Q170)
- [x] Disconnected directories conceal names from destructive repair
  - a folder the walk never reached counts as a name error, which the gate denies; only a folder holding nothing but its own "." and ".." is exempt
- [x] The superblock reread accepts changed metadata with an unchanged checksum field
  - the reread compares every layout field with the mounted superblock
- [x] A refused repair is logged as repaired
  - the report carries `repair_refused` and the log says the repair was refused
- [x] An impossible inode count bypasses mount validation
  - the layout and superblock are checked before the budget, and a check that cannot run mounts read-only (Q170)
- [x] A zero listing checksum still permits destructive repair
  - a block with no stored checksum is `unverified_blocks`, which `fsck_gate` denies
- [x] Orphan reclamation can overwrite unrelated inode records
  - no orphan is reclaimed any more: it is reported and kept
- [x] The torn-directory exception never examines the directory contents
  - `fsck_unnamed_dir` reads every block the folder maps and accepts only "." and ".."
- [x] Two hive saves at once could retire each other's journal, and a change made during a save lost its mark
  - Both from the unfinished performance pass of 2026-12-18: one lock around a save, the mark taken before the tree is read (`hive_flush`)
- [x] The compositor flushed the registry on every frame that followed a change, and nothing flushed it at power off
  - At most one periodic save every 2 s (`hive_flush_due`), and `acpi_storage_quiesce` saves what is left
- [x] One lock over every hive made a save of one wait for the device writes of another (performance pass)
  - Each hive has a lock of its own (`hive_save_lock_of`); `test_ixfs_hive_flush_marks` proves a save leaves the others free and that the four hives never share one
- [x] Every flush wrote the whole bitmap, the superblock and the journal again, about 5 MiB a hive save on a 32 GiB volume (performance pass)
  - Only bitmap blocks that changed are written, and a flush that owes nothing only has the device write its cache out (`ixfs_owes_writes`); `test_ixfs_flush_writes_changes`
- [x] The mount check and a removal read the same blocks again and again (performance pass)
  - Folders share one read of their inode-table block (a pair of reads since section 52), unlink reads a listing block once, the walk's two name arrays are not cleared, and bitmaps are counted 64 blocks at a time; same test
- [x] A block group's first free block was passed over: the hint built at mount pointed one past it
  - `ixfs_init_groups` starts the hint at the group's end and lowers it; `test_ixfs_flush_writes_changes` allocates the first block of the second group
- [x] Damaged maps could make the mount check cost many times the volume (second performance pass)
  - The check stops at the first damage that rules out writing (`fsck_decided`), and a saved table no snapshot can have is not read; the repair tool still reports everything; `test_ixfs_damage_costs_no_more`
- [x] Names alike were read back a pair at a time, and rename read a listing block for every name in it, twice (second performance pass)
  - Both read a listing block once; `test_ixfs_damage_costs_no_more`, `test_ixfs_flush_writes_changes`
- [x] A hive was copied a page at a time, each page a transaction of its own (second performance pass)
  - `hive_copy_file` copies up to 64 pages a write, one when no such run is free; `test_ixfs_hive_flush_marks`
- [x] The folder walk held room for every inode, however few folders there were (second performance pass)
  - Its queue and names are sized by the folders in the table and the longest listing (`fsck_alloc_walk`); `ixfs_mount_check_scratch` stays the ceiling
- [x] The mount check read on after damage inside one folder, inode or unreadable table block (third performance pass)
  - `fsck_read` refuses every read once writing is ruled out, and the extent walk ends at the first block claimed twice; `test_ixfs_damage_costs_no_more`, `test_ixfs_fsck_cross_link_count_saturates`
- [x] Some damage was recorded only at the end of a folder or inode, so the mount check read on to it (fourth performance pass)
  - A second "." or "..", names past a folder's end and an impossible extent count are recorded where they are seen; same two tests
- [x] Damage no pass recognised could still make the mount check work far past a sound volume (fifth performance pass)
  - `fsck_spend`: one budget of blocks read and claimed, from the block and inode counts of a sound volume; past it the volume mounts read-only
  - A folder's tail is walked a run at a time, so a hole costs one step, and a repair writes only the bitmap blocks it changed; `test_ixfs_damage_costs_no_more`, `test_ixfs_flush_writes_changes`
- [x] Copying a hive file of 4 GiB never ended, and any file too long to load replaced the good backup (third performance pass)
  - `hive_copy_file` refuses a file longer than a load takes before it opens the destination; `test_ixfs_hive_flush_marks`
- [x] A kept name with no file behind it was not compared with the live names of its folder
- [x] Repair can certify an unreadable live block as clean
  - Fixed, then superseded by section 52: the repair tool reads every file block and reports one it cannot read, and marks it, since the inode that maps it proves it in use
- [x] A read failure authorizes legacy journal promotion
  - Gone with its mechanism: no second hive format ships here, so no older journal can meet a newer hive; unreadable hive copies are 02-kernel-core/TODO-14 §17
- [x] Failed live scrub can make a subsequent durability flush lie
  - `writes_lost` makes `ixfs_vfs_flush` fail after any dropped write

- [x] Superblock reread omits metadata locations that govern repair writes
  - the disk copy must be sound in itself and equal the mounted superblock byte for byte, the in-memory free counts and journal sequence aside
- [x] The accepted writable-mount exception incorrectly reports checksum damage as clean
  - `ixfs_mount_check_status` says "degraded" and a warning names the count, whatever else was repaired
- [x] Snapshot scan silently discards invalid ownership evidence
  - `snapshot_errors` counts a saved table out of bounds, empty or too long, a saved inode with a bad extent, and a count unlike the table; the gate denies on it

- [x] Preen skips allocated blocks with missing checksum evidence
  - `ixfs_scrub_blocks` reads every block in use; an unreadable one is reported (since section 52 it no longer stops the repair), one with no stored checksum counts as `unverified_data`
- [x] A superblock whose stored checksum is 0 mounts read-only: every formatter and flush writes one, so a 0 was lost
  - Found by listing every destructive write after the third plan pass; a block whose CRC32C is 0 now stores 1 (`ixfs_block_checksum`), so a 0 entry always means none was stored

- [x] Orphan reclamation can still overwrite unrelated inode records
  - No orphan is reclaimed any more: it is reported and kept (Q167)
- [x] A zero superblock checksum still passes when the computed CRC is zero
  - Rejected: the stored value must equal the computed CRC32C, so a checksum that was lost fails; one that matches is positive evidence whatever its value, and no other encoding is needed
- [x] Live scrub reports clean when allocated blocks lack checksums
  - `ixfs_scrub` returns -1 when a block in use cannot be read or has no stored checksum (`unproven`)

- [x] A transient inode-table read can authorize deletion of a live filename
  - The repair that could do it is gone: a misread inode is withheld until the next mount, and its name, blocks and contents stay (`test_ixfs_one_bad_inode_read_costs_no_name`)
- [x] Snapshot scanning still accepts structurally invalid saved inodes
  - The live table and a saved one share one validator (`fsck_inode_shape`); `test_ixfs_fsck_counts_damaged_snapshots` covers zero-mode residue, an inline flag over extents, an overflow block and a span unlike its count

- [x] A sparse directory tail can conceal unchecked names (completion pass at `75a78bdd9`)
  - `fsck_dir_tail` walks every run a folder maps past its end, in 64 bits, whatever hole lies before it; `test_ixfs_names_past_the_end`
- [x] The torn-create exception accepts an impossible inode number (completion pass)
  - A single name past the end whose inode the table does not hold is a name error; same test, mount and repair tool
- [x] A hive save that grows its parent directory can leave C: read-only (completion pass)
  - A new listing block, the folder's own or a new folder's, is on the medium with its checksum before an inode maps it (`ixfs_cache_flush_sync` in `ixfs_create_node`)
  - The hive cut test also starts from a full listing; `test_ixfs_folder_changes_cut_short` cuts file and folder creates and a folder delete at every write
- [x] A folder create cut before its name lands left C: read-only (found by that test)
  - A folder no name reaches is judged by its contents (`fsck_unnamed_dir`): holding nothing but "." and ".." it names nothing, so it costs space and not the mount
- [x] Freeing a block cleared its stored checksum, which a crash could land before the folder let the block go
  - The bytes do not change, so `ixfs_free_block` keeps the checksum; `ixfs_cancel_block` is gone
- [x] An all-zero persisted refcount table escapes repair (completion pass)
  - It was never damage: the allocator sets no count, so 0 and 1 both mean "not shared", as copy-on-write reads them. The check now reads them so too
  - A sound volume holding one file block used to report a mismatch; it checks clean. The refcount repair could never run (only a snapshot shares a block, and that volume is read-only) and is removed
- [x] The largest-volume checkpoint measured only the sizing formula (completion pass)
  - `test_ixfs_mount_check_largest_volume` runs the check over 8388608 blocks, all in use, and 65536 inodes: scratch inside 16 MiB, the inode table read once (twice since section 52)
- [x] The repair-failure record claimed cache eviction the code avoids (completion pass)
  - Both items above now say what `ixfs_enter_read_only` does
- [x] Every create read the inode table from its start, under the volume lock (performance pass at `60994ab88`)
  - `ino_full` remembers the inode-table blocks that hold no free inode: set by the mount check and by each search, cleared when an inode in the block is freed; `test_ixfs_free_inode_search_is_short`
  - It replaced a single start position, which went back to a reused low inode and read the table again (performance pass at `f40c69b95`)
- [x] A file made and written, then power lost, could leave C: read-only (lead from the reconciliation attempt at `a02af9e4b`, which returned no verdict)
  - A folder's size now covers its whole last block before a name goes in it, so no order of later writes leaves a name past the end (`ixfs_create_node`); the size used to be written after the name
  - `test_ixfs_folder_changes_cut_short` cuts a file made and written whose inode lies in another table block, with both halves of a reordering cache
  - A name an older kernel left past the end, naming a free inode, has that inode withheld; `test_ixfs_mount_check_torn_append`
  - When the flush of that size fails, the next create flushes it again before its name; `test_ixfs_folder_size_flush_fails`
- [x] The mount check read an inode-table block once for each folder when folders were made in turn under many parents (performance pass at `f40c69b95`)
  - Each level of the folder walk goes in inode order, so a level reads each block once; `test_ixfs_mount_check_reads_levels_in_order`

> **Verified:** 2026-12-18 | commit `913e0cdd9` | 75/75 items | build OK | tests 95253 kernel PASS, CI parity 95221 PASS | boot matrix 50/50 legs PASS
> **Accepted:** [L] Every create scans the full-block map from its start, and the mount counts free inodes twice (reason: CPU only, no device read) -> XREF: 02-kernel-core/TODO-12 §52 (item: "Every create scanned the full-block map from its start, and the mount counted free inodes twice" at line 3368)
> **Quality reviewed:** 2026-12-18 | Astra, 31 passes (15 plan, 6 round, 8 performance, 1 completion, 1 reconciliation) | reconciliation clean and performance P3 at `913e0cdd9`; the six rounds read earlier designs, and the spiral detector refused a round on this one, its open findings in section 52 | scope: kernel-code-quality

## 52. Review follow-up: The mount check trusts one read, and power off waits for a running hive save

> **Spawned-by:** section 51 (review)
> **User impact:** a disk that once returns zeros for an inode can let a new file overwrite an old one, and settings changed just before power off can be lost.

Split out of section 51 on 2026-12-18 by its last plan pass (2026-12-18 12:47), which ended that section's plan chain. Not covered again here: the hive copies themselves ([the registry roadmap](TODO-14-registry-completion.md) section 17) and the journal that makes metadata writes atomic (05-storage-filesystems/TODO-06 section 1).

> [!IMPORTANT]
> **Fault model (`todo/answers.md` Q171).** A device may fail a read with an error, and may lose, tear or reorder writes at a power cut. Wrong data returned with success is caught only by a stored checksum, never by reading again in the everyday path. The inode table and the checksum table have none until the redo journal writes a block and its checksum as one record (05-storage-filesystems/TODO-06 section 1).

- [x] A transiently zeroed inode can leave its live block available for reuse
  - The mount check, which runs once, reads every inode-table block twice (`fsck_read_table`); two reads that differ leave it incomplete, so the mount is read-only and the repair tool writes nothing. `test_ixfs_one_bad_inode_read_costs_no_name`, with the block's bitmap bit clear
- [x] An unnamed allocated inode escaped a second read of named inodes only
  - The two reads cover whole table blocks, so a file no name leads to is covered too; the same test, passes 2 and 3
- [x] The folder walk read a folder's inode from the table once more, after the double scan
  - Every inode-table read of the check goes through `fsck_read_table`; `test_ixfs_one_bad_folder_inode_read`
- [x] A listing read wrong once by the mount check hid a name whose inode is free (round 3)
  - `fsck_read_checked` reads a block again when its stored checksum fails; two unlike reads mount read-only, two alike keep `todo/answers.md` Q169. `test_ixfs_one_bad_listing_read`
- [x] A single zero read during allocation, and an inode block with the checksum of an empty one
  - Wrong data with success, outside the fault model until the inode table has checksums: filed in 05-storage-filesystems/TODO-06 section 1 (item: "Inode-table and checksum-table blocks carry a checksum")
- [x] A stale directory checksum that matches zeros, and a file block with no stored checksum
  - Both are what a power cut between a block and its checksum leaves; the same item there writes the two as one record. A second read in every cache miss was built and taken out: it slows each miss and answers one read at a time
- [x] Shutdown could skip a hive save already in progress
  - The mark is taken with the save lock held, and `registry_flush_checked` takes each hive's lock, marked or not; `test_hive_flush_waits_for_save`, passes 0 and 1
- [x] A waiting flush could clear the mark of a hive deleted and made anew, and save the old one
  - `hive_flush_locked` finds the hive's root after it has the lock and the mark; the same test, pass 2
- [x] A marked hive whose root is gone counted as saved, and `hive_flush` with no root read a NULL descriptor (round 3)
  - Both fail and keep the mark; the same test, its direct calls
- [x] A save whose thread ended early left its hive marked clean, and no test had the running save fail (round 4)
  - The mark reads `HIVE_MARK_SAVING` until the save's last write; `test_ixfs_hive_flush_marks`, and passes 3 and 4 of the same test
- [x] A key created with no value never marked its hive, so it was gone after power off; an unloaded subtree came back (audit)
  - `RegCreateKeyEx` and `RegUnloadHive` mark; `test_hive_mark_follows_the_change`
- [x] Deletes marked the hive before the unlink, so a save in between settled it clean with the key in it (round 5)
  - `hive_mask_of` before, `hive_mark_mask` after, in all four; the same test
- [x] The desktop waited for a running save when the hive had changed during it (audit)
  - `registry_flush` tries the save lock and passes a hive whose lock is held; `test_hive_flush_waits_for_save`
- [x] The root of a live hive could be unloaded or deleted, and its hive never saved again (round 6)
  - `hive_is_root`, `hive_is_parent`: `ERROR_ACCESS_DENIED` from all five paths; `test_hive_root_is_not_removed`
- [x] Making, changing or deleting a volatile key had its whole hive written to disk again (performance)
  - `hive_mask_of` finds no hive for it, `reg_walk_path_ex` marks each lasting key made; `test_hive_volatile_key_marks_nothing`
  - The save itself left the desktop thread with 02-kernel-core/TODO-35 §1
- [x] Section 51 still described single reads, its stamp named a moved item, and the hive claims left out that saving is not on yet (completion)
  - The test that fails a real running save under a waiting flush goes with the hive tests of 02-kernel-core/TODO-14 §17
- [x] The mount check and the repair tool treated an unreadable file block differently
  - One rule: the inode that maps a block proves it in use, so both mark it, and marking only withholds it. The repair tool still reads file data and reports what it cannot read (`unreadable_data`); `test_ixfs_unreadable_file_block_is_marked`
- [x] Every create scanned the full-block map from its start, and the mount counted free inodes twice
  - Eight full table blocks are passed in one step, and the map is built in the pass that counts free inodes; `test_ixfs_mount_check_largest_volume`
- [x] Commit: `"fs: the mount check reads the inode table twice, and power off waits for a hive save"`

**Test checkpoint:** an inode that reads as zeros once during the mount check, with its block unmarked, mounts read-only and writes nothing; a checked flush started during a save returns only after that save, and saves the hive that is there then; an unreadable unmarked block is treated alike by the mount and the repair tool.

> **Test runner:** `scripts/debug/kernel/run-fs-tests.bat`; all PASS (the IXFS bad-inode-read, folder-walk and unreadable-block suites, and the running-save suite).
> **Notes:**
> - Shipped: `fsck_read_table`, `unreadable_data`, `hive_flush_locked` and `hive_flush_index`, the eight-block step in `ixfs_find_free_inode`.
> - Integrates: the mount check and the repair tool; power off, restart, `RegFlushKey` and the periodic flush, which save once TODO-35 section 1 wires `registry_load_hives()` into boot (the tests turn saving on).
> - Cost: the mount check reads the inode table twice (8 blocks more on the system volume); the everyday read path is unchanged.
> - Canonical doc: [IXFS core](../../docs/storage/ixfs-core.md).
> - Scope boundary: metadata checksums and atomic metadata writes are 05-storage-filesystems/TODO-06 section 1; damaged hive files are TODO-14 section 17.
> **Verified:** 2026-12-18 | commit `9df606f27` | 18/18 items | build OK | tests 95387 kernel PASS, CI parity 95355 PASS | boot matrix 50/50 legs PASS
> **Accepted:** [L] Unloading a volatile key, and a path of several new keys, do more hive work than needed (reason: hive saving is not on yet) -> XREF: 02-kernel-core/TODO-14 §17 (item: "Unloading a volatile key marks its parent's hive, so an unchanged hive is written again (TODO-12 §52 performance)" at line 801)
> **Accepted:** [L] A flush of a lasting key under a volatile one saves the whole hive (reason: hive saving is not on yet) -> XREF: 02-kernel-core/TODO-14 §17 (item: "`RegFlushKey` on a lasting key under a volatile one saves the whole hive, and can fail for a key no file holds (TODO-12 §52 last round)" at line 803)
> **Accepted:** [L] No test fails a real running save under a waiting flush (reason: hive saving is not on yet) -> XREF: 02-kernel-core/TODO-14 §17 (item: "A test fails a real running save while a checked flush waits for it (TODO-12 §52 completion)" at line 805)
> **Accepted:** [M] The periodic hive save runs on the desktop thread and can wait for the volume (reason: older than this section, hive saving is not on yet) -> XREF: 02-kernel-core/TODO-35 §1 (item: "Lazy writer: a worker thread saves marked hives on a 5 s cadence" at line 87)
> **Quality reviewed:** 2026-12-18 | Astra, 11 passes (2 plan, 6 round, 2 performance, 1 completion) | round, performance and completion P3 at `9df606f27`, their open findings in TODO-14 section 17 | scope: kernel-code-quality

## 53. Review follow-up 5: Native signatures of the file services

**Release:** 1

> **Spawned-by:** section 47 (review)

> **User impact:** none today: the five findings are fixed. Until the NTFS section's review has read the fixes, a mistake in one could still show wrong file data.

Section 47 (Review follow-up 4: Native signatures of the file services) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

All five are in the NTFS driver and are fixed. The NTFS roadmap's section 8 reviews them with everything else that changed there, so this section starts no review of its own subject: it closes when that one is stamped.

- [x] Missing compressed units are still reported as zero-filled data
  - Fixed at `6419d6fa3`; reviewed there -> XREF: 05-storage-filesystems/TODO-02 section 8
  - P2, round pass at `ad2e4bf27`, `src/kernel/fs/ntfs/ntfs_compress.c:272-296`
  - Recommendation: Track logical coverage independently from allocated clusters. Require explicit sparse mappings for zero-filled initialized ranges and reject uncovered VCNs. Add a mounted-reader regression with an entirely missing second compression unit.
- [x] Cache allocation failure bypasses MFT sector-tear verification
  - Fixed at `6419d6fa3`; reviewed there -> XREF: 05-storage-filesystems/TODO-02 section 8
  - P2, round pass at `ad2e4bf27`, `src/kernel/fs/ntfs/ntfs_cache.c:188-190`
  - Recommendation: Apply fixup after every successful raw read regardless of cache availability. Make only lookup and insertion conditional on cache initialization. Exercise a record whose mapping pairs cross a sector trailer with caching disabled.
- [x] Concurrent cache eviction can substitute another inode's data
  - Fixed at `6419d6fa3`; reviewed there -> XREF: 05-storage-filesystems/TODO-02 section 8
  - P2, round pass at `ad2e4bf27`, `src/kernel/fs/ntfs/ntfs_cache.c:192-199`
  - Recommendation: Serialize cache lookup and copying with victim selection, replacement and invalidation using a per-volume lock. Keep disk I/O outside the lock and recheck the cache before inserting a miss.

- [ ] Section 8 of the NTFS roadmap is stamped, and its review names none of the five findings -> XREF: 05-storage-filesystems/TODO-02 section 8

- [x] The mount accepts an MFT map whose first VCN is nonzero
  - Fixed at `6419d6fa3`; reviewed there -> XREF: 05-storage-filesystems/TODO-02 section 8
  - P2, round pass at `ad2e4bf27`, `src/kernel/fs/ntfs/ntfs_mft_alloc.c:178-196`
  - Recommendation: Require the base MFT map to begin at VCN zero, cover the required record range and contain no sparse extents. Translate records using the decoded VCNs and reject uncovered positions.
- [x] Refusing a mount abandons the volume, MFT cache and bitmap
  - Fixed at `6419d6fa3`; reviewed there -> XREF: 05-storage-filesystems/TODO-02 section 8
  - P2, round pass at `ad2e4bf27`, `src/kernel/fs/partition.c:1098-1100`
  - Recommendation: Provide a common NTFS volume teardown for partial initialization and invoke it before abandoning the mount. Verify allocation counts return to baseline after refusal.

---

## OS Comparison

| ⭐  | Feature                    | 🪟 Win11                          | 🐧 Linux                                 | 🚀 Impossible OS                                                            |
| --- | -------------------------- | --------------------------------- | ---------------------------------------- | --------------------------------------------------------------------------- |
| 💎  | SYSCALL/SYSRET fast path   | ✅ KiSystemCall64+LSTAR           | ✅ entry_SYSCALL_64                      | ✅ §2 LSTAR + SYSRET enabled                                                |
| 💎  | Typed failure return       | ✅ NTSTATUS on all NtXxx          | ✅ -ERRNO signed                         | ✅ §1 NTSTATUS + 66 codes                                                   |
| 💎  | Service descriptor table   | ✅ SSDT + shadow SSDT             | ✅ sys_call_table[]                      | ✅ §4 SSDT 477 + shadow stub                                                |
| 💎  | SW-interrupt compat path   | ✅ INT 0x2E (legacy)              | ✅ INT 0x80 (32-bit)                     | ✅ §3 INT 0x2E + 0x80                                                       |
| 💎  | IO_STATUS_BLOCK async I/O  | ✅ IOSB on all file Nt            | ⚠️ io_uring only                         | ⬜ §11                                                                      |
| 💎  | File metadata syscalls     | ✅ NtQuery/SetInfoFile            | ✅ stat/fstat/utimensat                  | ⬜ §13                                                                      |
| 💎  | Volume information         | ✅ NtQueryVolumeInformationFile   | ✅ statfs/statvfs                        | ✅ §49 -- four classes on FAT32 and IXFS, two on NTFS, FastFAT replies      |
| 💎  | Volume check at mount      | ✅ dirty bit, then chkdsk offline | ✅ journal replay, fsck on an error flag | ✅ §51 §52 -- inodes read twice at each mount; damage mounts read-only      |
| 💎  | Device I/O control         | ✅ NtDeviceIoControlFile          | ✅ ioctl()                               | ⬜ §13                                                                      |
| 💎  | I/O completion ports       | ✅ NtCreateIoCompletion           | ✅ epoll/io_uring                        | ⬜ §13                                                                      |
| 💎  | Process/thread create API  | ✅ NtCreate{Process,Thread}       | ✅ clone/execve                          | ✅ §7 23 handlers wired                                                     |
| 💎  | Thread context get/set     | ✅ NtGet/SetContextThread         | ✅ ptrace GETREGS                        | 🔄 §7 stubs (needs TODO-23)                                                 |
| 💎  | Named sync objects         | ✅ NtCreate{Event,Mutant}         | ✅ POSIX sem + futex                     | ✅ §8 Event+Mutant+Semaphore                                                |
| 💎  | Multi-object wait          | ✅ NtWaitForMultipleObj           | ⚠️ No direct equivalent                  | ✅ §8 all-or-none WaitAll, 64 max                                           |
| 💎  | Keyed events (futex)       | ✅ NtWaitForKeyedEvent            | ✅ futex()                               | 🔄 §8 stubs (T08-mem §10)                                                   |
| 💎  | Virtual memory syscalls    | ✅ NtAllocate/Free/Protect        | ✅ mmap/mprotect/munmap                  | ✅ §9 Alloc+Free+Protect+Query                                              |
| 💎  | Cross-process memory       | ✅ NtRead/WriteVirtualMem         | ✅ process_vm_readv                      | ✅ §9 Read+Write (identity)                                                 |
| 💎  | OS info query syscall      | ✅ NtQuerySystemInfo              | ✅ sysinfo + /proc                       | 🔄 §10 5 classes + defaults                                                 |
| 💎  | LastError per-thread       | ✅ TEB→LastErrorValue             | ✅ errno via TLS                         | ⬜ §11 + TODO-11 §1                                                         |
| 💎  | Registry syscalls          | ✅ NtCreate/Open/QueryKey         | ❌ No equivalent                         | ⬜ §14 + TODO-14                                                            |
| 💎  | Token/access control       | ✅ NtAccessCheck + tokens         | ✅ capabilities + DAC/MAC                | ⬜ §16 + TODO-15                                                            |
| 💎  | Namespace dir/symlink      | ✅ NtCreateDirectoryObj           | ❌ No kernel namespace                   | ⬜ §17                                                                      |
| 💎  | Memory-mapped sections     | ✅ NtCreateSection/MapView        | ✅ mmap with MAP_SHARED                  | 🟡 §18 SSDT 0x005C-0x0062; unmap-after-close + protection deferred          |
| 💎  | Timer objects              | ✅ NtSetTimer periodic            | ✅ timerfd_create                        | 🟡 §19 6 SSDT 0x007E-0x0083; absolute-time + SetTimerEx + tick-ISR deferred |
| 💎  | ALPC message ports         | ✅ NtAlpcSendWaitReceive          | ❌ No equivalent                         | 🟡 §20 (LPC stub) + §31 (ALPC stub), engine in TODO-24                      |
| 💎  | Debug API                  | ✅ NtDebugActiveProcess           | ✅ ptrace                                | ⬜ §21 + TODO-29                                                            |
| 💎  | Power management           | ✅ NtSetSystemPowerState          | ✅ sys_reboot + ACPI                     | 🔄 §5 NtShutdownSystem wired                                                |
| 💎  | Atom table                 | ✅ NtAddAtom/FindAtom             | ❌ No equivalent                         | ✅ §23 refcounted global atoms                                              |
| ⭐  | Syscall audit/tracing hook | ⚠️ ETW (heavyweight)              | ⚠️ seccomp-bpf / ptrace                  | ✅ §24 pre/post SSDT hook, deny + zero-overhead-when-off                    |
| 💎  | Default locale / UI lang   | ✅ NtQuery/SetDefaultLocale       | ✅ setlocale + LANG                      | 🟡 §23 query returns en-US; set fails-closed (priv, TODO-13 §6)             |
| ⭐  | ZwXxx CPL-gated aliases    | ✅ Internal, undocumented         | ❌ No equivalent                         | ✅ §12 zw.h + ProbeFor*                                                     |
| ⭐  | Stable native API contract | ⚠️ Undocumented                   | ❌ No stable native API                  | ⬜ §4+§12 -- numbered+public                                                |
| ⭐  | Syscall audit hook         | ⚠️ ETW, heavyweight               | ⚠️ seccomp-bpf, complex                  | ⬜ §24 -- first-class API                                                   |
| 💎  | Per-process syscall filter | ✅ SystemCallDisablePolicy        | ✅ seccomp-bpf + Landlock                | ⬜ §25 -- bitmap + BPF                                                      |
| 💎  | Kernel→user callbacks      | ✅ KeUserModeCallback             | ⚠️ Signals only                          | ⬜ §26                                                                      |
| ⭐  | SSDT integrity protection  | ⚠️ PatchGuard (periodic)          | ❌ No protection                         | ⬜ §27 -- HW write-protect                                                  |

> **Target after §1–§23 completion:** Impossible OS reaches complete NT native API coverage across 477 syscall endpoints. Current state is partial; many domain and deferred sections remain open.
> **§12** makes the `ZwXxx` layer an explicit, documented public contract -- Windows keeps it internal/undocumented and Linux has no equivalent.
> **§24** provides first-class syscall auditing -- no ETW complexity, no BPF programs, just a kernel callback with near-zero idle overhead.
> **§25** closes the per-process syscall filtering parity gap -- both Win11 and Linux restrict per-process syscall access; Impossible OS uses a fast bitmap with optional BPF programs.
> **§26** enables kernel→user callbacks required by Win32k for window procedure dispatch -- without it, `SendMessage` and `DispatchMessage` cannot work.
> **§27** provides hardware-enforced SSDT immutability -- simpler and more secure than PatchGuard's periodic checksums.

---

## Unit Tests

> Wire into `test_runner_init()` via `test_register_nt_api()` (XREF: `00-infrastructure/TODO-03-kernel-test-harness.md`).
> Boot tests run with `debug=1` or `test=1` in boot.conf.

- [ ] Create `src/kernel/test/test_nt_api.c` with:
  - **NTSTATUS macros (§1):**
    - `NT_SUCCESS(STATUS_SUCCESS)` returns true; `NT_ERROR(STATUS_INVALID_HANDLE)` returns true
    - `NT_SUCCESS(STATUS_ACCESS_DENIED)` returns false; `NT_WARNING(STATUS_BUFFER_OVERFLOW)` returns true
    - `NT_INFORMATION(STATUS_ALERTED)` returns true; `NT_ERROR(STATUS_MUTANT_NOT_OWNED)` returns true
  - **SSDT dispatch (§4):**
    - Valid index calls handler; invalid index returns `STATUS_NOT_IMPLEMENTED`
    - Index beyond table size returns `STATUS_NOT_IMPLEMENTED`, not a crash
    - SSDT has ≥ 477 registered entries (`SSDT_MAIN_COUNT`)
  - **Core handle ops (§6):**
    - `NtClose(INVALID_HANDLE_VALUE)` returns `STATUS_INVALID_HANDLE`
    - `NtCreateFile` on existing file returns `STATUS_SUCCESS` and a valid HANDLE
    - `NtClose` on a valid HANDLE returns `STATUS_SUCCESS`; second `NtClose` returns `STATUS_INVALID_HANDLE`
    - `NtDuplicateObject` from kernel-mode produces valid second handle to same object
  - **File I/O (§6, §13):**
    - `NtReadFile` populates `IO_STATUS_BLOCK.Status = STATUS_SUCCESS` and `Information = bytes_read`
    - `NtWriteFile` populates `IO_STATUS_BLOCK` correctly after write
    - `NtQueryInformationFile(FileBasicInformation)` returns non-zero creation time
    - `NtQueryAttributesFile` returns file attributes without opening
  - **Sync (§8):**
    - `NtCreateEvent` + `NtSetEvent` + `NtWaitForSingleObject` returns `STATUS_WAIT_0`
    - `NtWaitForMultipleObjects(WaitAny)` returns `STATUS_WAIT_0 + 1` when second object signalled
  - **Memory (§9):**
    - `NtAllocateVirtualMemory` with `MEM_COMMIT` returns a usable address; write/read round-trip succeeds
    - `NtProtectVirtualMemory` changes RW→RO; old protect returned correctly
    - `NtFreeVirtualMemory` on allocated region returns `STATUS_SUCCESS`
  - **System info (§10):**
    - `NtQuerySystemInformation(SystemBasicInformation)` returns correct page size and processor count
  - **Error propagation (§11):**
    - `RtlNtStatusToDosError(STATUS_ACCESS_DENIED)` returns `5`; `STATUS_NO_MEMORY` returns `8`
  - **ZwXxx (§12):**
    - ZwXxx kernel-mode call: `ZwClose` from CPL=0 skips user-buffer probe (no fault)
  - **Registry (§14):**
    - `NtCreateKey` + `NtSetValueKey` + `NtQueryValueKey` round-trip
  - **Token (§16):**
    - `NtOpenProcessToken` on current process returns valid handle
  - **Audit hook (§24):**
    - Register pre-call hook; verify it fires on `NtClose`
    - Unregister hook; verify no more callbacks
  - **Syscall filter (§25):**
    - Set filter blocking `NtWriteFile` on child; child's `NtWriteFile` returns `STATUS_ACCESS_DENIED`
    - Parent's `NtWriteFile` still works (filter is per-process)
    - `DisallowWin32kSystemCalls` blocks shadow SSDT calls
    - Locked filter (`SYSCALL_FILTER_LOCKED`) cannot be relaxed
  - **Kernel→user callback (§26):**
    - `KeUserModeCallback(0, ...)` fires user-mode callback; `NtCallbackReturn` returns result
    - Nested callback (depth 2) succeeds; depth > 64 returns `STATUS_STACK_OVERFLOW`
  - **SSDT integrity (§27):**
    - Write to SSDT page after init triggers BugCheck
    - `ssdt_register_late` with correct privilege succeeds
    - `ssdt_register_late` without privilege returns `STATUS_PRIVILEGE_NOT_HELD`
- [ ] Register in `test_runner_init()`: `test_register_nt_api()`
- [ ] Commit: `"test: add native API layer test suite"`

---

## Verification

- [ ] `bash scripts/build.sh clean` → `tail -1 build/build.log` → `=== BUILD OK ===`
- [ ] Headless QEMU serial log: Phase 3 shows `"syscall: fast path (SYSCALL/SYSRET) enabled"`
- [ ] Serial log at init: `"SSDT initialized: %u main slots (last=0x%03X), shadow stub ready"`
- [ ] `mov rax, 0x0000; syscall` from ring 3 reaches `NtClose` handler without a GPF
- [ ] INT 0x2E from ring 3 reaches the same `syscall_dispatch` with correct register mapping
- [ ] `NtCreateFile` on `X:\Logs\kernel.log` returns `STATUS_SUCCESS` and a valid HANDLE
- [ ] `NtClose(handle)` returns `STATUS_SUCCESS`; calling it again returns `STATUS_INVALID_HANDLE`
- [ ] SSDT slot for unimplemented index returns `STATUS_NOT_IMPLEMENTED`, not a crash
- [ ] `NtWaitForMultipleObjects` with 2 events, one signalled, returns correct index
- [ ] `NtProtectVirtualMemory` changes page protection; read-after-RO-change faults correctly
- [ ] `NtQueryInformationFile(FileBasicInformation)` returns valid timestamps
- [ ] `NtDeviceIoControlFile` routes to device driver dispatch
- [ ] `NtCreateKey` + `NtSetValueKey` + `NtQueryValueKey` round-trip succeeds
- [ ] `NtOpenProcessToken` + `NtQueryInformationToken(TokenUser)` returns correct SID
- [ ] `NtCreateDirectoryObject` + `NtCreateSymbolicLinkObject` + `NtQuerySymbolicLinkObject` round-trip
- [ ] `NtCreateSection(SEC_COMMIT)` + `NtMapViewOfSection` + write/read round-trip
- [ ] `NtSetTimer` fires after specified delay; `NtCancelTimer` cancels pending timer
- [ ] `TEB->LastErrorValue` at `gs:[0x68]` is updated after a failing `NtOpenFile`
- [ ] IOSB populated correctly: `Status = STATUS_SUCCESS`, `Information = bytes_read` after `NtReadFile`
- [ ] CPL=0 `ZwXxx` call skips user-buffer probe; CPL=3 call through same index validates pointer
- [ ] Syscall audit hook captures service numbers for all calls during test run
- [ ] Per-process syscall filter blocks `NtWriteFile` for child process; parent unaffected
- [ ] `KeUserModeCallback` → user-mode callback → `NtCallbackReturn` round-trip succeeds
- [ ] SSDT page write after init triggers `CRITICAL_STRUCTURE_CORRUPTION` BugCheck
- [ ] All 4 platforms: QEMU WHPX, QEMU TCG, VirtualBox, bare metal
- [ ] Commit: `"kernel: nt -- native API layer complete"`
