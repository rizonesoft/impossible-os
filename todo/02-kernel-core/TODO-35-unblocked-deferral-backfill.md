---
schema_version: 1
id: unblocked-deferral-backfill
domain: 02-kernel-core
status: draft
title: "TODO-35 -- Unblocked-Deferral Backfill (2026-07-27 cohort)"
---

# TODO-35 -- Unblocked-Deferral Backfill (2026-07-27 cohort)

> **Goal:** Ship the work that was deferred waiting on another section, whose owner has since shipped, and which no
> mechanism was ever going to come back to. This is real OS capability -- fault-recoverable user-buffer hardening,
> registry hive durability, quota enforcement, ELF unwind registration -- that was invisible to the overnight runner
> and would have been declared complete without it.

> [!IMPORTANT]
> **This is a ONE-TIME cohort, closed to new entries.** It exists because there was no owner-side sweep when these
> items were parked. That gap is now fixed: `implement-todo-section` step 18 runs
> `stranded_deferrals.py --owner <todo> --section <N>` on every section ship and re-opens what that section freed,
> while the owning TODO is still open. A future stranded item goes to its real owner, NOT here. If you find yourself
> adding an item to this file, the sweep failed -- fix the sweep instead.

> [!WARNING]
> **The parked items in the source TODOs stay `[/]`.** Each gains a reciprocal XREF to its item here. Do NOT flip a
> source item to `[ ]` in place: the sequencer's oracle classifies on the Implementation Order ROW plus section stamps
> and never on checklist items, so an in-place flip inside a shipped section is invisible to the runner AND drops out
> of `stranded_deferrals.py` (which matches `- [/]` only) -- invisible to both nets. A source item flips to `[x]` only
> when its section here ships, which the owner sweep does automatically at that point.

## Inputs

- [`src/kernel/registry.c`](../../src/kernel/registry.c) -- `registry_load_hives()`, `hive_load`, `RegSaveKey`/`RegRestoreKey`
- [`src/kernel/main/boot_storage.c`](../../src/kernel/main/boot_storage.c) -- the boot order: `vfs_init()`, `partition_mount_filesystems()`, `registry_init()`, the hives, the defaults
- [`src/kernel/cpu_security.c`](../../src/kernel/cpu_security.c) -- `copy_from_user()` line 398, fault-recoverable via a static exception table
- [`src/kernel/quota/quota_owner.c`](../../src/kernel/quota/quota_owner.c) -- `quota_charge_chain`
- [`src/kernel/pe.c`](../../src/kernel/pe.c) -- `loaded_module_t`, `s_kernel32_exports[]` / `s_ntdll_exports[]`
- [`src/kernel/eif.c`](../../src/kernel/eif.c) -- `eif_decompress_segment()` line 354 (the capability TODO-03's item still calls unimplemented)
- [`scripts/overnight/stranded_deferrals.py`](../../scripts/overnight/stranded_deferrals.py) -- the audit that found this cohort; `--gate` refuses fixpoint until each is dispositioned
- -> XREF: `02-kernel-core/TODO-14-registry-completion.md §2` -- source of 13 items; registry locking is arguably its scope, deliberately owned here so its file stays closed
- -> XREF: `02-kernel-core/TODO-25-kernel-resource-accounting-quotas.md §9` -- source of the quota-enforcement items
- -> XREF: `02-kernel-core/TODO-23-exception-dispatch-seh.md §13` -- shipped the fault-recoverable usercopy four items waited on
- -> XREF: `02-kernel-core/TODO-17-binary-system.md §5` -- source of the module-identity and unwind items

## Outcome

- The registry tree is SMP-safe, and hive durability (journal, dual-log recovery, lazy writer) rests on that rather than on a boot-time mutation window.
- User-buffer paths that refused non-NULL callers because no fault-recoverable copy existed now accept them safely.
- Quota limits that were stored and returned but never enforced are enforced.
- ELF modules register unwind data symmetrically with PE, and module identity survives beyond a bare name.
- `stranded_deferrals.py --gate` passes, so the runner can reach fixpoint honestly.

## Implementation Order

| ⭐  | Order | Deliverable                                                                                     | Depends On       | Status |
| --- | :---: | ----------------------------------------------------------------------------------------------- | ---------------- | :----: |
| ⭐  |   1   | Registry settings survive a restart                                                             | TODO-14 §14, §17 |  [x]   |
| 💎  |   2   | Registry save/restore hive bodies and transactional load                                        | §1               |  [ ]   |
| 💎  |   3   | Quota enforcement and job memory accounting                                                     | --               |  [ ]   |
| 💎  |   4   | Module identity and ELF unwind registration                                                     | --               |  [ ]   |
| ⭐  |   5   | User-buffer hardening on fault-recoverable usercopy                                             | --               |  [ ]   |
| 💎  |   6   | Boot, entropy, config and SRM leftovers                                                         | --               |  [ ]   |
| 💎  |   7   | Two alternating registry journals                                                               | §1               |  [x]   |
| 💎  |   8   | One-shot entropy values leave no copy on the disk                                               | §1               |  [ ]   |
| 💎  |   9   | Review follow-up: Two Alternating Registry Journals -- recovery                                 | §7               |  [x]   |
| 💎  |  10   | The cost of saving and loading a hive                                                           | §9               |  [x]   |
| 💎  |  11   | Review follow-up 2: Two Alternating Registry Journals -- 3 left when its review chain stopped   | §9               |  [ ]   |
| 💎  |  12   | Review follow-up: The Cost of Saving and Loading a Hive -- 1 left when its review chain stopped | §10              |  [ ]   |

> 💎 = parity -- Win11 and Linux both have these; we deferred them and the deferral went stale.
> ⭐ = exclusive -- the SMP-locked registry and the declared-safe user-buffer contract go beyond both.

---

## 1. Registry Settings Survive a Restart

> **Spawned-by:** root

Before this section, boot never called `registry_load_hives()`, so every setting was lost at a restart. Its items had been parked on "needs C:", though the volume was mounted before the registry was made.

Loading the hives is also what switches saving on. A load, the journal and the saving thread run while other CPUs change keys, so the section rests on the tree's lock, [Registry SMP Synchronization](TODO-14-registry-completion.md#14-registry-smp-synchronization), and on the proven save path, [Hive Recovery Proves Each Copy Before It Writes](TODO-14-registry-completion.md#17-hive-recovery-proves-each-copy-before-it-writes).

**Design.**

1. **Load first, then defaults.** Boot makes the root keys, loads the hives, and only then adds each default that is missing, so a default never writes over a setting. The consumers that read policy at boot (idle, log levels, heap, code pages) run after both.
2. **Facts of this boot are never saved.** What the firmware and the hardware say is written at each boot into volatile keys: all of `HKLM\HARDWARE`, which stops being a hive, as on Windows, and the boot, firmware and Secure Boot keys under `HKLM\SYSTEM`. The offered entropy and the cached benchmark stay saved. The screen size, the firmware advice and the entropy diagnostics are facts too.
3. **A value worked out from this machine is no default.** The heap limit is written only when someone sets it, so a later change of the default reaches every machine that set none. The default is 16 MiB whatever memory there is; growing it with the memory is 03-memory-concurrency/TODO-03 section 16. A limit on the boot command line holds for that boot and leaves the setting alone.
4. **A worker thread saves.** One kernel thread looks at the marks every 5 s and saves what changed; the desktop thread saves nothing. Each hive has its own next try after a failure. Shutdown and restart close the registry to changes, wait for a save that is running and save what is marked, so every change that was accepted is saved.
5. **A boot that runs the kernel tests saves nothing.** It keeps the registry in memory, as today, because the tests change settings at will. A boot with no `C:` does too, and says in the log that settings will not be kept; a flush then reports the failure.
6. **Every boot is numbered**, in a saved value as Windows does (`BootId`), and the number is logged. The second boot of a machine proves the restart by it.

- [x] A default is added only where there is no value, of whatever type, so a changed setting stays changed
- [x] Hardware and firmware facts live in volatile keys, and `HARDWARE` is no saved hive
- [x] The automatic heap limit is not stored as a setting, and a limit on the boot command line leaves the setting alone
- [x] Each boot adds one to a saved boot number (`BootId`) and logs it
- [x] A boot that runs the kernel tests neither loads nor saves hives
- [x] Shutdown ends saving before the volumes close: it waits for a save that is running, saves what is marked, and no save starts after
- [x] With no `C:` the log says settings will not be kept, and `RegFlushKey` reports it
- [x] The workaround that published the registry late is gone from `boot_storage.c`: it is ready once the tree is made
- [x] Boot loads the hives before the defaults
  - The fault of the first attempt (March 2026) cannot be run again. That loader held about 1.3 KiB of stack for each level of keys, had no limit on depth, wrote through raw key pointers and took no lock; today's has a depth limit of 12, checks the whole payload first and loads under the lock
- [x] The boot matrix starts one machine three times: the saved boot number is right after a clean shutdown and after a power cut, on KVM and TCG
- [x] A start that cannot read the hive loads its backup, and two flushes after the fault clears leave the newer hive alone (unit test on a RAM volume)
- [x] One hive that fails to save hides no other: every hive is tried, each failure is logged, and the caller gets the count (`registry_flush_checked`)
- [x] A journal is dropped only once its copy into the hive reached the device (`hive_settle_old`, shipped with 02-kernel-core/TODO-14 §17)
- [x] A hive is read once: the image that was checked is the one loaded (`hive_load_best`, shipped with 02-kernel-core/TODO-14 §17)
- [x] Lazy writer: a kernel thread saves marked hives every 5 s, waiting longer while a save fails, and the desktop thread saves none
  - It starts once the scheduler is up, because `task_init()` forgets every thread made before it
- [x] From the start of the last save a change is refused with `ERROR_SHUTDOWN_IN_PROGRESS`, so none is accepted and then lost (round 1)
- [x] A hive whose save fails waits alone for its next try; the others are saved as they change (round 1)
- [x] A key too deep for the hive's reader is refused when it is made, copied or loaded, instead of stopping every save of its hive (round 1)
- [x] A hive's folder that could not be made at the start is tried again before the next save (round 1)
- [x] A whole journal or backup of another key's hive is not loaded, nor put over this one (round 1)
- [x] `NtFlushKey` reports a flush with no `C:` as a failure (round 1)
- [x] A limit on the boot command line goes over a saved heap limit that the load has put in force (round 1)
- [x] A hive written before facts were left out brings none of a volatile key back, and a fact key made anew is still volatile (round 1)
- [x] The last slots of the key and value pools stay free for what the next start makes, so a full hive this system saved leaves out no default and no boot number (round 1)
- [x] The boot matrix also proves the DEFAULT hive, ends boots two and three in a power cut whatever the caller has set, and its own test counts all three (round 1)
- [/] DEFERRED: the VirtIO disk driver reads its settings before the registry is there. -> XREF: 05-storage-filesystems/TODO-01 §9 (item: "One entry point, called after the hives and the defaults are in")
- [x] Power off tries a save again while the disk fails, up to three times (round 2)
- [x] The saving thread passes over a hive another save is at, and saves the next (round 2)
- [x] A setting cannot be renamed to a name whose contents the next start leaves out (round 2)
- [x] Saved settings, the defaults a start adds and the facts of a boot have pool room of their own, enough for 16 CPUs and 64 firmware tables (round 2)
- [x] Only a start leaves old facts out; a hive someone loads keeps all it holds, and room is counted for what is taken in (round 2)
- [x] A copy into `HKLM` or `HKU` is held to the depth of the hive it lands in (round 2)
- [x] Renaming another key does not cancel the heap limit of the boot command line (round 2)
- [x] Whose hive a file holds is read from its root record, not from its header alone (round 2)
- [x] Volatile allocations still consume the settings budget
  - Fixed: each hive has pool room of its own, so an older copy of one never leaves no room for another, and what a boot finds out takes none of it (round 3)
- [x] The fact reserve omits substantial supported firmware and SMBIOS inventories
  - Fixed: the room for volatile keys holds 16 CPUs, 16 memory modules, 16 updatable devices and 64 firmware tables together (round 3)
- [x] A volatile leaf can leave partially created persistent ancestors
  - Fixed: a new path counts the keys that are saved and the volatile one at its end each against its own room (round 3)
- [x] Deleting a saved 16 MiB heap limit can leave the boot override active
  - Fixed: deleting a saved heap limit brings the default back, also where the two are the same number and the boot gave another (round 3)
- [x] Mixed tree copies reject deep branches that land entirely in volatile storage
  - Fixed: a copy or a load into keys no hive saves is held to neither the depth nor the room of a hive (round 3)
- [x] Imports into missing volatile descendants use the persistent budget
  - Fixed: a load takes the state of the key it lands in, so it counts against the room for what no hive saves (round 3)
- [x] A default is looked up and set in one hold, so a value set meanwhile stays (round 3)
- [x] Recovering an older backup can disable persistence for an intact hive
  - Fixed: no longer, each has its own room (round 3)
- [x] One walk decides whether a load fits, by the keys it lands in, so one that is refused changes nothing (redesign plan pass)
- [x] The depth a load may have counts only the keys a hive saves (redesign plan pass)
- [x] Renaming precreated fact ancestors can grow SYSTEM beyond its reload capacity: keys made before saving starts are counted, and a key of a full hive keeps its name (redesign plan pass)
- [x] Missing fact ancestors incorrectly impose the hive depth limit: each missing key of a path, a copy or a load now counts where it lands (redesign plan pass)
- [x] Missing fact keys lose their volatile exclusion during load preflight: a start's load asks room for the key alone, as it makes it (redesign plan pass)
- [x] Incremental hive growth exhausts IXFS extents and loses accepted settings
  - Fixed: a copy that has to grow is made anew, in one piece (round 4)
- [x] IXFS gives a file the block after its last, or a free run long enough for the write, so fewer files reach the four-extent limit (round 4)
- [x] Failed busy-hive test can flush test state over the real SOFTWARE hive
  - Fixed: its real path comes back only once every worker has ended (round 4)
- [x] A key lookup compares names of the same hash only, so a load of hundreds of names that share a bucket stays short (performance pass)
- [x] A save sizes the tree once, writes it in the next hold and sums it once (performance pass)
- [x] The saving thread takes no lock for a hive that has not changed, and looks for no folder for one that is held (performance pass)
- [x] IXFS looks for a free run only in groups that have free blocks (performance pass)
- [x] A hive file in which a key holds one name twice is refused, and is not taken over a whole copy (completion pass)
- [x] An image without the kernel tests keeps its settings also with `debug=1` or `test=1` (reconciliation)
- [x] A hive copy of more names than the registry holds is passed over by its header, unread, and is kept (reconciliation)
- [x] The host fuzzer runs the check for double names against a comparison of every pair (reconciliation)
- [x] The check for double names sorts their hashes, so no set of names in a file makes it slow (performance pass)
- [x] A whole copy of a hive that has no room gives way to the next one, and is not saved over (reconciliation)
- [x] Commit: `"registry: settings survive a restart"`

**Test checkpoint:** a setting written before a restart is read after it and after a power cut; the lazy writer saves without the desktop waiting. Test on: QEMU TCG (timing-sensitive ordering), QEMU KVM, bare metal.

> **Test runner:** `scripts/debug/kernel/run-abi-tests.bat` and `scripts/debug/kernel/run-fs-tests.bat`; all PASS. The restart itself is proven by the trend legs of `scripts/test-smoke-matrix.sh`, which start one machine three times.
> **Notes:**
> - Shipped: boot loads the hives, then adds the defaults that are missing; a kernel thread saves what changed every 5 s; shutdown saves the rest; each boot is numbered (`BootId`).
> - Integrates: the idle, log, heap and code page settings are read after the load; facts of this boot live in volatile keys and never reach a file.
> - A hive copy that is damaged, unreadable or too large gives way to the next one, and one that may be newer than the loaded tree is never saved over.
> - Canonical doc: [Registry](../../docs/kernel/registry.md).
> - Scope boundary: two journals are section 7, one-shot entropy section 8, file system crash ordering 05-storage-filesystems/TODO-06; bare metal has not been run.

> **Verified:** 2026-12-20 | commit `b1ac878a6` | 60/61 items | build OK | tests 96680 kernel PASS, CI parity 96648 PASS | boot matrix 52/52 legs PASS
> **Deferred:** [M] The VirtIO disk driver reads its settings before the registry is there (reason: infra) -> XREF: 05-storage-filesystems/TODO-01 §9 (item: "One entry point, called after the hives and the defaults are in" at line 210)
> **Accepted:** [L] A start that loads a journal checks the hive beside it in full (reason: scope) -> XREF: 02-kernel-core/TODO-14 §18 (item: "A start that loads a journal only asks whether the hive beside it can be read" at line 988)
> **Accepted:** [L] Loading a new key searches for each value it adds (reason: scope) -> XREF: 02-kernel-core/TODO-14 §18 (item: "Loading a new key's values does not search for each one" at line 990)
> **Quality reviewed:** 2026-12-20 | Astra, 23 passes (6 plan, 4 round, 7 performance, 1 completion, 5 reconciliation) | rounds stopped by the spiral detector, their findings fixed; reconciliation clean and performance P3 at `b1ac878a6`, both over the final source | scope: kernel-code-quality

---

## 2. Registry Save/Restore Hive Bodies and Transactional Load

**Release:** later

The privilege gates for these shipped in TODO-15 §8 (`SeSinglePrivilegeCheck` is live at `security/privileges.c:241`).
The hive I/O bodies behind them did not -- both entry points return an error today, so the privilege check guards a
function that cannot succeed. Recorded twice in the cohort, from TODO-14 and from TODO-15; it is one piece of work.

The `FileHandle`-taking variants (`NtSaveKey`/`NtRestoreKey`) stay OUT of scope: they need `FileHandle`->path
resolution, which does not exist in the tree. Those two source items are dispositioned `park`, not filed here.

- [ ] Implement the `RegSaveKey` hive-write body: serialize the subtree under the section-1 lock, write through the journal path, and return a real status instead of the current error.
- [ ] Implement the `RegRestoreKey` hive-read body with validation before any live mutation, so a malformed hive cannot half-apply.
- [x] `hive_load` loads a hive whole or changes nothing: its room is counted in the hold that fills the tree. -> XREF: 02-kernel-core/TODO-14 §14
- [ ] Commit: `"registry: implement save/restore hive bodies on a transactional load"`

**Test checkpoint:** save-then-restore round-trips a subtree with values of every type; a truncated hive is rejected by the validate pass with the live tree unmodified; a fault injected mid-apply leaves no partial subtree. Test on: QEMU TCG, QEMU KVM.

---

## 3. Quota Enforcement and Job Memory Accounting

**Release:** 1

`quota_charge_chain` is live at `quota/quota_owner.c` and TODO-21 §13 has shipped, so the accounting substrate these items waited on exists. What is missing is enforcement: working-set and pagefile limits are stored and returned but never acted on, and `JOBOBJECT_EXTENDED_LIMIT_INFORMATION`'s memory fields report 0 rather than real pool bytes -- a caller reading them gets a confident wrong answer.

- [ ] Per-process VM/commit counters so working-set and pagefile limits can be enforced rather than merely stored.
- [ ] Enforce the stored working-set and pagefile limits at the allocation path, returning the documented failure status on breach.
- [ ] Populate `JOBOBJECT_EXTENDED_LIMIT_INFORMATION` memory fields with real pool bytes instead of 0-means-no-limit.
- [ ] Quota inheritance: a child gets its own process block and SHARES the parent user block; teardown mirrors the job-detach path.
- [x] Per-user caps: a privileged `quota.user.<type>` tunable per type, whose change re-limits live blocks. Setting one in the running system -> XREF: 02-kernel-core/TODO-02 §12
- [ ] Targeted-cleanup seam: a cache-drain / log-trim / refuse-new-handles entry point so pressure has somewhere to act.
- [ ] Bring `quota_pressure_tick` under the 100 us single-DPC watchdog threshold: it is the sampler DPC and it OVERRUNS on every observed boot.
      Measured 2026-07-28 on a 2-CPU WHPX boot: `llvm-addr2line` resolves the repeat-offending DPC `0x219f80` to `quota_pressure_tick`
      (`src/kernel/quota/quota_pressure.c:1294`), and it ran 100-481 us against the 100 us threshold in `dpc.c`, continuously, for the
      whole capture. TODO-34 counted **567 `pressure tick overran` lines plus 1776 DPC-watchdog lines** in an earlier capture and recorded
      them as "owned elsewhere" -- no such owner existed anywhere in `todo/` until this item, so the perf defect had been characterised
      three times and assigned zero times. The sampler's own overrun report already carries partial suppression; the DPC watchdog's does
      not, so the real fix is making the tick fast enough rather than quieting either reporter.
      Split the work honestly: profile which of `sample` / `due` / `arm` / `drain` dominates (the overrun line already prints all four,
      and `drain` is frequently the largest), then either bound the per-tick drain batch or move the drain off the DPC path.
      -> XREF: `02-kernel-core/TODO-34-serial-log-signal-to-noise.md` (item: "Rate-limit the DPC-watchdog warning" -- the log-noise half)
- [ ] Commit: `"quota: enforce working-set and pagefile limits, report real job memory"`

**Test checkpoint:** a process exceeding its working-set limit is refused with the documented status; job memory fields report nonzero pool bytes matching the ledger; a child shares the parent user block and teardown leaves no leaked charge. Test on: QEMU TCG, QEMU KVM.

---

## 4. Module Identity and ELF Unwind Registration

**Release:** later

TODO-20 §5 and TODO-23 §6 shipped. ELF modules still register no unwind data, so an exception unwinding through an ELF frame has nothing to consult while the PE path has `.pdata`. Module identity is still a bare `name`, which is not enough to match a module to its symbols.

- [ ] Extend module identity beyond `name`: image-ID storage for EIF `build_id`, PE CodeView GUID, and ELF `.note.gnu.build-id`.
- [ ] Register ELF `.eh_frame_hdr` unwind data symmetrically with PE `.pdata`: add the fields to `loaded_module_t` and parse `PT_GNU_EH_FRAME`.
- [ ] `NtQuerySection(SectionImageInformation)`: persist the PE optional-header fields (ImageBase, entry, stack sizes) on the section object so the query returns real values.
- [ ] ELF constructor/destructor ordering: call `DT_PREINIT_ARRAY` (main executable only) then `DT_INIT`/`DT_INIT_ARRAY` in dependency order.
- [ ] Commit: `"exec: register ELF unwind data and extend module identity"`

**Test checkpoint:** an exception unwinding through an ELF frame finds its FDE via `.eh_frame_hdr`; a module reports a build-ID distinct from its name; `NtQuerySection` returns the real ImageBase rather than a zero. Test on: QEMU TCG, QEMU KVM.

---

## 5. User-Buffer Hardening on Fault-Recoverable Usercopy

**Release:** 1

Four call sites refuse a legitimate non-NULL user buffer purely because no fault-recoverable copy existed when they were written. It exists: `copy_from_user()` at `cpu_security.c:398` recovers a `#PF` inside `__uaccess_copy_from` via a static exception table and returns -1 rather than bugchecking. Each of these is now a small, bounded change, and each currently presents as a capability gap to a caller.

- [ ] Boundary probe+copy for a non-NULL `Environment` in the environment-block path: copy the caller block into a terminated kernel snapshot, then operate on the snapshot.
- [ ] Apply the same probe+copy to `RtlQueryEnvironmentVariable_U`'s non-NULL `Environment`, which currently refuses it outright.
- [ ] `NtSetInformationProcess(ProcessMitigationPolicy)`: read the range-only-probed ring-3 buffer through the fault-recoverable path instead of deferring the class.
- [ ] Honor the client `SecurityQos` for RING-3 ALPC clients, copying the user attribute block through the recoverable path.
- [ ] Commit: `"kernel: accept non-NULL user buffers via fault-recoverable usercopy"`

**Test checkpoint:** each path accepts a valid user buffer and returns the documented error (never a bugcheck) for an unmapped one; a fault injected mid-copy leaves no partial kernel-side state. Test on: QEMU TCG (fault-path timing), QEMU KVM, bare metal.

---

## 6. Boot, Entropy, Config and SRM Leftovers

**Release:** 1

The tail of the cohort: each waited on a capability that is now present, verified at file:line during the 2026-07-27
triage. Grouped because none is large enough to carry a section alone, not because they share a subsystem.

- [ ] Harden `media_role_locate_blackbox_fs()` in `bootx64.c`: bind BlackBox by GPT name/GUID rather than FAT label alone.
- [ ] Admin external-entropy one-shot (Win11 `ExternalEntropy` parity): wire `entropy_external_consume()` to its registry-backed admin path.
- [ ] Canary seed sharing: feed `csprng_u64()` into `canary_init()`, which is live in `main.c`.
- [ ] Mint the klog session key at `klog_disk_enable()` via `csprng_fill()`, gated on `csprng_crypto_ok()` with skip+WARN when degraded.
- [x] LZ4-compressed EIF segments load: the EIF loader decompresses each one, tested in the exec suite
- [ ] Per-provider stack-trace flag for klog: capture frames via `RtlCaptureStackBackTrace` (live at `rtl/unwind.c:1266`) and symbolize.
- [ ] Complete the `SYSTEM_KERNEL_CONFIG_INFORMATION` set/write contract; the shared ABI struct already exists in `nt/sysconfig_info.h`.
- [ ] Enforce `SeSystemProfilePrivilege` on config writes using `SeSinglePrivilegeCheck` (live at `security/privileges.c:241`).
- [ ] Per-key provenance in the config query class: snapshot fields shipped, per-key provenance did not.
- [ ] `GetCommandLineW()` returns `PEB->ProcessParameters->CommandLine.Buffer` from the real PEB rather than a placeholder.
- [ ] Elevation-transition invocation: allow `NtCreateProcess` to raise child integrity level above parent under the SRM's rules.
- [ ] Spawn CSRSS as a `SYSTEM`-token process at kernel init Phase 3.
- [ ] Commit: `"kernel: land the unblocked boot, entropy, config and SRM deferrals"`

**Test checkpoint:** each item verified against its own subsystem's suite; the klog session key is present and distinct per boot; `GetCommandLineW` returns the real command line for a spawned process; config writes without the privilege are refused. Test on: QEMU TCG, QEMU KVM; bare metal for the boot-media item.

---

## 7. Two Alternating Registry Journals

> **Spawned-by:** §1 (split)

A hive file the disk cannot read keeps that hive unsaved, so every change to it is lost at each restart. And a hive is saved through one journal today, and a whole copy of the hive is written each time. Windows NT keeps two logs and writes only what changed, so a save that is cut short never costs the last good state and a change of a few bytes costs a write of a few pages.

**Approach:** (decided 2026-12-20, `todo/answers.md` Q175)

1. Each save writes one entry to the journal the last state does not rest on: a header page, then the 4 KiB pages of the new hive file that differ. The header holds its sequence number, the list of pages and the checksum of the hive header it was made against. All of it goes in one write and is flushed. Whatever part of that a crash leaves, the header proves itself by its checksum, and the pages by point 4.
2. Before that, every copy the last whole state rests on is flushed: after a flush that failed, a copy read back may be in the device's cache only.
3. Then the backup gets the pages in which it differs from the last whole hive, and the hive gets the new pages, each flushed before the next copy is touched. A save that cannot write the backup stops before the hive; a backup that has to be kept (not read, or of a newer format) is renamed first, and with no free name for it the save fails. Last, the entry is marked as installed and flushed (and an older one that a cut-short save left unmarked), and a save that cannot do it fails; a start that loads the hive itself marks it too, or has the hive saved again. An entry stays, for the case that the hive is damaged later.
4. A load lays an entry's pages over the hive, or over the backup, and takes the result only if the hive's own two checksums prove it whole and it carries the entry's sequence number: the pages of an older entry under a new header can make a whole hive too, the older one.
   - Over a whole hive an entry counts when it was made against that very hive and is not marked installed; the older one only while the newest is such an entry too, so that a save cut short in its own journal leaves the one before. So a hive file put back by hand, even the one before, is loaded and not undone.
   - Without a whole hive, the state with the highest sequence number is taken: an entry over the hive or the backup, or the backup. It is held while the backup is not readable or not for this system, since that may be newer. The next save takes a number above every sound copy there is.
   - No state needs two entries: the hive is touched only after the backup has the state before it. So one damaged file costs nothing; with two damaged, in pages the newest entry leaves out, the state before it is taken.
5. The entry covers every page that differs from the bytes the hive has on the disk now, or from the last whole hive. With no whole hive to start from it has every page. A save after one that was cut short writes over the journal that, with the backup, makes the hive there is, so it first puts that hive in the backup. So a hive damaged half way through a write needs no repair before the next save, and the backup with the newest entry gives the newest state too.
6. A hive that has to grow in blocks has its file made anew, in steps of 16 KiB. Its journal holds only the pages that changed, not a full entry: section 9 owns that.
7. A file whose read fails is noted in a small file beside the hive. When its read fails at the next start too, it gets another name, `.kept1` to `.kept9`, in one step and on its own, and is never written again: one lost file costs no finished save, and a kept hive is whole by itself, so no copies of the others go with it. With no free name the hive stays held. Only the part of a file in use counts. Too little memory, a newer format and a hive too large for this system are no failed reads: the hive is held, as before. `HKLM\HARDWARE\RegistryRecovery` says which hives are older or not saved, for the desktop to show.
8. A change that moves no other record writes a few pages. A new value goes after the others of its key, and a load keeps their order, so a start does not write the hive anew. A record that grows still moves what follows it: stable places for records are 02-kernel-core/TODO-14 §8.

- [x] A file that cannot be read at two starts in a row is set aside under another name, and the hive is saved again
  - Which files failed is noted in a small file beside the hives. Running out of memory, a newer format or a file too large is no failed read: the hive is held
  - `HKLM\HARDWARE\RegistryRecovery` says which hives may be older and which are not saved; the log says it too
- [x] Two journals in turn, `SYSTEM.hive.log1` and `.log2`, each with the pages one save changed and its sequence number
- [x] A save writes the older journal and flushes it, then the backup, then the hive, and marks the entry as installed; a save of what the disk has writes nothing
- [x] A load takes the newest state that proves whole, and a hive file put back by hand is not undone
- [x] New values and subkeys go after the others, so a start does not write the hive anew
- [x] A failed flush cannot cost the last good state: what it rests on is flushed before anything is written over (plan pass)
- [x] A file is set aside without taking a state apart (plan pass); superseded by the single rename of Q175, which keeps no copies of the others
- [x] A read that fails, no memory, too large, newer and damaged are told apart (plan pass)
- [x] Without a whole hive the highest save number wins (round 1)
- [x] A finished save marks its journal on the device, so it does not undo a hive file put back by hand (round 1)
- [x] A backup of a newer format, or too large, is kept (round 1)
- [x] A bad place in an unused part of a file, or too little memory, does not count against the file (round 1)
- [x] A damaged hive is held while its backup cannot be read or is of a newer format, since that may be newer (round 2)
- [x] A save's number is above that of every sound copy, the backup included (round 2)
- [x] An older journal that a crash left unmarked undoes nothing once a newer save is finished (round 2)
- [x] A journal that cannot be marked at a start is logged and the hive saved again (round 2)
- [x] A save fails rather than go on without its backup, so no state rests on two journals; a backup to be kept is renamed first (round 2)
- [x] A crash between two renames costs nothing: each kept file is on its own, and the next start renames the second (round 2)
- [x] A bad sector behind the last byte in use, or in a hive of a newer format, does not count against the file (round 2)
- [x] The hive code closes the share slot it opened, so it never gives back another program's (round 2)
- [x] A journal has every page behind the part of the hive in use, so a bad place there cannot cost the newest save (round 3)
- [x] A save that cannot tell whether a `.kept` name is free fails, and leaves the backup that has to be kept (round 3)
- [x] A kept file is renamed on its own, in one step: the set of copies, its number and its two-start bookkeeping are gone (round 3, two plan passes)
- [x] A finished save marks the journal a cut-short one left too, so a hive put back by hand wins with the newest journal damaged (round 3)
- [x] A hive file that a program has open without sharing is in use, not unreadable: the save waits, and nothing is renamed (round 3)
- [x] A journal of a newer format stays where it is when its pages cannot be read; a save with no number left fails (round 3)
- [x] Resuming an interrupted rename can overwrite the original kept hive
  - Fixed: a kept file is only ever renamed, never written, also with a hive put back by hand beside it
- [x] Exhausting kept names silently destroys a protected backup
  - Fixed: the save fails and leaves the backup; `docs/kernel/registry.md` says what to do
- [x] A damaged installation marker can undo a manual hive restore
  - Fixed: the mark has all 32 bits set and at least three of its four bytes decide, so no single bad byte makes a journal pending again, or finished
- [x] A failed recovery-note read releases an unfinished transaction; a newly unreadable companion can be omitted from a completed kept set
  - Gone with the set: there is nothing to finish, and a lost note only means one start more before a file is renamed
- [x] A torn installed mark can hide the previous whole journal
  - Cannot happen: the mark and the sequence are in one 512-byte sector, which a disk writes whole. A `_Static_assert` in `include/registry.h` keeps them there
- [x] A power cut during rename can leave a protected hive with neither name
  - On FAT32 only, in its rename: added to the write-order item there -> XREF: 05-storage-filesystems/TODO-04 §18 (item: "`scache_flush` writes dirty sectors in cache-slot order")
- [x] An interrupted installation can undo a manual hive restore
  - Decided: the files are then what a cut save leaves, and finishing that save is what the journal is for. `docs/kernel/registry.md` says to delete both journals with such a restore (`todo/answers.md` Q175)
- [x] Retrying an interrupted save can discard the last finished state's recovery journal
  - Fixed: such a save first puts the hive there is in the backup, so no journal it writes over is the only way to it; tested with a cut at every write
- [x] A successful save with no recoverable predecessor can leave an incomplete journal
  - Fixed: with no whole state before it a journal has every page
- [x] Replacing the previous journal destroys the only recovery path before its replacement is durable
  - Fixed with the item above: the backup has that state before the journal is written over
- [x] Small journal updates leave large tails that every subsequent operation rereads
  - Fixed: a journal is read to the end of its entry; tested with a long first entry used again for a small one
- [x] Removing two-journal recovery can roll back a complete save
  - Decided: no state rests on two journals. One damaged file costs nothing; it takes two, damaged after the save (`todo/answers.md` Q175)
- [x] Removing an environment variable gives back its slot in the array
- [x] The leak check counts the bytes asked for, so block slack neither hides nor fakes a leak
- [x] Commit: `"registry: two alternating journals per hive"`

**Test checkpoint:** a hive survives a simulated crash in the middle of a journal write and comes back at the last committed state; so do a cut or a failed flush at every device write of two saves in a row, growth included; a hive file put back by hand loads; a torn commit marker is refused in favour of the other log. Test on: QEMU TCG, QEMU KVM, bare metal.

> **Test runner:** `scripts/debug/kernel/run-fs-tests.bat` and `scripts/debug/kernel/run-abi-tests.bat`; all PASS. The restart is proven by the trend legs of `scripts/test-smoke-matrix.sh`.
> **Notes:**
> - Shipped: each save writes one journal entry to the journal the last state does not rest on, then the backup, then the hive; a start takes the newest whole state of the four files.
> - Integrates: an unreadable file is renamed on its own to the first free `.keptN`; the note says which reads failed at the last start.
> - A save after one that was cut short first puts the hive in the backup; with no whole state before it a journal has every page.
> - Canonical doc: [Registry](../../docs/kernel/registry.md); decisions in `todo/answers.md` Q175.
> - Scope boundary: further power-cut cases with a second fault are section 9; one-shot entropy values section 8.

> **Verified:** 2026-12-21 | commit `80687e3db` | 41/41 items | build OK | tests 98040 kernel PASS, CI parity 98008 PASS | boot matrix 53/53 legs PASS
> **Quality reviewed:** 2026-12-21 | Astra, 17 passes (9 plan, 3 round, 4 performance, 1 completion) | round chain stopped by the spiral detector, one journal-read cost fixed and a shrink fix reverted after review; the completion pass ended at P1 and the stamp went in by the gate's logged opt-out on the watcher's order; every open finding filed in section 9 | scope: kernel-code-quality

---

## 8. One-Shot Entropy Values Leave No Copy on the Disk

**Release:** 1

> **Spawned-by:** §1 (split)

An administrator can offer entropy once through the registry. Once hives are saved, a copy of the value can stay in a journal or a backup after it was used, so the offer is refused until every copy can be removed first.

- [ ] Secure one-shot deletion across main + journal + `.bak` before cross-reboot absorb.
- [ ] Recovery tests: post-consume corruption must not reintroduce a consumed `ExternalEntropy` value.
- [ ] The persistence gate in the entropy registry (registry_persistence_active) goes once the secure deletion above works
  - Left in, it refuses every administrator entropy offering from the day hives are saved. Handed here on 2026-12-18 and not listed until the item check found it.
- [ ] Recovery test: a failed save of another hive does not discard a one-shot value that SYSTEM has saved
- [ ] Commit: `"entropy: a one-shot offer is gone from every copy before it is used"`

**Test checkpoint:** an offer made before a restart is used once after it, and no hive, journal or backup on the disk holds its bytes. Test on: QEMU TCG, QEMU KVM, bare metal.

---

## 9. Review follow-up: Two Alternating Registry Journals

> **Spawned-by:** section 7 (review)

> **User impact:** Losing the newest journal revives an older superseded save, and the other findings below, stay in the shipped code until this section lands.

Section 7 (Two Alternating Registry Journals) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] Losing the newest journal revives an older superseded save
  - Closed by the design of Q176: every journal entry holds the whole hive, so no entry rests on a file a later save rewrites
  - `test_hive_one_page_saves` loses each of the three files after every cut of a save and still loads the last state or the one it was making
- [x] Sequence arithmetic can hide the newest complete generation
  - `HIVE_SEQUENCE_MAX` (`include/registry.h`) is the last number a save takes and a load ranks; a save refuses before it writes anything past it
  - `test_fat32_hive_put_back` takes the last number, loads its journal over a damaged hive, and refuses the save after it
- [x] An interrupted kept set is abandoned when the remaining file becomes readable
  - Closed by removal: the kept set is gone since `9bc36fe26`; each unreadable file is renamed on its own
- [x] A failed note flush can leave a durable transaction pointing at deleted companions
  - Closed by removal: no companion copies or transaction note since `9bc36fe26`
- [x] A newer-format journal can still be renamed after a payload read error
  - `hive_read_bytes` classifies a journal by its header before it reads the pages; `test_fat32_hive_newer_journal_stays` fails its pages at every start and the journal stays
- [x] The final-sector retry still rejects readable hive contents on IXFS
  - Dropped by decision (Q177): IXFS proves a block by its whole CRC, and the newest journal now holds the whole hive, so a hive file that fails to read loses nothing
- [x] Sharing and handle exhaustion are still classified as disk failures
  - `hive_open` reports a share refusal, a full slot table and a delete-pending file as in use (`HIVE_NO_MEMORY`), which never counts toward setting a file aside
  - `test_fat32_hive_needs_its_backup` loads twice with every slot of the hive taken: held, nothing renamed, and whole once the programs close it
- [/] Exact-slot closes still race concurrent handle allocation
  - A VFS change, not the registry's: owned by 05-storage-filesystems/TODO-04 §22 (item: "Two opens at once never get one share slot")
- [x] Growing the backup can destroy the only remaining recovery base
  - Closed by removal: no save writes the backup; a save that writes tries to delete one an earlier build left, unless it is unread or of a newer format, and the next save that writes tries again when another program had it open
- [x] Growing the main hive leaves no independent recovery image
  - A save writes and flushes a whole journal entry before it touches the hive (`hive_set_save`); the one exception is a hive that is not whole beside two journals that each rebuild a whole hive, which is rewritten first (Q178); the cut test above covers a hive that grows
- [x] Falling back to an older backup leaves RegistryRecovery empty
  - `hive_load_best` sets `*older` when what loads is older than a save known to have finished (`hive_set_older`); `registry_load_hives` notes it in RegistryRecovery
  - A clean journal replay is not older: `test_fat32_hive_damage_is_seen` checks both
- [x] Equal sequence numbers can conceal different restored settings (completion pass)
  - A save is skipped only when a journal holds the whole hive page for page (`hive_log_is_main`); `test_fat32_hive_put_back_same_number`
- [x] The record of write order and backup deletion matches the code (completion pass): this section, Q176 and docs/kernel/registry.md name the hive-first repair and best-effort deletion
- [x] An unchanged save is skipped only when the newer journal holds the hive under its own number (reconciliation pass)
  - `hive_set_kept_twice` asks the newer journal only, `hive_log_is_main` also needs the journal's number; `test_fat32_hive_put_back_same_number` puts the hive back beside an older journal and beside a renumbered one

**Test checkpoint:** after every cut of a save, losing any one of the hive and its two journals still loads the last state or the one being made (`test_hive_one_page_saves`); the last sequence number is taken and ranked, and the next save refuses; a hive whose every slot is taken is held and never set aside; a load of an older state sets the older flag and a clean replay does not.

> **Test runner:** `scripts/debug/kernel/run-fs-tests.bat` and `scripts/debug/kernel/run-abi-tests.bat`; all PASS.
> **Notes:**
> - Both journals hold the whole hive; a save writes a full entry to a journal chosen by what each rebuilds by itself, flushes it, then writes the hive's changed pages, unless it repairs a hive that is not whole first (Q176, Q178).
> - The backup is written by no save; a load still reads one an earlier build left, and a save that writes tries to delete it unless it is unread or newer.
> - A load reports a rollback to an older state through `*older`, so RegistryRecovery names it.
> - A save writes about what it did before (the backup write is gone); its read and compare costs are section 10's.
> - The VFS share-slot race belongs to 05-storage-filesystems/TODO-04 section 22.
> **Verified:** 2026-12-21 | commit `27d025982` | 15/15 items | build OK | tests 98104 kernel PASS, CI parity 98135 PASS | boot matrix 52/53 legs PASS, `map:tcg-96M` fails its wallpaper decode for want of one 14 MiB run (03-memory-concurrency/TODO-03 section 3)
> **Accepted:** [M] A large image decode needs one run of frames and fails on a small machine -> XREF: 03-memory-concurrency/TODO-03 §3 (item: "Image decoding (`src/kernel/image.c`) and the accessibility tree's pool (`src/desktop/ui_access_tree.c`) take their large buffers from vmalloc" at line 437)
> **Quality reviewed:** 2026-12-21 | Astra, 8 passes (1 plan, 3 round, 2 performance, 1 completion, 1 reconciliation) | round chain stopped by the spiral detector, its findings filed in section 11; the journal choice redesigned once (Q178); performance ended at P3; the reconciliation's two P1s were regressions of the completion fix, fixed by `27d025982` with red-first tests and stamped by the gate's logged opt-out on the watcher's order | scope: kernel-code-quality

- [x] Commit: "registry: recovery keeps the newest whole state in every case its review found"

---


## 10. The Cost of Saving and Loading a Hive

**Release:** 1

> **Spawned-by:** section 9 (split)

Section 7's performance passes found these costs; section 9 keeps its recovery findings. Every change here keeps what recovery reads: a read is bounded only by a header whose checksum holds.

- [x] Healthy loads and unchanged saves eagerly read the entire backup
  - P2, performance pass at `12e26d08d`; `hive_set_read` reads the backup's first two pages only (`part`), and `hive_set_body` reads the rest when recovery lays it or a save is about to delete it
  - Saves only: a start still reads every copy whole, because `hive_load_best` keeps unreadable copies for the two-start policy (`hive_keep_unread`)
- [x] Each unchanged page is compared against the same main image three times
  - P3, same pass; `hive_compare` compares each page once into a map, and `hive_write_over` writes from that map
- [x] Every save reserves a full-image journal buffer before detecting a no-op
  - P3, same pass; `hive_save_once` allocates the journal only once the compare finds a change
- [x] Healthy operations read both installed journal payloads before deciding whether replay is needed
  - P3, performance pass at `43c62db7f`; a journal's pages are read when it is laid (`hive_set_next`, `hive_set_twin`), and a body whose first two pages changed since is a read that fails
- [x] The journal probe still reads each first disk block twice
  - P3, performance pass at `80687e3db`; `hive_read_bytes` keeps the probe's bytes and reads on from them
- [x] Shrinking a hive leaves its historical maximum read cost in place
  - P2, performance pass at `43c62db7f`; the hive is read to the end its header gives only when that header's checksum holds, and the file keeps its length and its room to grow
  - The attempt reverted in 977c4d261 trusted an unchecked length, lost the growth room and read the header twice; this one does none of those

- [x] A late read of a journal's or the backup's pages that fails refuses the save, and nothing is written
  - plan pass at `429db686e`; `test_fat32_hive_late_read_refuses`
- [x] An IXFS read writes the access time only as Linux's relatime does (`todo/answers.md` Q179), and a read of a hive file never (`vfs_read_quiet`), so an unchanged save writes nothing but a mark a cut save left out
- [x] IXFS files take SetFileTime and SetFileAttributes: `ixfs_file_ops` had no `set_times` or `set_attr`, so both failed on every file
- [x] IXFS stamps are Unix seconds (`ixfs_now`), as the VFS and NT read them; NT queries convert them with no 2026 epoch (`nt_file_vfs_time`), 0 for none
  - round 1 at `82a4c76ff`; relatime compared Unix times set by SetFileTime with uptime, and every query added a fixed epoch
- [x] IXFS set_attr keeps read-only as the write bits, refuses hidden and system until the v3 inode (`05-storage-filesystems/TODO-06 §2`), and leaves the write time
- [x] An IXFS inode change that fails to write is not seen by a stat: set_times, set_attr and the access time stage a copy
- [x] The probe is gone: a file's first page is read once, and its proved header bounds the rest
- [x] A copy whose first page read and then is shorter, gone or changed is unreadable, never "no file": the save is refused and the file kept
- [x] An earlier build's entry of some pages reads the hive past its proved length when it needs those pages (`hive_set_reach`)
- [x] Over the backup, such an entry counts as one that makes a hive without the hive file, so a save writes over the older journal
- [x] A journal holding a hive for a newer or larger system refuses the save rather than being written over
- [x] The journal's mark goes on after every read the save needs, so a read that fails has written nothing
- [x] Bytes past a hive's end in its last page do not make an unchanged save a write
- [x] A copy with a save number past the last one refuses the save, rather than numbering restart at one
- [x] A page of a hive an earlier build's entry needs that does not read refuses the save: `HIVE_READ_ALL` ignores no failed read (round 2 at `d120a8479`)
- [x] A copy whose length changed between a save's two reads of it is unreadable, even with its first page the same (`hive_set_body`, `hive_set_reach`)
- [x] An IXFS truncate stages the inode: a failed write leaves the bytes and the size a later change writes back
- [x] An IXFS read notes no time without a clock, never moves a time back, and a write time in the future is no change until the clock reaches it
- [x] FileBasicInformation checks every time first (0, -1 and -2 leave a time alone; one before 1970 or past 2106 is refused) and applies the attributes before the times
- [x] FileBasicInformation is one change on IXFS: `set_basic` stages the attributes and times in one inode write under one lock (round 3 at `e5a67614c`)
- [x] A growth of an inline IXFS file whose inode write fails stays inline and gives its new block back (`ixfs_promote_inline`, undone by `IXFS_CHANGE`)
- [x] An earlier build's entry reads its base only as far as its image (`HIVE_READ_ALL` to `image_len`), so a bad block in the room past it refuses nothing
- [x] A file that ends before the length it had when a hive read opened it is unread; a file's length is kept in 64 bits
- [x] A recovery read stops at the page its entry's image ends on, whatever lies past it (performance pass at `9bc5f3c0e`)
- [x] A hive read takes memory for the pages it reads, not for the file's room to grow (`REG_WORK_READ_PAGES`)
- [x] An unchanged save compares the newer journal with the hive once (`is_main`, `REG_WORK_LOG_COMPARE`); a save from a journal compares each page of the hive once
- [x] A complete journal of a whole number of four-page steps lays its hive without copying the base under it (the rest: an item of section 11); an IXFS truncate to the size a file has is no change, and moves no time
- [x] A save refuses before any write when the journal it would write over holds a hive for another system, older or newer (`hive_set_writable`, completion pass at `e83515958`)
- [x] An IXFS write whose inode was never submitted leaves the vnode as the disk has it and frees every block it gave the file; once submitted, nothing is undone (`ixfs_write_undo`, reconciliation pass)
- [x] The journal a save writes over is read on as `hive_set_body` reads any copy: a read failure, or a file that changed or was cut since its first page, refuses the save (`hive_set_writable`, reconciliation pass)
- [x] A block IXFS takes from the free pool has one owner (`ixfs_take_block` sets its refcount), so no stale count sends a new file's first write to copy-on-write
- [x] A rollback puts the freed state into the cached bitmap and superblock at once, so no later flush or eviction writes the allocation (`ixfs_write_undo`)
- [x] One rule says which files are another system's: a journal whose sum proves it but whose fields name a newer format or a larger hive reads as unread (`hive_log_for_other`), so no save writes over it (Q180 redesign)
- [x] A save has its save number and its journal room before it writes the installed mark, so a refused save writes nothing
- [x] Every write, mark or delete of a hive file goes through one rule (`hive_set_writable`); `hive_check` reads a larger hive as another system's first; `test_hive_writes_one_rule` covers each case (Q180)
- [x] FileBasicInformation on FAT32 sets attributes and times in one entry write under one lock, and fails with the entry restored when the device refuses it (`fat32_set_basic`)
- [x] The reader judges a journal whose own header is damaged (`hive_set_damaged`): ours is written over, foreign or changed refuses, anything else is renamed aside
- [x] A start holds the hive when a journal read whole holds another system's hive, whatever its own header says (`hive_not_ours`)
- [x] A save destroys only files it proved its own: a journal that proves nothing is renamed aside before the first write, a backup stays where it is
- [x] One file of the hive another system's, at any header, holds the whole hive: every save refuses, changed or not, and a start holds it (`hive_not_ours`)
- [x] A read that goes wrong once costs no state: outside the three layouts Q182 names, a save first makes the new one durable in a file of its own (`hive_write_new`, Q182)
  - Redesign: replaces the per-case second reads; `test_hive_save_loses_nothing` cuts a save at every write with sound reads, and makes each read of it wrong in turn, over fourteen layouts; a wrong read meets a cut at every 16th write in nine of them and every 5th in the other five, in turn
- [x] The backup a legacy partial entry rests on stays where recovery looks until a save is done
- [x] A start or unchanged save checks every journal it would mark before marking any, and a held hive marks none; a start reports a foreign journal as held
- [x] FileBasicInformation checks ChangeTime with the other times before it changes anything
- [x] Completion after the rebase: a save from `X.new` first reads each journal with a higher number again; one that keeps reading differently refuses the save (`test_fat32_hive_newer_journal_read_wrong`)
- [x] Completion after the rebase: a start tries both newer pending journals before an older `X.new` (`HV_CUT_THRICE`)
- [x] Reconciliation: a save from `X.new` also reads the hive and the backup again when a newer journal holds only some pages (`HV_ENTRY_OWN`, `HV_ENTRY_BAK_OWN`)
- [x] Reconciliation: a journal whose number no save writes holds back no `X.new`, and a refused save has renamed nothing (`test_hive_own_file_beside_odd_journals`)

- [x] Performance pass at `09ce25071`: a FAT sector in the cache is not read again for each cluster a file takes (`FAT32: confirmed reads ask twice`)
- [x] Performance pass at `09ce25071`: a folder's whole cluster is read twice in two requests, not in 4 KiB pieces (same test)
- [x] Completion at `885732c3f`: a journal whose mark reads as a hive's, one byte changed, still holds the hive for the newer system it was written by
- [x] Completion at `885732c3f`: a journal claiming no pages is unread, and holds the hive, while its second page does not read (`test_hive_writes_one_rule`)
- [x] Completion at `c64131f65`: a copy that opened and then went away is unreadable, not a file that was never there
- [x] Completion at `c64131f65`: a save that makes `X.new` first marks the journals after it, so one that cannot make it has changed no file (`test_hive_refused_save_changes_nothing`)
- [x] Completion at `c64131f65`: no read of a hive file notes its access time, so a refused save has written nothing at all (same test)
- [x] Reconciliation at `df81762b4`: the name a damaged file is kept under is found free before anything is written (same test)
- [x] Reconciliation at `df81762b4`: a copy that opened once is there whatever its next read fails for, want of memory included (same test)

**Test checkpoint:** a work count in `test_ixfs.c` shows that an unchanged save reads the hive, the first two pages of each journal and of the backup (the second says whose hive a journal holds, Q180), and the newer journal whole, and writes nothing; that a one-page change compares each page once and reads the hive, the first two pages of each journal and of the backup, then both journals whole (the older is the one it writes over, checked first) and the backup whole; and that a hive that shrank is read only as far as it is in use. The recovery tests of sections 7 and 9 still pass.

- [x] Completion at `6fb5c9edd`: a journal's mark, outside its sum, hides a state later than the hive's only when two reads agree (`HV_NEW_TORN`, `hive_set_done`)
- [x] Completion at `6fb5c9edd`: a journal with a number no save writes neither says a save was finished nor stands before one that is (`hive_log_order`)
- [x] Completion at `6fb5c9edd`: Q182 and this section say which cuts are made with sound reads and which with wrong ones; `registry.md` says when a save writes at once
- [x] Completion at `90769d9f3`: a hive whose header proves nothing is written over only when it reads so twice (`Hive: a newer system's hive read wrong is kept`)
- [x] Completion at `90769d9f3`: one wrong byte of a journal's mark changes no choice of state (`Hive: a mark read wrong picks the same state`)
- [x] Completion at `90769d9f3`: a backup whose header says it holds nothing stops no save (`Hive: saves beside an empty backup`)
- [x] Completion at `90769d9f3`: Q182 names the third direct write, the first save of a hive none of whose files is there
- [x] Completion at `186abe9f1`: a journal of another system under the hive's own name holds the hive (`Hive: a newer system's hive read wrong is kept`)
- [x] Completion at `186abe9f1`: a journal's mark is decided by its own bytes, at a start and at a save, and no longer by a second read (`hive_log_marked`)
  - Redesign: replaces the second read and its two gaps (a start replayed a finished journal; a changed length was not seen). Three bytes of four decide, so one wrong byte, on the disk or in a read, changes nothing
- [x] Completion at `186abe9f1`: Q182 and the registry page say that no other copy may have a higher number for a direct write
- [x] Completion at `912083d52`: every hive file is read by one reader, which answers only with what two reads in a row gave alike (`hive_read_bytes`)
  - Redesign: replaces the separate second reads of a rejected journal, a backup, the hive and the file a save made, so no file or order can be left out
  - Fault model: one wrong read of any sector, valid or not. It holds for the folder's sectors and for sectors a write reads first, too. Outside it: two reads wrong in the same way, and two or more wrong bytes inside a mark whose sector is else sound
- [x] Completion at `912083d52`: a start keeps the last save when the newest journal reads wrong once (`Hive: a journal read wrong at a start loads the last save`)
- [x] Completion at `912083d52`: a newer system's hive under a journal that claims no page, or behind an older sector, holds the hive (`Hive: a newer system's hive read wrong is kept`)
- [x] Completion at `889c168eb`: a mark is written with its whole page, so no sector of a journal is read back for it (`FAT32: the mark of a hive journal keeps its journal`)
- [x] Completion at `889c168eb`: a name is absent only when a folder read twice alike lacks it (`FAT32: a hive file hidden by one wrong read`)
- [x] Completion at `889c168eb`: this section and the registry page say that a read that differs once is read again, and only a file that keeps differing holds the hive
- [x] A folder that was not read for want of memory blames no hive file (`HIVE_NO_MEMORY`; `a start short of memory blames no file`)
- [x] `no save loses the last state` fits the suite's time limit: every write cut with sound reads, and every read wrong with a rotating part of the cuts; the run names its slowest suites
- [x] Completion at `584c17ced`: a hive's length read wrong once hides no newer hive; FAT32 confirms every folder read (`FAT32: a hive length read wrong once`)
- [x] Completion at `584c17ced`: a folder sector read wrong once costs no neighbour its entry (`FAT32: a wrong read spares the neighbours`)
- [x] Completion at `584c17ced`: Q182 and the test's comment say how the cuts rotate, and with the registry page when a differing read refuses a save
- [x] Completion at `8f2ba1722`: a failed FAT32 write is judged by two reads that agree (`FAT32: one wrong read judges no failed write`)
- [x] Completion at `8f2ba1722`: one wrong read of an IXFS block, superblock, table or journal ends no writing; it is read again (`IXFS: one wrong read is no damage`)
- [x] Completion at `8f2ba1722`: the note of unread files answers only with what two reads gave alike (`FAT32: one wrong read of the note renames no hive`)
- [x] Completion at `8f2ba1722`: the registry page says what proves a file missing
- [x] Completion at `94999b0ef`: an older checksum table read once does not make an IXFS volume read-only; the table is read again (`IXFS: one wrong read is no damage`)
- [x] Completion at `94999b0ef`: the scans for free and lost clusters, and a comparison of the two FATs that finds a difference, use sectors that two reads agree on (`FAT32: an older FAT sector changes no count`)
- [x] Completion at `94999b0ef`: this section says how often a wrong read meets a cut, as Q182 does
- [x] Combined basic-information updates still commit partially
  - P2, round pass at `e5a67614c`. Closed: `set_basic`, one inode write under one lock
- [x] Failed growing truncate publishes inline promotion
  - P2, round pass at `e5a67614c`. Closed: the promotion is staged and its block given back (`ixfs_promote_inline`, undone by `IXFS_CHANGE`)
- [x] Legacy replay refuses valid recovery because an unused tail block fails
  - P2, round pass at `e5a67614c`. Closed: the replay reads to the entry's own length (`hive_set_reach`)
- [x] An early EOF after reopening defeats the new length checks
  - P2, round pass at `e5a67614c`. Closed: a file that ends before the length it opened with is unreadable (`hive_read_once`)
- [x] Distinct large IXFS file lengths compare equal
  - P2, round pass at `e5a67614c`. Closed: `hive_image_t` keeps the size in 64 bits
- [x] Commit: "registry: a save and a load do only the work their change needs"

> **Test runner:** `scripts/debug/kernel/run-fs-tests.bat` and `scripts/debug/kernel/run-abi-tests.bat`; all PASS.
> **Notes:**
> - A save with nothing new writes nothing but a mark a cut save left out; one with a change writes a whole journal entry and the changed pages (Q176, Q180).
> - A save writes nothing until every read it needs has passed, and a file seen once is never absent; nothing is decided from bytes two reads did not give alike (Q182).
> - FAT32 uses a FAT or folder sector only when two reads agree; IXFS reads a table block again when a checksum fails.
> - The registry page `docs/kernel/registry.md` says what each file of a hive is for and when a save is refused.
> - Another program writing the files during a save is section 11's; the costs and old formats left are section 12's.
> **Verified:** 2026-12-24 | commit `07179e668` | 97/97 items | build OK | tests 118740 kernel PASS, CI parity 118711 PASS | boot matrix 52/53 legs PASS, `map:tcg-96M` fails its wallpaper decode for want of one 14 MiB run (03-memory-concurrency/TODO-03 section 3)
> **Accepted:** [M] A large image decode needs one run of frames and fails on a small machine -> XREF: 03-memory-concurrency/TODO-03 §3 (item: "Image decoding (`src/kernel/image.c`) and the accessibility tree's pool (`src/desktop/ui_access_tree.c`) take their large buffers from vmalloc" at line 441)
> **Fallback review:** gemini-4-neon-high read the completion on `f4f945315`: the provider refused it by its content rules; every later completion is Astra's.
> **Fallback review:** gemini-4-neon-high read the reconciliation on `8a0785ed1`: the provider refused it by its content rules; every later reconciliation is Astra's.
> **Quality reviewed:** 2026-12-24 | Astra, 32 passes with a verdict (1 plan, 3 round, 4 performance, 12 completion, 12 reconciliation; two of them the fallback's) | round chain stopped by the spiral detector; the last reconciliation (`07179e668`) and performance pass (`862df07b8`) ended at P3 | 1 P3 not filed: a save that deletes an old backup sums its header twice | scope: kernel-code-quality

---

## 11. Review follow-up 2: Two Alternating Registry Journals

**Release:** 1

> **Spawned-by:** section 9 (review)

> **User impact:** A successful retry can leave the main hive as the only copy, and the other findings below, stay in the shipped code until this section lands.

Section 9 (Review follow-up: Two Alternating Registry Journals) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] A successful retry can leave the main hive as the only copy: a save is skipped only while a journal is the hive page for page (`hive_set_kept_twice`)
  - P1, round pass at `b08024412`, `src/kernel/registry_hive_files.c:1019-1024`
  - Recommendation: Require a verified, durable, independently replayable journal matching main before accepting the unchanged-image fast path. Repair a missing or incomplete journal first. Extend the FAT32 test to retry R unchanged and then remove main.
- [x] A partial journal matching main's sequence can cause the next save to overwrite the only usable journal: only a journal compared with the hive counts (`hive_set_twin`)
  - P1, round pass at `b08024412`, `src/kernel/registry_hive_files.c:915-922`
  - Recommendation: Verify that a matching journal independently reconstructs the main image before protecting it. When it cannot, preserve the last usable journal and complete redundancy before reusing that journal. Exercise successive failed saves with different settings and loss of each file.
- [ ] Another writer between a save's read of the hive and its write of it: the hive's files are held, denying other writers and deletion, for the length of a save
  - P1, section 10 round 1 at `82a4c76ff`; `hive_write_over` skips pages read as unchanged, and `hive_open` shares write and delete as every VFS open does
  - Recommendation: Hold the files through retained VFS handles (as Windows holds hive files open exclusively), and test a second writer between compare and write.
  - The same holds for the journal a save writes over: `hive_set_writable` checks it, and a writer replacing or creating it after the check is refused only once the files are held (section 10 reconciliation at `552e3afa5`)
  - Drafts of 2026-12-24, unreviewed and never on main, are kept on the build PC in `.claude/state/`: `draft-2026-12-24-hive-holds.patch` and `draft-2026-12-24-hive-holds-s8.patch` (both on `160c05383`), and the file claims under them, `draft-2026-12-24-todo35-s8-s11.patch` (on `342ca7a88`)
- [x] A legacy partial entry pending over main can lose the last save if the other journal is rewritten and main is then lost: `hive_write_new`, layout `HV_ENTRY_PENDING`
  - P1, section 10 round 2 at `d120a8479`; `hive_set_alone` returns once the newer entry makes a hive with main, and the save reuses the journal that also held the last save; the same materialize step as the item below closes it
- [x] The registry reads its hive files without noting their access time (`vfs_read_quiet`, as Linux's O_NOATIME; built in section 10), so an unchanged save writes nothing on any day but a mark a cut save left out
  - P2, section 10 round 2 at `d120a8479`; a read of a file whose access time is a day old writes its inode, and `hive_settle` flushes it
- [ ] A complete journal is laid over nothing: today one whose page count is not a multiple of four has the main hive copied under it first, and every page of it is then written over
  - P3, section 10 completion at `258c3c8d9`, `src/kernel/registry_hive_files.c:1147`; `hive_pages_for` rounds up, so `page_count < img->pages` also holds for a journal that is whole
- [x] Rewriting damaged main first destroys the base of a legacy partial journal: no save writes main first; `hive_write_new`, layout `HV_ENTRY_MAIN_BAD`
  - P1, round pass at `b08024412`, `src/kernel/registry_hive_files.c:955-964`
  - Recommendation: Before replacing a main file used by a legacy partial entry, materialize the recovered state as an independent durable image while its existing recovery sources remain intact. Add an upgrade regression with a sparse journal, a damaged main, a missing backup and a cut before main's header.

---

## 12. Review follow-up: The Cost of Saving and Loading a Hive

**Release:** 1

> **Spawned-by:** section 10 (review)

> **User impact:** The newest partial journal can lose an unsupported hive, and the other findings below, stay in the shipped code until this section lands.

Section 10 (The Cost of Saving and Loading a Hive) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [ ] The newest partial journal can lose an unsupported hive
  - P1, round pass at `e5a67614c`, `src/kernel/registry_hive_files.c:1131-1133`
  - Recommendation: Validate the embedded header of a partial journal before declaring it replaceable, even without a usable backup. Test an installed newest partial entry beside restored main and an older complete journal.
  - Since `hive_set_writable` (section 10), any journal a save writes over has its hive's header read first; this item owes the test of this layout
- [ ] Required late read failures bypass the two-start recovery policy
  - A base page an earlier build's entry needs that fails at a start is not in the two-start note
  - P2, round pass at `e5a67614c`; `hive_keep_unread` runs before `hive_set_reach` finds the page. Section 11's materialize step is a save's and does not close it: a held start never saves
- [ ] The first cluster taken from a FAT sector the cache does not hold reads that sector twice, not four times (`fat32_alloc_cluster`)
  - P3, performance pass of section 10 at `885732c3f`
- [ ] A version 1 or 2 IXFS volume, which has no checksum for its inode table, uses a table block only when two reads agree (`ixfs_checksum_meets`)
  - P2, reconciliation of section 10 at `df81762b4`; such a volume mounts read-only, and one stale inode sector makes its hive look empty for a boot
- [ ] Tests fail when a save skips its check of a second journal, or the read back of its own file
  - `hive_save_once` with the result of `hive_set_twin` ignored, and `hive_write_new` with the comparison of what it read back left out: each passed the whole FS suite on 2026-12-25.
  - Done when each of the two faults, put in alone, fails a test for that reason.

---

## OS Comparison

| ⭐  | Feature                              | 🪟 Win11             | 🐧 Linux                 | 🚀 Impossible OS                        |
| --- | ------------------------------------ | -------------------- | ------------------------ | --------------------------------------- |
| 💎  | Registry/config store SMP-safe       | ✅ CM lock hierarchy | ✅ per-subsystem locking | ✅ one lock over the tree (TODO-14 §14) |
| 💎  | Settings survive a restart           | ✅ lazy writer       | ✅ files under `/etc`    | ✅ §1 saved in 5 s and at shutdown      |
| 💎  | Hive journal with dual-log recovery  | ✅ `.LOG1`/`.LOG2`   | ⚠️ no direct analogue    | ✅ §9 two whole-hive journals           |
| 💎  | Working-set / commit limits enforced | ✅ enforced          | ✅ cgroups + rlimits     | ⚠️ §3 stored and returned, not enforced |
| 💎  | ELF unwind data registered           | ⚠️ PE-only by design | ✅ `.eh_frame_hdr`       | ⬜ §4 PE has `.pdata`, ELF has nothing  |
| ⭐  | Fault-recoverable usercopy contract  | ✅ SEH probe         | ✅ `copy_from_user`      | ✅ §5 shipped; callers not yet using it |

## Unit Tests

- [ ] Registry SMP: concurrent mutation from two CPUs leaves a consistent tree; lock order asserted against VFS and object-manager locks.
- [ ] Hive journal: commit-marker recovery picks the higher sequence number; a torn write is rejected; crash-while-clearing keeps prior good state.
- [ ] Quota: a working-set breach returns the documented status; job memory fields are nonzero and match the ledger; inheritance shares the user block.
- [ ] Unwind: an ELF frame resolves its FDE via `.eh_frame_hdr`; module identity reports a build-ID distinct from name.
- [ ] Usercopy: every §5 path returns the documented error for an unmapped buffer and never bugchecks.
- [ ] Pure helpers only -- no live boot infrastructure per [docs/infrastructure/test-policy.md](../../docs/infrastructure/test-policy.md).

## Verification

- [ ] `bash scripts/test.sh` green with the new suites registered in their existing categories.
- [ ] `bash scripts/test-smoke.sh` reports `SMOKE TEST PASSED` -- §1 touches boot-path registry wiring, so this is required, not advisory.
- [ ] `python3 scripts/overnight/stranded_deferrals.py --gate` exits 0 once every source item is re-pointed or dispositioned.
- [ ] Every source `[/]` item carries a reciprocal XREF to its item here, and none was flipped in place.
- [ ] Bare metal: boot with hive load wired, confirm the registry survives a power cut mid-write.

## History

**2026-07-27 -- filed from the stranded-deferral triage.** `stranded_deferrals.py` found 48 cross-TODO `[/]` items whose XREF owner had shipped both stamps, across 15 source files of which 14 were fully DONE -- so the sequencer's section oracle, which classifies on the Implementation Order row plus section stamps and never on checklist items, would never have revisited any of them. All 48 were triaged at file:line: **39 reopen** (38 distinct; the `RegSaveKey`/`RegRestoreKey` bodies were recorded from both TODO-14 and TODO-15), **8 park** with a verified-absent second blocker, **1 done**. Item text proved stale in both directions -- several items read "BLOCKED: X unimplemented" where X had long since shipped (`eif_decompress_segment`, the fault-recoverable usercopy), and the registry cluster's "needs C:" blocker was disproved by the boot order itself. The genuinely new finding was the unlocked registry tree, which is why §1 leads with SMP synchronization rather than the durability work that motivated the section.
