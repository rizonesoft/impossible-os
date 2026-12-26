# Operator Answers

> Decisions made for the overnight runner. Each Q carries a stable id. Since 2026-11-07 the run decides for itself and records `A: (run decision, YYYY-MM-DD) <choice>. Reversal: <cost>.`, and it keeps going; only the halt class waits (unrecoverable data loss, credentials, money, shared infrastructure, a calculation that looks wrong). To veto a run decision or answer a waiting question, write `A: (operator, YYYY-MM-DD) <decision>`: an operator answer always wins, and the heal probe picks it up on the next pass.

## Q1 (TODO-16 §8): WNF_STATE_NAME compat level -- ABI-defining, cannot change post-ship

The Native WNF syscall surface (`NtCreateWnfStateName` / `NtQueryWnfStateData` /
`NtUpdateWnfStateData` / `NtSubscribeWnfStateChange` / ...) must commit a
`WNF_STATE_NAME` wire encoding before the handlers ship. Two options:

- **(a) Byte-compatible:** the real Windows 64-bit encoded/XOR-obfuscated
  `WNF_STATE_NAME` scheme, so genuine Windows WNF constants (e.g.
  `WNF_SHEL_DESKTOP_APPLICATION_STARTED`) round-trip unchanged. Maximizes Win32
  binary compatibility (North Star), but pins us to Microsoft's undocumented
  obfuscation constants.
- **(b) Syscall-arg-shape only:** KNF maps opaque 64-bit names to internal OB
  paths (`\Notifications\<category>\<name>`). Simpler, fully ours, but a Windows
  binary passing a real `WNF_STATE_NAME` constant would not resolve.

This is ABI-defining and cannot change once a handler ships. Blocking TODO-16 §8.

A: (operator, 2026-11-07) (a) byte-compatible Windows encoded names. This cannot change once a handler ships, so it keeps compatibility open.

## Q2 (TODO-21 §15/§18): PROCESS_OBJECT terminal-state ownership under slot reuse

POSIX reaping (§15) needs a process to stay observable after exit until reaped,
but `PROCESS_OBJECT` (`include/kernel/ob/ob_process.h:17`) holds a raw
`struct task *` into the static `tasks[]` array. Once TODO-06 §357 adds
slot-reuse-after-drain, an old NT process handle could observe a DIFFERENT
process in the reused slot (an NT handle can outlive the POSIX reaper). Where
does terminal state (exit_status + signaled bit) live so it survives reuse?

- **(a) Task tombstone:** pin a non-reusable slot/tombstone carrying terminal
  state until every process handle closes; slot returns to the free pool only
  then. Least code change to the reaping design; costs one slot per
  handle-referenced zombie (bounded by open handles).
- **(b) Move terminal state into the refcounted `PROCESS_OBJECT`:** exit_status
  + signaled bit live on the OB object (refcounted by handles), the `tasks[]`
  slot frees immediately at reap. Cleaner NT-handle lifetime, but decouples
  process identity from the task slot (larger change to `wait_is_ready`,
  `NtWaitForSingleObject`, `NtQueryInformationProcess`).
- **(c) Generation-stable task id:** pair (slot, generation) everywhere a
  `struct task *`/pid is cached; a stale handle detects a generation mismatch.
  Composes with TODO-06 §357 monotonic PID but touches every task lookup.

Blocks TODO-21 §15 (and §18). Depends on TODO-06 §357 slot-reuse landing first.

A: (operator, 2026-11-07) (a) task tombstone: pin the slot with its terminal state until every process handle closes.

## Q3 (TODO-33 §3): Higher-half kernel jump vs user-frame relocation -- sequencing

`codex-design-review` returned **NO-SHIP** on §3 (Linker VMA/LMA split + higher-half
jump). The blocker is a physical collision the pinned plan did not resolve. The
kernel image is 6.99 MiB (`__kernel_start` 0x100000 .. `__kernel_end` 0x7fe000).
Moving the LMA to `MM_KERNEL_PHYS_BASE` 0x200000 (forced 2 MiB alignment for a
PS=1 PDE) puts the physical image at [0x200000, 0x8fe000), which OVERLAPS
`USER_PT_WINDOW` [0x800000, 0xa00000]. User processes still identity-map user VMA
0x800000 -> phys 0x800000 and exec writes the launcher ELF + stack there directly,
so §3 would overwrite the kernel `.bss` tail + PMM bitmap; the smoke test reaches
`cmd.exe`, so gating userspace also fails §3's ship checkpoint. A 6.99 MiB image
does not fit 2 MiB-aligned below 0x800000 (only 6 MiB is free there). This is a
circular dependency: §3 (jump) is blocked on user frames not aliasing the kernel
image, but user-frame relocation lives in §6/§7 which build ON the high kernel.

- **(a) Relocate user frames first:** pull §6's "user low private" (unique physical
  pages per process, user VMA no longer identity-mapped to 0x800000) AHEAD of §3, so the launcher/user pages never touch phys 0x200000-0x8fe000. Breaks the cycle cleanly and is on the roadmap anyway, but re-sequences §6 before §3 and is a substantial change to the exec/user-mapping model (today all user pages share identity frames -- CLAUDE.md, `vmm_create_user_pml4`, `USER_PT_WINDOW`).
- **(b) Re-base the kernel physically above the user window:** set
  `MM_KERNEL_PHYS_BASE` (memmap.h SSOT) to >= `USER_PT_WINDOW_END` (0xa00000) so the image never overlaps. Minimal §3-local change and endorsed by the design review ("select a kernel physical range wholly outside USER_PT_WINDOW"), but edits a pinned SSOT constant with a documented rationale (lowest 2 MiB base above the AP envelope, max low RAM) and derives `MM_KERNEL_IMAGE_BASE` off it; §7 could move it back once the ceiling/user base is retired.
- **(c) Shrink the image below 6 MiB** so it fits [0x200000, 0x800000): not viable --
  the kernel is 6.99 MiB and growing; this is the exact pressure the relocation
  exists to relieve.

Blocks TODO-33 §3-§8 (and, transitively via the un-retired ceiling, the whole
kernel-code queue: TODO-22 §23-§25, TODO-23 §2-§16, and every later kernel TODO
that adds `.text`). Non-kernel/userland work is unaffected and continues.

A: (operator, 2026-11-07) (b) re-base `MM_KERNEL_PHYS_BASE` at or above `USER_PT_WINDOW_END` (0xA00000), keeping s3 one atomic flip. s7 may move it back once the ceiling is retired.

## Q4 (TODO-11 §16/§17/§19/§21/§23): may the run change the TEB layout, PEB layout and ring-3 entry frame?

`02-kernel-core/TODO-11` §16-§27 were deferred together on 2026-06-28 (`19672b49a`) as "operator-reserved", but the run applied that label itself, and each stamp's XREF pointed at its own section, so nothing could ever clear them and the oracle read the file as DONE. On 2026-11-07 the eight sections with no ABI question were reopened: §11, §18, §20, §22, §24, §25, §26 and §27. These five stay parked because they change what ring-3 sees:

- **§16 and §23:** move the TEB to a new VA band with two pages per thread. Today `TlsSlots` at 0x1480 falls outside the mapped page. The band itself needs a design change: a VA in 1-2 GiB lands in the kernel PD shared by every process.
- **§19:** fork's child TEB depends on §16.
- **§17:** move PEB version fields and others to true x64 offsets (0x118, 0x120). Native code using the current struct must rebuild; a real Win64 ntdll cannot read them today.
- **§21:** add a Win64 startup frame for PE32+ and define one for EIF.

Recommended: let the run do all five through the normal section pipeline, because the current layouts are defects, nothing outside this repo depends on them, and every section still gets a design review. Blocks these five sections only.

A: (operator, 2026-11-07) yes, all five sections (s16, s17, s19, s21, s23) through the normal section pipeline, each with its design review.

## Q5 (TODO-18 §2-§10): how does the kimage registry replace `exec_register_module`?

`02-kernel-core/TODO-18` s2 needs this before any registry code, and s3-s10 hang off s2. These stamps had no `awaiting-answer`, so this never reached the operator list. `s_modules[64]` in `src/kernel/exec.c` is the live registry, and the fatal Phase-1 self-registration (`boot_interrupts.c`) and the shipped crash-dump path (`TODO-27` s3) depend on it. Expensive to reverse.

Five answers are needed. The recommendations are from reading the code, not from a design review, and that review still runs when s2 starts.

- **Strategy: A or B?** A makes kimage the backing store and `exec_register_module` delegates to it. B makes kimage a superset and rewires every consumer. Recommended: A, because the fatal boot path and crash path keep working through the migration.
- **Extract a T17 LDR-list API from `exec.c` first?** Recommended: yes.
- **Per-process registry: a new `struct task` field, or PEB `Ldr` only?** Recommended: the `struct task` field, because ring 3 can write the PEB.
- **Does `kimage_init()` absorb the Phase-1 self-registration?** Recommended: not at first; move it once A has landed.
- **Add `SUBSYS_KIMAGE`?** Recommended: yes.

Blocks TODO-18 s2-s10 only.

A: (operator, 2026-11-07) strategy A: kimage is the backing store and `exec_register_module` delegates to it. Extract the LDR-list API from `exec.c` first. Per-process registry in a `struct task` field. `kimage_init()` does not absorb the Phase-1 self-registration at first; move it once A has landed. Add `SUBSYS_KIMAGE`.

## Q6 (TODO-20 §7, TODO-17 §13): what does an EIF import call actually compile to?

`specs/eif-format.md` rule 5 requires a callable stub for a skipped optional import, but `eif_dispatch_entry_t` is data-only (`{syscall_id, available}`), and nothing in user code reads the table at 0x8F0000. `TODO-20` §7 and `TODO-17` §13 each waited on the other for this, so nobody owned it, and `elf2eif` cannot produce a runnable image until it is settled.

- **A: keep the table data-only.** `elf2eif` emits thunks that check `available`, then return `STATUS_NOT_IMPLEMENTED` or issue `SYSCALL`. Rule 5 is rewritten; no layout change.
- **B: callable slots.** The entry layout changes and the kernel maps a read-only stub page into every process.

Recommended: A, because the on-disk format stays as it is, the kernel gains no user-executable page, and §9 can make the table read-only without touching the layout. This comes from reading the code, not a design review, and that review still runs when §7 starts. Blocks TODO-20 §7 and the import half of TODO-17 §13.

A: (operator, 2026-11-07) A: keep the table data-only; `elf2eif` emits thunks, and spec rule 5 is rewritten.

## Q7 (TODO-20 §11, TODO-19 §4, TODO-17 §17): may the run change the EIF signature block?

The spec'd block (`algo`, `sig_size`, `signature`) has no signer key, and CI anchors store only a key hash, so a verifier has nothing to run Ed25519 against. The proposal adds `pubkey[32]` and a key-id and bumps `EIF_VERSION`, with old images gated by version. No signed EIF exists yet, so nothing needs migrating, but this is a security-sensitive on-disk format, and until `eifsign`, the verifier and a compiled anchor exist it cannot be tested end to end.

Recommended: approve the amendment, landing it with the `TODO-17` §17 verifier rather than ahead of it, so the format and its first end-to-end test ship together. Blocks TODO-20 §11, TODO-19 §4 and §5 and the sections parked behind them.

A: (operator, 2026-11-07) approved: add `pubkey[32]` and a key id and bump `EIF_VERSION`, landing with the `TODO-17` s17 verifier rather than ahead of it.

## Q8 (TODO-21 §6/§7, TODO-06 §4): what is the authority for process capabilities?

`TODO-21` §6 specifies a per-process `capabilities` bitmask, but the shipped privilege check is the NT token (`SeSinglePrivilegeCheck`, `src/kernel/security/privileges.c`). A bitmask beside it is a second privilege authority, and a security model is expensive to reverse. `TODO-06` §4 also needs a `CAP_SCHED_RT` from this same model.

- **A: token only, with capability names as aliases for token LUIDs.** There is one authority, and impersonation keeps working. Drop-only needs a token that can lose privileges for good.
- **B: a denial-only ceiling ANDed with the token check.** The bitmask can only remove rights, which gives the drop-only `NtDropCapability` of §7 directly. There are two things to keep consistent, and the composition has to be defined per gate.

Recommended: B, because §7's drop-only rule and `child subset of parent` invariant are what the section exists to provide, and a ceiling cannot grant anything the token denies. This comes from reading the 2026-07-11 design review and the code, not a fresh review. Whichever is chosen, the mask needs atomic updates, an explicit child ceiling before ring-3 publication, and `CAP_SET_TIME` must also cover `KeSetSystemTimeEx`. Blocks `TODO-21` §6 and §7.

A: (operator, 2026-11-07) B: a denial-only ceiling ANDed with the token check, with the conditions the question lists: atomic mask updates, an explicit child ceiling before ring-3 publication, and `CAP_SET_TIME` also covering `KeSetSystemTimeEx`.

## Q9 (TODO-24 §6/§8/§9): how do syscalls with more than 6 arguments reach the kernel?

The ALPC ABI needs 8-11 arguments, but `SSDT_HANDLER` and `zw_dispatch` carry 6 words (`ssdt.h:30-31`). The aliases, full-width connect and accept, `ConnectPortEx`, `NtAlpcQueryInformationMessage` and the attribute-carrying send all wait on this, and it changes a kernel ABI.

- **A: widen the transport.** Handlers take more words, read from the user stack as Windows x64 callers already pass them. This needs `TODO-12` §3's stack-argument read and touches the handler signature.
- **B: a validated argument pack by pointer.** The 6-word handler stays, and only the wide syscalls take a pointer to a probed struct. Nothing else changes, but these syscalls no longer match the Windows calling shape.

Recommended: A, because Win32 is the native surface and `TODO-12` §3 already has to read stack arguments. This comes from reading the code, not a design review.

A: (operator, 2026-11-07) A: widen the transport; handlers read the extra words from the user stack as Windows x64 callers pass them.

## Q10 (TODO-04 §10): where does the log-integrity verifier key live?

The design review found that keeping the key under `HKLM` proves nothing: an attacker who can rewrite the log can rewrite the key and every HMAC too. The section needs an anchor outside the mutable log domain, and this is a security-architecture choice no item in the tree makes.

- **A: TPM-sealed.** Strongest, and it ships (`01-boot-platform/TODO-13`), but machines without a TPM get no integrity chain.
- **B: protected UEFI NVRAM.** Works without a TPM, but anything that can write the variable can replace the key.

Recommended: A, with a logged warning and integrity disabled where no TPM exists, matching the item's WARN+disable wording. This comes from reading the TODO and the review note, not a new design review. Blocks TODO-04 §10.

A: (operator, 2026-11-07) A: TPM-sealed, with a logged warning and integrity disabled where no TPM exists.

## Q11 (TODO-04 §11): may the run define the ETW event-metadata wire ABI?

Today's scalar per-session masks cannot hold two providers with different policies, and events carry no provider or keyword. The recorded fix is a versioned metadata record, a per-session provider table, broadcast routing and two-phase registration. It extends the §7 syscall surface, which CLAUDE.md reserves as an ABI change. Nothing in the tree consumes the current shape outside the kernel's own tests, as far as the item text records; that was not re-checked here.

Recommended: approve it, keeping the existing channel call as the legacy path the item already describes. Blocks TODO-04 §11 and the section behind it (line 428's stamp).

A: (operator, 2026-11-07) approved, keeping the existing channel call as the legacy path.

## Q12 (TODO-13 §15/§10): what may set the sticky recovery trigger and reset a trusted baseline?

Nothing in the tree sets `recovery_trigger`: `boot_sticky.c` reads and clears it, `boot_audit.c` preserves or clears it, and user-mode writes are denied. The enrollment gate refuses at `sticky-trigger-clear` (`tpm_enroll_gate.c:158`), so no baseline can be enrolled end to end. A trusted baseline reset needs the same authority.

- **A: physical presence.** A key choice at a boot console, built on `boot_confirm_wait_keys()`. No new key material, but a machine with no console has no path.
- **B: signed authorization.** The TODO-13 §23 headless authority also admits the trigger. Works headless, but only after an integrator provisions a key.
- **A plus B.** Both paths, with both gates to review.

Recommended: A first, because it needs no provisioning and matches the local-confirmation wording in §10; B can follow. This comes from reading the code and TODO text, not a design review. Blocks the producer, the one-shot consume and the baseline reset; the rest of §15 and §10 is open.

A: (operator, 2026-11-07) A first: physical presence at a boot console. Signed authorization may follow as separate work.

## Q13 (TODO-13 §9): how does user mode read attestation evidence, and who may?

The report exports to `X:\Diag\attestation.json` today, with no query API. This is new ABI plus an access-control choice.

- **A: an `NtQuerySystemInformation` class** restricted to administrators.
- **B: a new dedicated syscall.**

Recommended: A, since it adds no SSDT entry. I did not check how the existing classes gate access. Blocks one item in §9.

A: (operator, 2026-11-07) A: an `NtQuerySystemInformation` class restricted to administrators. The section must confirm how existing classes gate access.

Shipped 2026-11-11: `SystemAttestationReportInformation` (0x1004). Existing classes gate on a privilege (`SeSinglePrivilegeCheck`, e.g. SeSystemProfilePrivilege); none means "administrator", so the class checks BUILTIN\Administrators membership instead (`SeSubjectIsMemberOf`: enabled, not deny-only, so a filtered UAC token is refused). Reversal cost: one gate call in `nt_query_attestation_information`.

## Q14 (TODO-13 §9/§13): which remote-attestation protocol does the platform target?

A verifier-side challenge does not exist in the tree, so `TPM2_MakeCredential` / `TPM2_ActivateCredential` has no peer and the "remote-attestation placeholder" has nothing to be a placeholder for. No candidate protocol was researched for this question.

Recommended: leave both parked until a platform service needs remote attestation, since no consumer exists. Blocks the placeholder in §9 and credential activation in §13.

A: (operator, 2026-11-07) leave both parked until a platform service needs remote attestation.

## Q15 (TODO-24 §5): must MarkGood be gated on the durable health-record write?

`append_health_record`'s return is discarded at `boot_health_check.c:629`, and the next boot can consume `ImpossibleOS-MarkGood` and delete the boot counter, which cannot be undone. The honest-write retrofit is open regardless; this asks only whether `X:\Boot\health.jsonl` is authoritative for the mark-good decision.

- **A: gate it.** No durable record, no MarkGood. A full or failing log volume could then roll a healthy OS back.
- **B: decouple it.** MarkGood follows the health verdict, and a record-write failure is logged as a failure. A healthy boot can leave no durable evidence.

Recommended: B, because a diagnostics volume should not decide which OS slot runs. `git stash@{2}` holds earlier WIP labelled as this decision; I did not read its diff. Blocks one item in §5.

A: (operator, 2026-11-07) B: decouple it. MarkGood follows the health verdict, and a record-write failure is logged as a failure.

## Q16 (00-infrastructure/TODO-04 §56): does a degraded test reap stop the boot?

After a degraded reap, `s_reap_degraded` stops the test plan, but `boot_phase3` still spawns `cmd.exe` into a slot an unfinished `task_fork` may hold. The review rated this [high]; the path needs a forker preempted across about 400 ms of yields, so it is a forward-looking SMP guard, not an observed failure.

- **A: fatal from `test_usermode_run()`.** The machine halts before the shell.
- **B: `task_create_internal` fails closed while poisoned.** A test flag then changes scheduler behaviour system-wide.

Recommended: A, since B reaches every task creation. I did not check whether the plan runs on non-test boots, which decides how much A costs. Blocks one item in §56.

A: (operator, 2026-11-07) A: fatal from `test_usermode_run()`. The launcher is built only under `KERNEL_TESTS`, so a release boot is unaffected.

## Q17 (00-infrastructure/TODO-04 §62): may a record whose lease census never completes be destroyed?

Such a record is held forever and announced on every pass. Converging it means destroying a record the pass could not classify, which §46, §53 and §62 exist to avoid.

- **A: keep holding and reporting.** Disk can stay held, visibly.
- **B: destroy after N consecutive held passes.** Disk is reclaimed, and a live lease can lose its record.

Recommended: A until a real run shows the hold costing disk; `UTEST_CENSUS_BUDGET` already removed the common cause. Blocks one item in §62.

A: (operator, 2026-11-07) A: keep holding and reporting. Revisit only if a real run shows the hold costing disk.

## Q18 (02-kernel-core/TODO-13 §8): does the platform ship language packs, and who owns them?

`NtGetMUIRegistryInfo` returns a fixed blob and `NtIsUILanguageComitted` has no installed-vs-active distinction, because no language-pack or MUI-install subsystem exists and no TODO under `todo/` owns one. The review rated the contract gap [H].

- **A: file an owner now.** A new section in a platform-services TODO, with both syscalls waiting on it.
- **B: one-language contract.** Implement the real Flags-driven multi-string with a single installed language, and file packs only when a second language is planned.

Recommended: B, since the wire contract can be correct without a pack system. I did not read the Flags semantics for this answer. Blocks one item in §8.

A: (operator, 2026-11-07) B: one-language contract. Implement the real Flags-driven multi-string with a single installed language, and file packs when a second language is planned.

## Q19 (01-boot-platform/TODO-15 §9/§13): does Tier 2 boot progress survive the splash spec?

`docs/design/shell.md` says the boot splash is logo plus spinner, with "No text unless boot fails". §9 renders `STAGE_NAME +NNNms` at `postbars=1` with a history scroll, and §10 and §13 follow from it. Neither carries a `**Design deviation:**` line, and the spec wins by rule.

- **A: drop Tier 2's text.** Keep the spec's splash, and leave stage detail to the Tier 1 diagnostic screen. §9's text items and §13's post-splash display are retired.
- **B: opt-in deviation.** `postbars=1` is a diagnostic mode, so record a deviation and extend the spec to allow it.

Recommended: A, since Tier 1 already serves diagnostics and the end-user splash stays as specified. The park's other condition, proven bare-metal reliability, is an operator judgment either way.

A: (operator, 2026-11-07) A: drop Tier 2's text. s9's text items and s13's post-splash display are retired, and stage detail stays on the Tier 1 diagnostic screen.

## Q20 (01-boot-platform/TODO-01 §23, TODO-20 §4, TODO-27 §3, TODO-29 §8): may the run add named `boot_info` fields and bump `BOOT_INFO_VERSION`?

These four sections each record an operator-gated ABI change, but none had a question here, so nobody had been asked. All four want an additive named field. CLAUDE.md reserves ABI changes to the operator, and a mismatched BOOTX64.EFI and kernel.exe halt with "boot_info: bad header".

- **A: standing approval for additive fields.** One version bump per change, both headers and the producer in one commit, an `F()` row in `dump-fields.inc`, and the 4-leg smoke matrix green before it ships. Removing or reordering a field still comes to you.
- **B: per-change approval.** Each section stays parked until you approve that field.

Recommended: A. `scripts/build.sh` rebuilds both binaries and three drift layers already catch a mirror mismatch. The cost is that a version bump strands any separately deployed loader, which only matters once one exists outside this repo.

A: (operator, 2026-11-07) A: standing approval for additive named fields, on the listed conditions. Removing or reordering a field still comes to the operator.

## Q21 (01-boot-platform/TODO-20 §3/§4/§5): what shape does the xHCI DMA handoff take?

§1 allocates DCBAA, command ring, event ring, ERST and scratchpad as disjoint pages, so one contiguous descriptor cannot cover them. Bootloader enumeration and true zero-delay handover wait on this, and the 500 ms Intel routing cost stays until it lands.

- **A: contiguous arena.** Allocate all the DMA state from one run, and publish one descriptor.
- **B: scatter/gather.** Keep the disjoint pages, and publish a variable-length list.

Recommended: A, since one range is simpler to reserve and validate. INFERRED from the item text and not measured; the arena's size with per-device rings is the thing to check first.

A: (operator, 2026-11-07) A: contiguous arena. Measure the arena's size with per-device rings first.

## Q22 (01-boot-platform/TODO-01 §22): what happens when the handoff pointer disagrees with the compiled base?

`boot_phase0` accepts a pointer that passes the envelope checks even if it is not the compiled `0x10000`, then reserves and validates a region nothing wrote.

- **A: refuse.** Fail closed on the earliest boot path. A third-party or experimental loader that places the struct elsewhere is rejected.
- **B: thread the address.** Carry the validated actual address through every consumer.

Recommended: A, because the fixed address is already the documented contract and this repo ships the only loader. B touches every consumer to support a loader that does not exist.

A: (operator, 2026-11-07) A: refuse, failing closed on the earliest boot path.

## Q23 (01-boot-platform/TODO-01 §23): what does integrity mean for the `boot_info` body?

Validation covers the 8-byte header only, so a corrupted body reaches every consumer. `serial_select_port` narrowed itself to four legacy COM bases to compensate.

- **A: loader-produced checksum over `header.size` bytes**, in a named field, checked before any field is read.
- **B: extend the payload-descriptor `checksum`** to cover the scalar body.
- **C: per-field validity discipline** in each consumer.

Recommended: A. It detects corruption, not forgery: the kernel holds no key at that stage, so a MAC would add nothing here. It needs Q20. `_reserved` is already refused as a home for the digest because an unnamed field is undetected drift.

A: (operator, 2026-11-07) A: a loader-produced checksum over `header.size` bytes in a named field, under the Q20 approval.

## Q24 (01-boot-platform/TODO-27 §7): may the platform write dbx updates to NVRAM?

An authenticated dbx apply cannot be undone, and a wrong one can stop the machine booting. The section also waits on the release-signing primitive in `15-installer-release/TODO-01 §5`, which your answer does not change.

- **A: never apply; report only.** Ship the freshness check, and leave updates to firmware tools.
- **B: apply with a brick-safety preflight**, once the signed baseline exists.

Recommended: A for now. Reversing it later costs only the write path, whereas a bad write can cost the machine. B stays open once there is bare-metal evidence to back the preflight.

A: (operator, 2026-11-07) A: never apply; report only. Ship the freshness check and leave updates to firmware tools.

## Q25 (02-kernel-core/TODO-02 §3): does registry policy get its own Phase-2 effective-policy object?

The §3 merge items say "operator-reserved architecture decision with no TODO owner", so shipping §4 would not release them. §2's `kernel_config_t` is an immutable Phase 0 snapshot, and registry policy arrives later.

- **A: separate Phase-2 effective-policy object.** The Phase 0 snapshot stays immutable, and §3 can land before §4 reads control sets.
- **B: wait for §4.** Merge only after control-set selection exists, keeping §3 after §4.

Recommended: A, since it leaves the shipped immutability guarantee alone. INFERRED from the stamps; I did not read the original design discussion, so veto it if that settled otherwise.

A: (operator, 2026-11-07) A: a separate Phase-2 effective-policy object.

## Q26 (01-boot-platform/TODO-02 §12): how should `HKLM\SYSTEM\SecureBoot\ShimCA` report a MOK-dev chain?

`scripts/extract-shim-ca.sh` recognises only Microsoft CA subjects, so a valid self-built shim publishes `0xFFFFFFFF`, the parse-failure sentinel, and audit consumers read an error for a valid trust mode.

- **A: add a distinct MOK-dev value** alongside the Microsoft ones, and keep the sentinel for real parse failures.
- **B: add a separate trust-mode value** and leave `ShimCA` Microsoft-only.

Recommended: A, one value with no new key for consumers to join. This registry value is the ABI the item parks on.

A: (operator, 2026-11-07) A: a distinct MOK-dev value, keeping the sentinel for real parse failures.

## Q27 (01-boot-platform/TODO-02 §20): what anchors verification of the MS-signed shim?

`sbverify --list` reads a signature table without validating it, so a tampered image with plausible metadata passes both the smoke test and `scripts/sign-efi.sh` `shim_ca_gate`. This was a high finding on 2026-08-13.

- **A: pin the Microsoft UEFI CA certificate** in the repo and verify cryptographically in both places.
- **B: approved-hash allowlist** extending `shim/SHA256SUMS`.

Recommended: B for now. It is the cheaper in-repo half the item names, and it needs no certificate choice while the MS-signed shim is about two years out. Moving to A later costs one script change in each place. Re-pinning a 2023-signed shim stays yours either way.

A: (operator, 2026-11-07) B: approved-hash allowlist extending `shim/SHA256SUMS`.

## Q28 (01-boot-platform/TODO-25 §5): how is a network-boot manifest signed and verified?

The section's stamp calls this user-reserved, and it gates every other §5 item, but it had no question here. `TODO-28`'s network-boot suite waits on it too.

- **A: firmware PKCS7.** The loader asks firmware to verify.
- **B: in-bootloader X.509.** The loader carries its own parser and trust store.
- **C: Secure-Boot-signed PE wrap.** The manifest travels inside a signed PE, and firmware's image verification does the work.

Recommended: C, because the loader gains no certificate parser and revocation follows the existing dbx path. The cost is that it verifies only with Secure Boot on, so a machine without it needs a stated policy. INFERRED from the item text, with no firmware survey behind it; if I recall correctly the PKCS7 protocol is optional in UEFI, which would count against A, and that is unverified.

A: (operator, 2026-11-07) C: Secure-Boot-signed PE wrap. With Secure Boot off, network boot refuses by default; an explicit `boot.conf` setting may allow it for lab use, and that boot is logged as unverified.

## Q29 (02-kernel-core/TODO-10 §30): what signs the release-flavor CI attestation?

An in-tree `kernel.link-trace.sha` can be rewritten by anything that can write the build tree, and `build-image.sh` repeats about 678 compiles because nothing tamper-resistant lets it skip them.

- **A: cosign keyless (OIDC).** CI identity signs, and there is no long-lived key to store, but it adds a tool dependency and writes that identity to a public log.
- **B: keyed identity.** A key in the vault signs, with no external log, and you hold the key.

Recommended: A. The repository is public, so the logged identity reveals nothing new, and there is no key to lose. Local builds would still recompute, since they cannot sign.

A: (operator, 2026-11-07) A: cosign keyless (OIDC).

## Q30 (01-boot-platform/TODO-29 §13): how does the `boot_history` NVRAM blob grow from 8 to 32 entries?

An old blob already lives in firmware variables on any machine that has booted this OS.

- **A: tail-append.** Grow the variable in place and keep existing offsets, so an older loader can still read the first 8.
- **B: version bump and migrate.** Cleaner layout, but a rollback to an older loader cannot read the migrated blob.

Recommended: A, because the A/B rollback path can land on an older loader. It is low priority ([L]), and real firmware's variable-size limits are unmeasured here, so bare metal should confirm 32 entries fit.

A: (operator, 2026-11-07) A: tail-append, keeping existing offsets. Bare metal must confirm 32 entries fit.

## Q31 (00-infrastructure/TODO-06 §11): should Check 7 delegate symbol resolution to clangd through lsp-bridge?

§10 measured `textDocument/documentSymbol` matching the local parse wherever both resolve, at about 0.1s cold start, with no compile database. Delegating would make `clangd` a hard dependency of the pre-commit lint on every contributor host and of `todo-graph.yml` in CI, which installs no clangd today.

- **A: keep the local resolver as the gate.** `resolve_symbol.py` stays the only resolver Check 7 and the identity gate read; lsp-bridge stays an interactive oracle for symbol questions.
- **B: delegate.** Gains the refs the local parse cannot see, but adds a toolchain dependency to every commit, and the identity gate's pinned `(path, start, end)` tuples would then shift with the installed clangd version.

A: (run decision, 2026-11-08) A: keep the local resolver. The coverage gap this was meant to close has since been closed locally (521 of 1,750 resolved on 2026-11-08, up from 57; the 520 floor was proved at 0 lost / 0 moved), and a version-dependent resolver would make the byte-exact identity gate non-reproducible across hosts. Reversal: low; `resolve_symbol()` is the single seam, so an opt-in clangd backend behind an env flag is one function plus a CI install step.

## Q32 (01-boot-platform/TODO-07 §21): should the loader keep writing `LoaderConfigTimeout` and `LoaderEntryDefault` as a report of its own effective timeout and default?

The loader wrote both every boot (NON_VOLATILE), and on a rejected store deleted `LoaderEntryDefault`. In the systemd Boot Loader Interface both are persistent settings that `bootctl set-timeout` / `bootctl set-default` write for the loader to honour; this loader does not honour either (LoaderFeatures bits 0 and 2 are not advertised), and on a machine shared with systemd-boot they belong to that loader.

- **A: stop writing them.** No one else's setting is overwritten or deleted. Cost: `bootctl status` no longer shows this loader's effective timeout and default (systemd-boot does not report them that way either). Values older builds wrote stay until something replaces them; this loader does not read them.
- **B: keep writing them volatile.** A volatile write is refused while a persistent copy exists, so it would have to delete the user's setting first: configuration loss.

A: (run decision, 2026-11-08) A: stop writing them. Reversal cost: restore two calls in `boot_loader_vars_publish()` plus their tests; no data is lost by A. §24's `d` key becomes the writer of `LoaderEntryDefault` when it is honoured, and then bit 2 is advertised.

## Q33 (01-boot-platform/TODO-07 §23): how does a rejected boot entry store get back to its own entries?

A rejected `bootentries.json` booted one synthesized fallback entry, and nothing kept a copy to recover from. Options: (A) a last-known-good shadow the loader keeps beside the store; (B) an A/B pair of stores; (C) regenerate the store from install data.

- **A: last-known-good shadow.** The loader copies a store it accepted to `bootentries.lkg.json` (through `bootentries.lkg.tmp`), only when the bytes changed, and boots the copy when the primary is present but rejected. The primary is never rewritten by the loader; `bootcfg restore` copies the shadow back on request. Cost: one extra file read per boot, a write only when the store changes, and a recovered boot may run an older configuration (the notice says so).
- **B: A/B stores.** Needs every writer (bootcfg, a future live editor) to alternate slots and a generation counter to pick between them; more format surface for the same protection.
- **C: regeneration.** No source of truth exists in the loader: the seed lives only in host-side `bootcfg.py`, and the result would be a default store, not the user's.

A: (run decision, 2026-11-08) A: last-known-good shadow, with an absent primary NOT consulting the shadow (deleting the store resets to the fallback) and restoration explicit rather than automatic (automatic restore would overwrite the evidence and persist a possibly stale policy). Reversal cost: remove `store_shadow_maintain`/`store_shadow_recover` and their two call sites in `bootx64.c`, the pure plan in `boot_entries_parser.c`, `bootcfg restore` and the smoke leg; the shadow files left on ESPs are inert without the code.

## Q34 (01-boot-platform/TODO-07 §24): where does a saved default (`LoaderEntryDefault`) rank, and how is it reported?

The menu's `d` key and `bootctl set-default` both write `LoaderEntryDefault`. Options for its rank: (A) below a one-shot and a tagged `BootCurrent` firmware option, above the lowest `sort_key`; (B) above the tagged `BootCurrent` option too, with the one-shot split out of the `BootCurrent` channel; (C) only as a menu highlight, never an automatic choice. Options for its report: (1) a new selection reason `SAVED_DEFAULT`; (2) `STORE_DEFAULT` plus a loader-side flag.

- **A, 2:** matches systemd-boot (one-shot, then `LoaderEntryDefault`, then configuration). A tagged firmware option is a per-option binding an administrator made with efibootmgr, and nothing in this tree writes one, so it keeps its rank; when it would hide a newly saved default, the `d` notice says so. Reporting `STORE_DEFAULT` keeps the handoff readable by an older kernel: `boot_decision.c` refuses a reason above `BOOT_SELECTION_REASON_MAX`, so a new reason would halt a rolled-back kernel booted by this loader. The serial policy line carries `via=saved-default`.
- **B:** a saved default would override a binding the firmware made for that one option.
- **C:** not the systemd semantic, and `bootctl set-default` would do nothing.
- A value an older build of this loader left as a per-boot report is honoured like any other: it names the entry that was the default when written, and `d` on that entry clears it. Only development machines ran those builds.

A: (run decision, 2026-11-09) A with report 2. Reversal cost: moving the ladder step is a few lines in `boot_policy_decide` plus its tests; adding a distinct reason later needs the kernel to advertise that it accepts it first (a capability bit), then the reason, the audit event mapping and the decoders in `boot_audit.c` and `bootx64.c`.

## Q35 (01-boot-platform/TODO-07 §25): how do `LoaderConfigTimeout`, an entry's `cmdline` and the `e` editor rank against what the loader already had?

Before this section the countdown came from the one-shot, else the default entry's `timeout_override`, else 5 s, and an entry's payload `cmdline` was validated but never used (the kernel always got boot.conf's `cmdline=`). Options for the timeout: (A) one-shot, then `LoaderConfigTimeout`, then `timeout_override`, then 5 s; (B) `timeout_override` above `LoaderConfigTimeout`. Options for the command line: (1) the edit, else a non-empty entry `cmdline`, else boot.conf; (2) boot.conf always wins, the entry only fills an empty boot.conf value.

- **A:** matches systemd-boot, where the EFI variable outranks the loader configuration and the one-shot outranks both; `bootctl set-timeout` and the `t`/`T` keys then do what they say. `timeout_override` stays as the store's own default for machines nobody has configured. `menu-disabled` is kept distinct from `menu-hidden` (it also ignores F11), and no key ever writes it, so a key press can never lock the keyboard out of the menu.
- **B:** a store entry would silently defeat `bootctl set-timeout`.
- **1:** an entry's `cmdline` is the systemd Type 1 `options` line, which is the entry's whole point; boot.conf remains the default for entries that set none (the seed store's entries set `""`, so nothing changes on a default install). The kernel is told which source won through `boot_config.cmdline_source` (offset 28, the old reserved bytes, no version bump; an older loader leaves 0, which means boot.conf). The editor is per entry (`allow_editor`), for split and safe entries only; a UKI's options are part of its signed image and are refused.
- **2:** the entry field would stay dead weight, and the editor would need its own precedence rule.
- A `LoaderConfigTimeout` an older build of this loader left as its per-boot report (Q32) is now honoured as a setting. Only development machines ran those builds, and `t`/`T` or `bootctl set-timeout` replace it.

A: (run decision, 2026-11-09) A with 1. Reversal cost: the timeout rank is one ordered pair of calls in `boot_menu_timeout_resolve()` plus its test; dropping the entry `cmdline` is one branch in `boot_policy_apply_cmdline()` in `bootx64.c`; `cmdline_source` can stay as a reported field either way. No data is lost by either choice.

## Q36 (01-boot-platform/TODO-10 §7): where do the absent-vs-failed driver results come from, and where does the degraded mask live?

- **A:** reuse TODO-14 §12's design-reviewed `enum boot_probe_result` (`include/kernel/boot_probe.h`: OK 0, ABSENT -1, FAILED -2) by shipping that section first from its preserved diff, then build TODO-10 §7 on it. The degraded set moves out of the loader handoff into a kernel-owned 64-bit word in `boot_init.c`, because `boot_info.degraded_mask` is kernel-written only, has 2 free bits for the 7 new slots, and sits in a packed block where widening shifts every later offset.
- **B:** invent a separate driver-result enum inside §7 and widen `boot_info.degraded_mask` with a `BOOT_INFO_VERSION` bump.
- **1:** a failed init records the degraded bit and leaves the subsystem NOT ready; only a usable fallback is "degraded and ready" (design review H1).
- **2:** the BSP owns AHCI's record on the async SKIP path, so a worker that never returns still appears in the summary (design review H2).

A: (run decision, 2026-11-09) A with 1 and 2. Reversal cost: the mask accessor is one function and five readers; restoring a handoff field is a rename in `boot_info.h`, the mirror and `dump-fields.inc`. Two enums for one convention would have needed a later merge across every driver.

## Q37 (01-boot-platform/TODO-10 §7): what does a refused framebuffer do, and does DHCP get a degraded slot now?

- **A:** a refused framebuffer (pixel format, bpp, pitch) no longer halts. `fb_init` logs `LOG_ERROR`, zeroes its geometry so the display reads exactly like a machine with no GOP framebuffer, and returns FAILED; the boot continues on serial with FB in the degraded summary.
- **B:** keep `klog(LOG_FATAL)` on a refused framebuffer, making the display a critical subsystem.
- **DHCP:** no slot yet. `dhcp_discover()` is fire-and-forget with no timeout or lease state, so there is no outcome to report; the slot is filed with the lease daemon in 07-networking/TODO-06 §1.

A: (run decision, 2026-11-10) A, DHCP deferred. Reversal: restoring the halt is four lines in `framebuffer.c`; the DHCP slot is one enum value and one name once lease states exist.

## Q38 (00-infrastructure/TODO-08 §33): what may a section stamp once it has spent `pass_cap` passes?

The spec said a section that spent `pass_cap` passes is stamped, but the commit gate still required a clean round, so a capped section could not be stamped at all. §33's round loop reached the cap on 2026-11-12 with every finding fixed and the last fix read by no round.

- **A:** the round no longer has to be clean or current; the performance pass and the last pass (completion or reconciliation) must still read the final candidate and end below a blocking level.
- **B:** waive every pass at the cap, as the spec's sentence read.
- **C:** keep requiring a clean round, so the cap blocks the stamp forever.

A: (run decision, 2026-11-12) A: every line still reaches a reviewer, and the loop ends. Reversal cost: one `continue` in `_three_pass_issues` and its test; the spec and skill sentences.

## Q39 (00-infrastructure/TODO-08 §34): what does the step-8 coverage gate have to get right?

The gate reads C and Make text inside a 10 s hook, because the compiler cannot: on 2026-11-12 clang took 17 s for syntax-only parsing of `test_usermode.c` and 688 s for its JSON AST. A text reader can always be fooled by some valid program, and review rounds 12 to 18 found only constructs written to fool it (`if false; then $(CC) ...; fi`, a typedef re-declaring an expired local, a typedef nested 200 blocks deep), while the real-tree result never moved (238 sources covered, 143 untested, 16 user tests).

- **A:** the gate guards against honest mistakes: a test that never runs, never registers, is never built, or exercises the wrong file, and any misread of real-tree code. Deliberate evasion is out of scope (CI, the boot matrix and review are the proof behind it); a finding that needs code written to fool the reader is P3 and recorded, not blocking.
- **B:** keep treating every valid C or Make construct the reader misreads as blocking.

A: (run decision, 2026-11-12) A: B has no end state without a compiler front end that does not fit the hook. Reversal cost: none in code; the next review rounds would grade contrived constructs as blocking again.

## Q40 (00-infrastructure/TODO-08): does a push wait for the local tooling pack?

The pre-push hook ran `scripts/test-tooling.sh` (about 15 minutes) on every push that touched tooling, and `build.yml` then ran the same pack on the same commit. A section is finished only when `scripts/overnight/ci-wait.py` reports its commit green, so nothing proceeds on a red pack either way. Measured 2026-11-12 on TODO-08 section 34: about 20 minutes of local gates per push, then CI ran the pack again. The operator asked for the heavy lifting to move to CI, keeping CI monitoring and an early fix for a red CI.

- **A:** CI runs the pack; the push names the tooling change and does not wait. `PRE_PUSH_TOOLING=1` runs it locally. The fast local gates stay (host gates, identity gate, control-plane runner suite, CI-parity). A red pack is a red CI, fixed with a test before any other work.
- **B:** keep the local pack, which reverses the 2026-08-05 rule only in the receipt case.

A: (operator direction, 2026-11-13) A. Reversal cost: one condition in `.githooks/pre-push` and this paragraph in CLAUDE.md and `docs/infrastructure/development-tooling.md`; the cost it brings back is a red `main` for one CI cycle (about 17 minutes) when the pack fails, which the run fixes first.

## Q41 (00-infrastructure/TODO-08 §38): does the release-flavor compile run at each commit or at the section's push?

Section 38 asked for a release-flavor compile (`KERNEL_TESTS` undefined) before a section's commit. Since `6e1f06e00` (2026-11-11) the pre-push static-analysis gate already compiles every changed kernel and loader source as the release flavor and refuses the push, and a section gets exactly one push, so a release-only defect never reaches `main` or CI. (Review found one class the gate skipped, vendored sources such as ACPICA, which only the release flavor builds; section 38 closed it.) Measured 2026-11-13: 0.45 s for one source, 5.3 s for three including `bootx64.c`.

- **A:** keep it at the push. The push is the section boundary; a defect found there costs one fix commit before the section's only push.
- **B:** run it again at every commit, which repeats the same compile on each commit of a section for no defect the push cannot catch.

A: (run decision, 2026-11-13) A. Reversal cost: one call to `scripts/release-flavor-check.py` in the post-commit section pipeline (about an hour with its test); nothing in the existing gate changes.

## Q42 (00-infrastructure/TODO-08 §39): does a park on the receipt-surface guard still hold?

About 20 Deferred stamps park work because `receipt_surface_guard.py` kept the unattended run out of the root `Makefile`, `scripts/build.sh`, `scripts/gen-user-abi.py`, `tools/boot-info-manifest/` and the control plane (`.claude/hooks/**`, `.githooks/**`). That guard was deleted with the process gates on 2026-11-09 (`71f25965a`); only the files in `.claude/hooks/gate.py` `FROZEN` stay out of the run's reach, and none of these parks needs one.

- **A:** reopen every such park: the run builds the work, tested like any other change.
- **B:** keep them parked for an attended session, which nothing schedules.

A: (run decision, 2026-11-13) A. Each stamp carries `awaiting-answer Q42`, so the triage oracle reads its section as open work. Reversal cost: re-adding the guard (its file is in git history) and dropping the tag from the stamps; the work already built stays built.

## Q43 (00-infrastructure/TODO-08 §39): the decisions parks were waiting on

Section 39 listed the parks that waited on an operator decision. The mandate hands each to the run:

- **a (01-boot-platform/TODO-10 §28):** `panic_evidence_abandon` keeps ownership through a retiring state until its durable publication-word clear lands, so a reset in that window finds a record marked retiring, never a live one. Reversal: drop the state (one enum value and its transitions).
- **b (02-kernel-core/TODO-02 §3, §4):** §4's control-set selection runs before §3's merge; the merge applies only to keys consumed after Phase 2, and a Phase 0/1 key it would change is reported, not overridden. Reversal: reorder the two sections back.
- **c (02-kernel-core/TODO-10 §29, §30):** the CI attestation is keyless Sigstore through GitHub OIDC (GitHub artifact attestations, verified with `gh attestation verify`); no long-lived key to store. Reversal: swap the signer for a keyed one and add its secret.
- **d (02-kernel-core/TODO-21 §15):** `PROCESS_OBJECT` owns a refcounted terminal-state record (exit status and times) that outlives the task slot, as NT's process object does; a handle reads the record, never `tasks[]`. Reversal: one struct and its reads.
- **e (00-infrastructure/TODO-07 §26):** `_SpawnRecord` gains a `claimed` state between `alive` and `retired`, so a completed claim is neither wedged nor reaped early. Reversal: drop the state.
- **f (02-kernel-core/TODO-09 §16):** the loader builds the 1 GiB direct map itself; the matrix and WHPX prove it, and only the bare-metal check waits, on a `**Needs:**` line. Reversal: keep the promote-then-split path, which stays as the fallback.
- **g (02-kernel-core/TODO-09 §7, §8, §12):** FRED, LKGS and AMD IBS are built now, not parked whole. FRED and LKGS go behind a `fred=on` boot option, default off, as Linux 6.9 shipped FRED; IBS behind `CPU_FEATURE_IBS`, against a fake MSR backend in its tests. CPUID detection, the FRED frame decoder, the MSR values, the IBS ring and API, and the unchanged fallbacks are proved on the matrix. Only the default-on flip and the at-rate IBS benchmark wait for the silicon, under `**Needs:** bare-metal`. Reversal: delete the gated code; the fallback paths are the code that runs today.
- **i (01-boot-platform/TODO-01 §21):** `boot_phase0` refuses a handoff pointer that disagrees with `BOOT_INFO_PHYS_ADDR` and halts with observed and expected values on serial, as the header check already does; a divergent loader is a mismatched build, which CLAUDE.md already forbids shipping. Reversal: drop the one comparison.
- **j (02-kernel-core/TODO-03 §9):** the run vendors zstd itself (an upstream release, the BSD arm of its BSD/GPLv2 licence, `src/libs/PROVENANCE.md` and `CREDITS.md` rows); the run has network, so "headless no network" no longer holds. The allocation path and the consumer workspace stay ordinary prerequisites of that section. Reversal: remove the vendored tree and its two rows.

A: (run decision, 2026-11-13) as listed. Each stamp carries `awaiting-answer Q43`, so its section is open work.

## Q44 (00-infrastructure/TODO-08 §41): how does a section that publishes the CI image keep to one push?

Section 41 moves the CI jobs into an image pinned by digest. The digest exists only after the image is published, and the image is published by a workflow on `main`, so the commit that pins it cannot be the commit that first builds it. The rule is one push per section, watched to green.

- **A:** two pushes for this section only. Push 1 adds the image, its toolchain manifest and the publishing workflow and changes no job; push 2 pins the digest the publish printed, removes every install step and adds the scanner. Each push is watched to green.
- **B:** publish from this machine with a personal token, which puts a credential in play and builds the shipped toolchain outside CI.
- **C:** build the image inside `build.yml` on every run, which is the install-at-run-time failure the section removes.

A: (run decision, 2026-11-13) A. Later toolchain changes need two pushes the same way (publish, then pin), which is the property the section asks for: the toolchain moves only when a digest changes. Reversal cost: none; the pin can return to a runner label in one commit.

## Q45 (08-graphics-ui/TODO-17 §22): how are the derived reference machines made?

The section text has the Arabic pack "installed while setup still has network", and every machine profile as a checkpoint derived from `clean`. Setup ran offline (the VM has no network adapter, so nothing updates the pinned build), and `clean` already exists, so the pack cannot come from setup without rebuilding the reference VM from the ISO.

- **Resolution (`wide-100`, `tall-100`, `qhd-200`):** the VM's own video mode (`Set-VMVideo`, which takes 2560 by 1440, 2560 by 1080 and 1080 by 1920, measured 2026-11-16), set with the guest off, in a checkpoint `profile-<id>` derived from `clean`. Reversal: delete the checkpoints.
- **Arabic (`fhd-100-rtl`):** the `ar-SA` pack through `Install-Language`, over a network adapter on the Default Switch that exists only while it installs, with automatic updates and Store updates held off by policy for that time and the build checked after (`Test-RefIdentity`). Rejected: a rebuild from the ISO with network during setup (12 minutes plus a second clean, and an online setup can take a cumulative update, which moves the pinned build). Reversal: delete the checkpoint.
- **Two displays (`dual-100-150`, `dual-150-100`):** Hyper-V gives a VM one display, and an enhanced session's extra monitors exist only when the host has that many physical ones. They run on the stand-in machine (section 21) with two virtio GPU heads and the virtio-win 0.1.302 `viogpudo` driver (BSD-3-Clause, fetched by pinned SHA-256, not redistributed), which shows two displays with no reboot (measured 2026-11-16). "Primary swapped" is Windows' "Make this my main display" on the right-hand display, so the profiles record the second display's scale and side (`secondDpi`, `secondSide`). The session type is `console` on every captured record: every capture runs in the machine's console session. Reversal: drop the variant and the two keys.
- **OneDrive:** `clean` has OneDrive not installed with its first-run setup pending at the next sign-in. A derived machine signs in again, so the pending entry is removed first and it keeps `clean`'s software (the stand-in disk the same). Reversal: delete one registry call.

A: (run decision, 2026-11-16) as listed.

## Q46 (08-graphics-ui/TODO-17 §24): which build does the reference move to, and how?

The section text pinned the host's build as 26300.9818. That was the host's running build on 2026-11-16, but the host had installed KB5132061 on 2026-11-14 with a restart pending (`RebootPending` and `RebootRequired` set), and the catalog lists KB5132061 as 26300.9974. The host becomes 26300.9974 at its next restart, so a VM pinned at 9818 would have been one update behind the host captures.

- **Target:** 26300.9974. The VM is pinned there now; the host captures wait for the operator's restart, which this session does not make for them.
- **Route:** the update goes into the install image (`update-iso.ps1`), not into a running machine, so `pre-oobe` and the setup pages are the new build as well. DISM needs elevation, so the image is serviced inside the reference VM; the ISO is built with `xorriso` in WSL (no ADK on the host), with the image split into `install.swm` parts under 4 GiB.
- **Package:** only the cumulative update. The catalog also offers KB5043080, the 24H2 checkpoint update, which a 26300 system refuses (`0x80070228`, measured 2026-11-16).
- **Swap:** the new VM was built beside the old one and replaced it only after `-Verify` passed.

Reversing costs a rebuild from `D:\11\win11.iso` (about 15 minutes) plus the derives (about 30 minutes).

A: (run decision, 2026-11-16) as listed.


## Q47 (00-infrastructure/TODO-08 §32): a real shell parser for the gate exemptions?

The walk this section wanted to replace lost its only caller when the build-offload gate was deleted on 2026-11-09. Measured on 17,428 real commands: tree-sitter-bash misses 62 that bash accepts (the repo's `git commit -F - <<'EOF' 2>&1 | ...` shape among them) and is a compiled dependency; bashlex cannot parse quoted heredocs or `case`.

- **A:** delete the dead walk and vendor no parser; the live safety guards keep the token segmenter, which now reads the command behind shell grammar (`guard_argv`).
- **B:** vendor tree-sitter-bash and keep the walk as its fallback.

A: (run decision, 2026-11-17) A. Nothing consumed the deleted walk, the two safety guards are served by the token segmenter, and neither parser handles the shapes this repo issues most. Reversal cost: restore the walk from `5b26c6b3a` (one file) and vendor the wheel.



## Q48 (08-graphics-ui/TODO-17 §9): how are the screens UI Automation cannot reach captured, and who captures the states §9 cannot reach?

The secure desktop, setup and the boot screens are outside the session the capture tool runs in. Hyper-V's only host path is the thumbnail, which `ref-common.ps1` asked for at 640 by 360. The setup network branch needs §26's switch and the working-on-updates screens need §25's delivered update.

- **A:** host thumbnail at the framebuffer's own 1920 by 1080 in 16-bit colour, each shot recording its depth (geometry exact, colour as roles), proven against a guest screenshot; move the network branch to §26 and the update screens to §25, which own those states.
- **B:** a SYSTEM grabber in the guest's console session for the secure desktop and setup at full colour, and build §25 and §26 inside §9.

A: (run decision, 2026-11-17) A. Every inventory record names colours as roles, so 16-bit colour loses nothing a record holds; one host path serves all three surfaces; the fixture sections already own the states. Reversal cost: a guest-side grabber (one script, SYSTEM token in session 1) and re-taking the secure and setup shots.


- **Amended (run decision, 2026-11-18, after the section 9 plan review):** the thumbnail is requested at the source mode `Msvm_VideoHead` reports, and a shot records source size, output size and depth, so a scaled shot is marked as thumbnail coordinates instead of passing as exact; setup is driven from `pre-oobe` with an answer file that hides no page and host keystrokes, because `-Reclean`'s file hides the local account page; §25 and §26 write their own files (`session/update-screens.json`, `session/setup-network.json`), because a later merge into §9's files drops the records it did not see. Reversal: one file each to fold back into `boot.json` and `setup.json` once the merge can keep another run's records.

## Q49 (00-infrastructure/TODO-01 §19): raw `make all` fails on a tree without build/; make owns the graph, or make refuses?

`build/generated/shim_ca.h` and `build/tools/BOOTX64.UKI.efi` were produced only by `scripts/build.sh`, while the make graph consumes both.

- **A:** make owns both rules (calling `scripts/extract-shim-ca.sh` and `scripts/uki-pack.sh`, the one implementation each) and build.sh calls the targets.
- **B:** make refuses those targets with a message naming `bash scripts/build.sh`.

A: (operator choice, 2026-11-17) A. The design notes give no reason against it: build.sh already drives make for every other artifact, both generators are idempotent single implementations, and the Makefile already owns generated headers by the same write-if-changed pattern (`include/build_info.h`). Reversal cost: two refusing rules and the old build.sh blocks restored from git.

## Q50 (00-infrastructure/TODO-11 §1 to §67): in what order are the lane sections and the review-machinery sections built?

Sections 60 to 67 (review receipts, repro tests, review depth per path, the redesign pass, scoped re-dispatch, tools before lenses, lens yield, the overlapped push wait) depend on nothing in 49 to 59, the lane sections.

- **A:** section 48, then 60 to 67, then 49 to 59.
- **B:** section 48, then 49 to 59, then 60 to 67 in number order.

A: (operator asked, run decided, 2026-11-21) A. The review sections make every later review safer or faster, so the eleven lane sections are reviewed under them. Section 64 was first ordered last, after the scoped-re-dispatch trial on 48 to 59; the operator then ended that trial (a scoped pass is one fewer full look at the section) and section 64 became "Re-dispatched passes name the repair", which scopes nothing and builds with the other review sections. The run now follows the plan's row order inside a file as well as between files (`sequencer_triage.py` `plan_order`, `advance-work.py` `_next_section`); before this it took the lowest-numbered runnable section in the file. Reversing it costs a reorder of the plan rows and dropping 64's dependency.

## Q51 (00-infrastructure/TODO-11 §1): the section is past its pass cap and every wave returns new failing-host edge cases; wait for clean passes or stamp?

Nine consecutive final-candidate waves each returned about five new P2 findings on the slow, full or failing host threat model; each was fixed with a regression, and each fix exposed the next layer. The pin requires clean performance and completion passes on the stamped candidate even at the cap.

- **A:** stamp at the cap with the last wave's findings fixed in the same cycle and not re-reviewed, and move the open-ended scope to a pinned threat model (section 62).
- **B:** keep dispatching waves until performance and completion both come back clean.

A: (operator direction, 2026-11-23, after more than 24 hours on the section) A. The global review rule bounds review so work finishes, and a clean pass on this scope was not predictable. Reversal cost: one review wave (about 30 minutes) on `3b57a38b1`, with any finding filed as a follow-up section; the stamp stays valid for the code it names.

## Q52 (00-infrastructure/TODO-08 §60-§67): section 70 is being built in an attended worktree over the same review files; build 60 to 67 now or after it lands?

Section 70 (attended, ../impossible-os-repair) rewrites `scripts/review_pin.py`, the dispatcher, the lens prompt and the pin. Sections 60, 61, 63, 64, 65 and 66 change those files, and 67 adds a phase to the frozen `run_phase_guard.py`.

- **A:** build 49 to 59 (and 71) first, and 60 to 66 after section 70 lands; 67 goes to an attended session for its frozen-file phase.
- **B:** build 60 to 67 now and merge against section 70 later.

A: (run decided, 2026-11-23) A. Two writers on one file set turn every rebase into a conflict resolution, and section 70 changes the reviewer those sections build on. Reversal cost: none; it changes only the order.

## Q53 (Operating Mandate, 00-infrastructure/TODO-11 §1, §70): who shapes the machinery, and what stops it growing at the product's cost?

The operator ended two review chains by hand in two days (section 48 after 202 passes, section 70 at 12 rounds) and said on 2026-11-23 that shaping the mechanics takes too much of their time. Over the 14 days before, 923 of 1,331 review passes went to `00-infrastructure` and 30 to kernel and boot, and `scripts/overnight` took 710 file changes against 245 in `src/kernel`.

- **A:** delegate the mechanics in full and bind them: product first while infrastructure takes over a third of the passes, and a mechanism whose own fixes keep producing findings is replaced, not patched.
- **B:** delegate and add a self-improvement subsystem that proposes and reviews changes to the machinery.
- **C:** A, with a 12-round cap for sections that change no product code.

A: (operator direction, 2026-11-23, "wire it in"; the session chose the form) A. B adds machinery to a repository whose measured problem is too much of it. The session first chose C; the operator refused it the same hour: the cap of 55 is sound and no quality is given up. Reversal cost: delete the bullets in CLAUDE.md and one item in section 66; no code depends on them yet.

## Q54 (00-infrastructure/TODO-08 §70): does standard code drop to low effort after round 3?

The drop was in the operator's first sketch, to save tokens. None of the 7,042 receipts in the run's manifest records an effort; the Codex config is at medium, and the 11 review sessions still on disk (2026-11-11 to 2026-11-21) all ran at medium. Nothing shows what low would miss.

- **A:** standard stays at medium; a lower level needs a replay first, as an agent model change does.
- **B:** keep the drop and judge it from the ledger after two weeks.
- **C:** A, and kernel and boot stay at high after round 3 too.

A: (operator asked what the session would do, 2026-11-23, after "not even 1% of the quality") A. B finds a loss only after two weeks of defects shipped at low. C has no evidence either, and the boot, kernel and driver domains hold hundreds of open rows, so its cost would be large; the pin already returns them to high after a P1. Reversal cost: one word in `.conclave/reviewers.toml` and one test.

## Q55 (operator, 14-host-tools/TODO-01, 12-user-platform-sdk/TODO-06, 10-platform-services/TODO-09): what happens to `sdk/` now that Impossible SDK is its own project?

`sdk/` held host tools (`ixfs-mount`, two scripts, a build script) and an application kit (one header of declarations, one example, a reference page, an empty library folder). Impossible SDK, a separate repository, replaces the kit, so two things were called SDK.

- **A:** host tools move to `tools/` (`tools/ixfs-mount/`, `tools/build-host.sh`, binaries in `build/host-tools/`), the kit is removed, and its planned paths point at `ImpossibleSDK/`.
- **B:** only the host tools move; the kit stays until the planned apps move.
- **C:** the kit becomes `devkit/`.

A: (operator, 2026-11-23) A, with only the host tools renamed: `12-user-platform-sdk` and `docs/sdk/` keep their names. The session chose the rest: OS conformance programs planned under `sdk/compat/` go to `tests/compat/`, on-OS developer programs to `build/devtools/`, and the `sdk/v*` tag namespace is unchanged. Reversal cost: one revert; no build, CI or kernel code reads these paths.

## Q56 (operator, 08-graphics-ui, 11-apps): how are the interface and the apps that are developed outside this repository brought back?

The operator decided on 2026-11-23 that the interface library and the apps are developed in their own repositories, proven on Windows first, that neither side waits for the other, and that this repository must not forget an import.

- **A:** a ledger (`todo/imports.json`) and lint Check 42 (`scripts/imports.py`): a moved section keeps its address and points to an import section, and a copy in the tree has git's tree id of its pinned commit.
- **B:** git submodules.
- **C:** remove the sections and rely on the other repositories' lists.

A: (operator, 2026-11-23) A. What is not ready leaves its import section open, sections that use it come later, and the rest of the plan goes on. The session chose the form of the ledger. It is empty until the first section moves. Reversal cost: delete the ledger, the script and Check 42; nothing in the build reads them.

## Q57 (operator, 08-graphics-ui, 11-apps): what happens when a session here changes an imported program?

Q56 let a copy be nothing but its pinned commit, so the first change made here would have been refused. The operator wants the runs here to work on imported code.

- **A:** the change lands here at once and goes to the program's own repository as a pull request; the ledger records it until it is merged and pulled.
- **B:** change the program's own repository first and import again.
- **C:** this repository becomes the program's home.

A: (operator, 2026-11-23) A, with the program and its tests copied and no agent kit, list or document of its repository. Gemini runs write the programs in their repositories with Codex reviewing; the Claude run imports and works on them here under the normal reviews. `scripts/imports.py` has `--pull` and `--propose`, and `from` is now a list of what is copied. The session chose that a proposal is recorded by its pull request and the copy's tree id, and that a pull is refused while one is not merged. Reversal cost: the check goes back to the pinned copy alone; no source was imported yet.

## Q58 (operator, 08-graphics-ui, 10-platform-services, 11-apps): what moves, what stays, and how does a program ask for something?

- **A:** controls are built in Impossible SDK and imported; the engines (`08-graphics-ui/TODO-18`) and every function the programs call are built here; a program declares what it needs and this repository files it.
- **B:** the engines move too.
- **C:** controls and engines stay here and are planned twice.

A: (operator, 2026-11-23) A. A moved section is not parked: it stays open behind its import section, so that what depends on it waits properly. The Windows 11 inventory (`08-graphics-ui/TODO-17`) stays here and goes on; Impossible SDK copies its control records at a pinned commit. The session chose the form: rows under `needs`, the line `**Need:**`, a section for every need (`10-platform-services/TODO-13`, written by `imports.py --file-needs`) and an error of Check 42 while one is missing. Reversal cost: each moved section's items are kept in its program's repository under `docs/os-roadmap`, and in this history.

## Q59 (00-infrastructure/TODO-11 §2): what does a merge or a stopped rebase pick count as changing, for the lane check?

Review waves 3 to 7 each reopened the same question: which paths a history operation "authors", as opposed to inherits from commits already judged. Each fix (every-parent rule, AUTO_MERGE, `git merge-tree`, root and octopus cases) added code the next wave found a hole in.

- **A:** keep reconstructing git's own merge result and judge the difference.
- **B:** judge every commit on what the index changes against HEAD, refuse a merge while any lane is live, and exempt only a rebase's clean pick (`rebase-merge` present, no REBASE_HEAD).

A: (run decided, 2026-11-24) B. `main` has had no merge commit since 2026-09-01 and every push rebases, so refusing one costs nothing here; the index cannot show an incoming change a merge lost, which is why a merge is refused instead of measured. It reverses wave 1's decision that main may merge a live lane's own commits, and a stopped pick that carries a lane's path is now refused (leave that path to the lane, or state a reason with SKIP_LANE_CHECK). Amending a merge that landed while no lane was live is allowed: HEAD already holds its result, so what the amend changes is what the index shows. Reversal cost: revert one commit; nothing else reads `lanes.merging` or `lanes.replaying`.

## Q60 (00-infrastructure/TODO-11 §2): should post-commit's amend be judged by the lane check?

Waves 17 to 20 each found a hole in the check an earlier wave had put in front of the amend (who commits, which files, when it is asked, what a tree without a checker means). It existed only because the hook also amended when run by hand.

- **A:** keep judging the amend, and check again after the count is made.
- **B:** amend only when git runs the hook (it names its index to every hook), and make the lane map list the two files in `generated`, so the amend is part of a commit already judged and always exempt.

A: (run decided, 2026-11-24) B, by the two-waves rule. README is published by one path: its index entry under the index lock, then the working file when it and the entry still are unchanged. The limit kept: an editor that saves README in the instant between the last comparison and the write loses to it, the same window `git checkout` has. Another: a commit that lands between git moving HEAD and starting this hook becomes the base; its tree, parent, message and author are kept and only its id changes, as with any amend. A signed commit gets no refresh, and the hook says so, since no amend could leave it signed. README's checkout is replaced only when its bytes are the base's, or the base's with CRLF line endings; a checkout converted any other way (a filter, another encoding) reads as an edit and stays, so the hook starts no filter program (three waves of findings came from running one safely; reversing this means running it under a deadline). When README or the index cannot be written the hook says what kept its old text and prints no command, since any command that repairs it can also overwrite something. Reversal cost: one line in `.githooks/post-commit` and one in `scripts/lanes.py`. It costs a hand run that amends, which nothing in the repository used. Recorded with it: §49 reached `pass_cap` (55) in wave 19 and wave 20's round (pass 58) was sent past it, because the counter was never bumped for this section. That round found a P1 (a staged-only README edit lost), so it stands and its findings are fixed; no further round is sent, and performance and reconciliation read the final candidate as Q38 requires.

## Q61 (00-infrastructure/TODO-08 §72): may a loader hand off to a kernel that still writes its frame bitmap after its own image?

A: (run decided, 2026-11-24) No: `BOOT_INFO_VERSION` is 25, so each side refuses the other's older version, and the room the loader kept after the image is gone. The struct is unchanged; what changed is who owns those pages, and an older kernel overwrites whatever is there (OVMF's ACPI NVS). The loader also refuses a kernel whose segments overlap, share a page or descend, which no linker script here produces; waves 9 to 12 of that review each found a new fault in claiming arbitrary shapes. Cost: no kernel from before this date boots with this loader, the A/B rollback slot included; no release carries one. Reversing it means setting the version back to 24 and restoring the tail claim from `a34aedc5b`.

## Q62 (00-infrastructure/TODO-08 §72): the review counter said 55 when the receipts said 149; what now?

The pass cap counts every returned pass. The session bumped the counter once for each wave of up to three passes, so the 55th pass returned at 03:38 on 2026-11-25 (during wave 24 or 25) and the loop went on for 94 more passes and 12.7 hours, 30 of them rounds. By the fix commits, waves 25 to 36 and 44 to 50 repaired the loss of the previous crash log and its pointer (kernel and loader code), and waves 37 to 43, 46 and 53 to 55 repaired smoke scripts and unit tests.

- **A:** move section 64's item "the dispatcher refuses a round past the cap, counted from the receipts" to the front of the machinery queue, right after the operator's VM-turns section.
- **B:** leave it in the machinery queue and bump by hand, once a pass.

A: (run decided, 2026-11-25) A. The same loss happened twice (sections 49 and 72), and it held product sections for half a day, which is the product-first rule's exception. Until it ships, the counter is bumped once for each returned pass. Reversal cost: none, the item is already filed; only its order changes.

## Q63 (08-graphics-ui/TODO-17 §30): does a reference-VM script run again under `bosun run`, or hold the place beside it?

The operator's request names `bosun run --ns Bosun.VM --slots 1 --max-wait 360 -- <command>` and asks for one shared place, with exit codes, `-Stop` and the VM lock as they are.

- **A:** each script starts itself again under `bosun run`.
- **B:** the script runs `bosun run` with exactly those options over a holder that lives as long as the script, and works in its own process.

A: (run decided, 2026-11-25) B. Started again, `-Command` goes through a second round of Windows PowerShell 5.1 argument quoting, which loses embedded quotes; a caller that times out kills the outer script while Bosun's child goes on holding the VM lock, so `-Stop` answers 4 instead of taking over; and the 100 GB write budget would count what update-iso.ps1 copies. Held beside it, the pipe closes when the script ends for any reason and the place frees. What B gives up: Bosun does not end the script's own children, as it does not today. Reversal cost: one function in ref-common.ps1.

## Q64 (08-graphics-ui/TODO-01 §11): what bounds does the system SVG profile publish for a renderer to enforce?

Section 7 promises a parser bounded in nesting, element count, path commands and `use` recursion, but named no numbers, and Impossible Brand validates against whatever the contract publishes.

A: (run decided, 2026-11-25) `use_depth` 8, `nesting` 32, expanded `elements` 4096 and `path_commands` 65536, with every `use` instance and every clip application charged against one document budget, and geometry counted as decoded commands (`polyline` points, `polygon` points plus one, `rect` 5 or 9 rounded, `circle` and `ellipse` 5). The 26 shipped icons use at most a few hundred commands and no `use`, so the limits leave two orders of magnitude of headroom while bounding hostile app icons. Reversal cost: one edit to `docs/design/svg-profile.json` and a contract regeneration; section 7's parser reads the same file.

## Q65 (08-graphics-ui/TODO-01 §11): which cursor frame rule does the contract publish while the loader still ranks a signed nominal size?

`src/kernel/drivers/cursor.c` selects the first TOC frame closest to 24 by `(int32_t)subtype`, then copies it into a 576-pixel slot without checking its size; §15 hardens that.

A: (run decided, 2026-11-25) Publish the loader as it is (`closest_nominal_first`, nominal at most `INT32_MAX`, distance below 9999, the selected frame inside the 512 KiB read prefix, fitting the slot and the 48 px save-under buffer, hotspot inside), so the host never certifies a cursor the current kernel would mishandle; §15 switches the published rule to `closest_fitting` in the commit that changes the kernel. The rule is bound to the code by `BEHAVIOUR_PINS` in `scripts/brand_contract.py` (digests of `xcur_parse` and `cursor_init`), so any loader edit refuses generation until the rule is re-derived. Reversal cost: none beyond that §15 item.

## Q66 (08-graphics-ui/TODO-01 §11): may section 11 take one review pass past the 55-pass cap?

A: (operator, 2026-11-25) Yes, once: owner approved one pass past cap to land §11 (pass 56, a round on the staged tree, so the section-commit gate sees review evidence for the staged files); its findings are fixed without another re-review.

## Q67 (00-infrastructure/TODO-12 §2): which model and effort does the mechanics judge use?

A: (operator, 2026-11-28) Opus 5.5 at effort medium (`claude-opus-5-5`, adaptive thinking, the server-side refusal fallback), set in the Conclave judge (`global/mechanics/judge.py` `DEFAULT_MODEL`), called by path from `.conclave/local.toml` `[mechanics] judge`. A use may name another model in its request. Reversal cost: one model string in the judge, or a `model` field on one use's request.

## Q68 (00-infrastructure/TODO-12 §2): the operator's rule refuses a pass while another of the section runs, but the skills documented a wave of three parallel passes; which gives?

The one-pass replay (`scripts/overnight/replay/mechanics/one-pass.json`), with every transcript found, refuses the ten parallel passes of section 74 on 2026-11-28 the rule was written for, and 344 passes in eight other sections (TODO-08 sections 34, 35, 38, 48, 49 and 72, TODO-17 sections 8 and 30) that Claude sessions launched while another pass of theirs ran, following the documented parallel wave. The 12:29 wave has the same shape, so no lock rule refuses it and admits those, and the handover's "a normal section is never refused" cannot hold on this history.

- **A:** one pass of a section at a time on both routes; a wave is three calls one after another (`three-pass-review.md` already says so). About 15 minutes of wall-clock a wave against 5; the passes and their cost are unchanged.
- **B:** lock by section and kind: the documented parallel wave stays; a second pass of the same kind while one runs is refused. The 12:29 wave is not refused; the spiral and design gates cover what section 74 actually did wrong.

A: (operator, 2026-11-29) A: one pass of a section at a time on both routes; a wave is three calls one after another. The one-pass replay criterion was updated to match and its pass is recorded in `.conclave/mechanics.json`, so the gate now refuses. Reversal cost: key the lock in `scripts/codex-dispatch.sh` by section and kind (one line), restore the parallel wave text, and re-record the replay.

## Q69 (00-infrastructure/TODO-12 §2): is the redesign pass a new review kind?

A: (run decided, 2026-11-29) No: it is a `plan` pass whose body opens `Redesign of: <trigger jobId>`, which the dispatcher records as `redesign_of`. The plan lenses already review a design, and a new kind would touch the pin schema, the commit gate and the recorder's kind lists. It counts toward the 55 like every pass. Such a plan, and a hooked design plan after the first, inherit the section start (`inherit_base`) so they never move it. Reversal cost: a `redesign` kind in `.conclave/reviewers.toml` and three kind lists.

## Q70 (00-infrastructure/TODO-12 §2): what happens to the new refusals near the pass cap?

A: (run decided, 2026-11-29) From 52 spent passes (pass_cap - 3) the one-pass, design-gate and spiral refusals log report-only and admit the pass, so the remaining slots go to the existing cap rules exactly as before; at the stamp a staged `Spawned-by` follow-up item naming `design <sha12>` meets the design predicate. Two plan reviews found every reservation scheme could strand a round, so the endgame belongs to one owner. Reversal cost: the `ENDGAME` constant in `scripts/review_gates.py`.

## Q71 (00-infrastructure/TODO-08 §77): how does a review chain end in 20 passes without weakening review?

Measured 2026-11-29: of 197 reviewed sections, 60 took more than 20 passes and 29 more than 40, and in the long chains the worst finding never fell. Every pass reviewed the whole section afresh (2026-11-21), every level blocked (2026-11-21), and nothing was settled, so a chain ended at the cap.

- **A:** prompt only (tell the reviewer the scope).
- **B:** the dispatcher enforces the scope: a later pass counts a P2 or P3 only in its fix range.
- **C:** B plus a 20-pass budget outside the kernel and boot paths, 55 inside.

A: (operator, 2026-11-29) C, with both rules changing: the scope shrinks after the first round and first performance pass, and a P3 is fixed without holding the stamp (`blocking = ["P1", "P2"]`). Kernel and boot passes are scoped in the prompt but not filtered (run decided: a missed P2 there costs a crashed machine). Sections already under review move to the rules from their next pass. Reversal cost: `pass_cap = 55`, `blocking = ["P1", "P2", "P3"]` in `.conclave/reviewers.toml`, and drop the scope block from `scripts/codex-dispatch.sh` (about 40 lines); receipts keep `declared_highest`, so no history is lost.


## Q72 (00-infrastructure/TODO-12 §2 use 4b): when does the worker diff pre-read get built?

Use 4b needs the Claude Orchestrator switch (Claude on main plus three agy worker lanes, decided 2026-11-28), which had not started.

A: (operator, 2026-11-29) After §77 and §78 are reviewed and pushed: the switch and use 4b are the next section, so the review machinery is stable before the run's architecture changes. Reversal cost: none; it only orders work.

## Q73 (00-infrastructure/TODO-11 §15, §82): how much of the lane and runner lifecycle does section 75 take?

Section 75 had three items (bus lock deadline, batch deadline, one tmux inventory). Its seven plan passes found the lifecycle gaps behind them: unbounded runner calls, a start arming after a finished stop, teardown inside the heartbeat's own session, contention read as a foreign bus, and four ways an interrupted `run.sh start` or boot autostart leaves the runner half started or restarts a stopped run.

A: (run decided, 2026-11-30) Section 75 takes the lane lifecycle in `scripts/lanes.py` (one deadline per command, contention distinct from a foreign owner, a kept stop generation, the detached finisher, main acknowledged last, a KILL reserve, the per-command inventory) and bounds the runner's stop. The runner's start and boot recovery are section 82, filed before section 79, which depends on both. Reason: a section is one review unit, and section 75 had already grown from 3 to 7 items. Reversal cost: none (ordering and filing only).

## Q74 (00-infrastructure/TODO-08 §77): how does a pass find its baseline after the post-commit amend replaced the commit's hash?

The post-commit hook amends COUNT.md and README.md's generated regions into each commit, so its hash changes just after it lands. A pass dispatched against the hash in that moment (another session reading HEAD while a `git commit` was still running) named a commit that left history, and the next round reviewed the whole section. Three resolvers were built in turn: a tree comparison, a log of our own written by the hook, and a reader of git's reflog. Each drew a new wave of findings (a regenerated badge region, failed diffs read as equal, paths with spaces, receipts from before the log, the reftable backend, reflog gaps, the primary worktree's log, git versions without --ref-format).

A: (run decided, 2026-11-30) No resolver. The amend runs inside `git commit` (the post-commit hook finishes before the command returns), so a pass dispatched after the commit returns always names the amended commit; a baseline off history reviews the whole section and counts every finding. That costs one pass in a rare cross-session race and can never settle unreviewed code. Three waves on the mechanism meant the mechanism was the problem (CLAUDE.md: remove or replace it). Reversal cost: re-add a resolver (git log -g over every worktree and branch, with old and new taken from one entry), about 60 lines.


## Q75 (00-infrastructure/TODO-11 §16): how do the Claude runner and three agy workers start within the hour, and what is cut to get there?

The operator asked (2026-11-30, 23:15) for the one-Claude plus three-agy-lane system running within the hour, with suites and review rounds cut, "only temporary".

A: (operator direction, 2026-11-30) The switch ships as §79's core: `[lane.main] engine = "claude"`; a worker starts only beside a live runner (`lanes._single_lane_conflict`); `run.sh start` conflicts only with a four-lane writer recorded for main (`run_main_engine_claude`); the runner integrates ready handoffs at its section boundaries (overnight-sequencer SKILL, "Worker lanes"). Temporary sprint cuts until 2026-12-07: review caps 8 / 20 deep / 1 closing (from 20 / 55 / 3; past the cap the open findings still go to a `Spawned-by` section, so nothing is lost), and the control-plane runner suite runs at push only (the pre-commit skip expires by date). Reversal cost: restore the three caps in `.conclave/reviewers.toml` (3 lines); the pre-commit cut ends on its own; the engine flip reverts with `engine = "agy"` and the old model line. Update 2026-12-01 (operator): the review caps are back to 20 / 55 / 3; the pre-commit runner-suite cut still ends on 2026-12-07.

Addendum (operator, 2026-11-30 23:28): the agy workers launch on Gemini 4 Neon at medium effort, the same as the Resolute-SDK Gemini campaign (`agy --model=gemini-4-neon-medium --effort=medium`), not Orchestrator (Neon) with a Hydrogen executor. Each worker's `model` and `effort` in `.conclave/lanes.toml` say so; `lanes.py` passes `--effort` only for a plain model. Reversal cost: set the workers' `model` back to `gemini-pro-orchestrator-neon` and drop `effort` (6 lines).

## Q76 (00-infrastructure/TODO-08 §47): which shell parser do the Bash safety guards use?

Measured 2026-12-01 on 6,162 recorded Bash commands from `tool-history.jsonl` plus the §47 grammar shapes (process-substitution internal separators, heredoc bodies and post-heredoc commands, command/process substitution bodies, `{fd}>` named descriptors, `<<<""`, `>$(...)`, `>$((...))`, and quoted separator targets `> "|"`):

- **A (`section_commit_gate._BashLexer`):** 333.52 ms total (0.054 ms/cmd), pure Python stdlib, zero new dependencies, 10/10 on §47 shapes, O(n) scaling (0.1 ms on a 220 KB pattern, 356 ms on a 420 KB nested case), already maintained in `.claude/hooks/`.
- **B (vendored grammar: `bashlex`, `shfmt`, `tree-sitter-bash`):** unmeasured on the corpus because none of the three is installed in this repository or host (comparison requirement narrowed to the two available in-process parsers plus dependency/maintenance audit). `bashlex` is unmaintained since 2022 and lacks Bash 5 `{fd}>` and `$'...'`; `shfmt` and `tree-sitter-bash` add external binary or C build dependencies. (For reference only, spawning the host's GNU `bash -n -c` syntax check on 200 corpus commands took 414.5 ms / 2.07 ms per command.)
- **C (extended `shlex` token rules in `_codex_dispatch.py`):** 797.12 ms total (0.129 ms/cmd, 2.4x slower than A) and structurally cannot skip heredoc bodies or parse nested substitutions with internal separators without rewriting a bash lexer.

A: (lane-3 decided, 2026-12-01) A: reuse `section_commit_gate._BashLexer` (`_script_tokens` + `_commands`, with `_ProcSub` lexical provenance for unquoted process substitutions) behind `guard_commands()` / `guard_argv_from_lex()` in `.claude/hooks/_codex_dispatch.py`, called by both `attended_repair_guard.py` and `runner_bash_guard.py`. Reversal cost: replace the ~35-line `guard_commands()` adapter in `_codex_dispatch.py` without changing either guard's verdict logic.

## Q77 (01-boot-platform/TODO-03 §25): may the loader read a memory-mapped ACPI PM timer?

Rounds 4, 5 and 6 of the section's main review each found a new way a firmware-named memory-mapped `X_PM_TMR_BLK` could fault on the first read, before any fallback: an address beyond the physical width, an address in an unusable or conventional range, then a page whose descriptor carries `EFI_MEMORY_RP`. The UEFI memory map says nothing about the live page-table mapping, so no check the loader can make proves the read safe.

A: (main decided, 2026-12-01) No. The loader reads the PM timer only through an I/O port: the extended port, else the legacy `PM_TMR_BLK`, else it calibrates against UEFI `Stall`. Every x86 platform that is not hardware-reduced provides the port, and the Stall estimate covers the rest. The memory-map reachability helper is removed. Reversal cost: restore a memory branch in `boot_fadt_pm_timer` plus a firmware-mediated read that can report failure (none exists in UEFI Boot Services for arbitrary MMIO), about 60 lines and a review chain of its own.

## Q82 (watcher, review machinery): who files a section's findings when review ends, and may an older kind run past the cap?

TODO-07 §4 reached 53 of its 55 passes with the last 11 rounds all P1, each fix adding a mechanism the next round faulted. The stamp gate already demanded a `Spawned-by` follow-up past the ceiling, but nothing wrote it, so the writer kept patching; it also dispatched a `re-adversarial` pass, which the cap never counts and `--pass-allowed` admitted.

A: (operator direction 2026-12-02, built by the watcher) The dispatcher files them. A round refused at the cap runs `scripts/review_spawn.py --cap`, which writes the last passes' open P1 and P2 findings as a new section `Section N's open findings` (next free number up to 99, its Implementation Order row in the parent row's shape, plan sync). Every plan, completion or reconciliation pass that returns findings runs `--gaps`, which files each finding (P1 to P3) as a `- [ ]` item in the section while it is open, or in its open follow-up once stamped: no plan foresees everything a complete section needs, and those passes exist to find it. Both are idempotent. A section with any counted pass may no longer dispatch an older kind. Reversal cost: drop three `file_findings` calls in `scripts/codex-dispatch.sh` and the older-kind check in `review_pin.py --pass-allowed`; filed items stay as ordinary roadmap work.

## Q83 (00-infrastructure/TODO-11 §18 to §94): who integrates worker handoffs, and how often does it push?

Measured 2026-12-02 on the lane bus: with three worker lanes a ready handoff took 0.2 to 10 hours to land, 9 of 14 landings needed hand conflict resolution on the runner, and 41 commits waited behind one push because the runner integrates only at its own section boundary. Helper lanes 4 to 8 would multiply that queue.

A: (operator, 2026-12-02) A deterministic script integrates, not a Claude session: `scripts/overnight/integrate.py` lands ready handoffs in batches of up to six from its own worktree, runs the checks the batch's paths call for, pushes once per batch under a push lock shared with the runner, and waits for green CI. Conflicts and red batches go back to the agy worker; review receipts bind to the diff so a clean pick or rebase keeps them, and workers run the whole Astra chain. The runner keeps building its own sections and pushes once per section; it integrates only while no integrator is live. The operator chose this over a second Claude builder session on cost: a green integration spends no session model. Two judge uses go through the Claude API (operator, 2026-12-02): the pre-read of each handoff on Sonnet 5.5 at medium effort and the red-batch culprit on Opus 5.5 at medium, under the judge's daily cap of $8 over all its uses; the judge never resolves a code conflict, because a resolved diff is unreviewed. Reversal cost: stop starting the integrator; the runner's integration step is the fallback and stays.

Revised 2026-12-02 (operator): the judge stays in Conclave-SDK, shared by every repository, instead of moving here, so it can spend the OpenAI and Google credits as well. Conclave-SDK is asked over Heliograph for the daily cap, a key per request and a provider order per use with fallback; TODO-12 §8 is this repository's side. The integrator has its own Anthropic key in its own Console workspace at $120 a month. Reversal cost: none yet; nothing was moved.

Quality bar (operator, 2026-12-02): the integrator must cause no quality loss against the runner integrating by hand. An unknown path takes the strictest tier, a receipt carries only when no later commit touched the handoff's files, a red batch lands nothing, and the integrator goes live only after a shadow trial of at least ten handoffs in which it lands nothing the runner rejected (TODO-11 §18 to §93, the design's quality-bar table).

Revised 2026-12-08 (TODO-11 section 21, main decided): the runner pushes once per section and the integrator once per batch, each watched to green, both under the lane bus push lock (the runner's rebase and push run inside `integrate.py push-lock`). While the integrator is live (its lease `live.json`, held while `admits_new_batch` passes, live while its owner runs or for 900 seconds after) the bus refuses the runner an ordinary ready handoff; handoffs routed back to main stay the runner's. A time lease with no owner check was rejected: one check can run past any fixed window. Reversal: delete the lease and the refusal in `integrate-begin`, and the runner integrates every ready handoff again, one commit.

## Q78 (01-boot-platform/TODO-03 §25): how does the kernel read a firmware table that firmware placed above 4 GiB?

Round 10 of the section's main review added a per-table uncached mapping cache for tables above the 4 GiB boot identity map. Round 11 found five defects in that mechanism (64 slots run out, ACPI NVS mapped uncached beside a cacheable alias, the SMBIOS prefix stopped at the first descriptor) and four readers it never reached (ESRT, MAT, conformance table, DTB, runtime properties): the cache was the wrong layer.

A: (main decided, 2026-12-02) The loader aliases firmware memory into the direct map, the Linux shape: every `EFI_MEMORY_WB` descriptor of type ACPI reclaim or ACPI NVS gets a writable NX alias and runtime-services data a read-only one, after the usable-RAM leaves, which keep priority; it sets `BOOT_CAP_FW_ALIAS`. `firmware_phys_view()` is a pure translation over the memory map (identity below 4 GiB, the alias above, NULL otherwise), and ACPICA's mapper serves aliased spans from the direct map and refuses a part-aliased one, so no page carries two memory types. Runtime services stay on the identity map and are refused unless all of them lies below 4 GiB; their own page table is TODO-03 §26. Reversal cost: one loader function and the cap bit (an older kernel ignores the bit), plus the six readers, which would need another mapping mechanism.

## Q79 (01-boot-platform/TODO-03 §25): what does the loader's fatal path do when the firmware cannot reset the machine?

Round 23 of the section's main review found that a runtime table with no ResetSystem, or a ResetSystem that returns, left the fatal path in a bare HLT loop with the watchdog already off: a machine that hung until someone pulled the power.

A: (main decided, 2026-12-02) The fatal path calls ResetSystem only through a non-NULL pointer and then falls through to a firmware-independent x86 reset: port 0xCF9 (full reset), the keyboard-controller pulse, then a triple fault through an empty IDT, the same chain the kernel's panic reset uses. A `ebs_fail_test=3` seam treats the firmware reset as absent so the `ebs-fail-noreset` matrix leg proves the chain reboots. The post-EBS dwell stays TSC-only (no firmware clock after the first ExitBootServices attempt), and every history append after the watchdog is disarmed uses the clock read just before the disarm. Round 24 also removed the halving of a Stall-derived TSC rate: the rate can only read high, so the measured value never shortens the dwell, while the halving cut an accurate 10 s dwell to 6 s and drew a defect in each of two consecutive rounds. Reversal cost: small; the fallback is one helper and one call site, and dropping it brings the halt back.

## Q80 (01-boot-platform/TODO-03 §25): where does the MAT-ownership check on runtime call targets belong?

Round 24 of section 25 found that the runtime-service call gate in `uefi_runtime.c` accepts a target inside a device page nested in a runtime-code descriptor, while the MAT permission check refuses the same overlap. Rounds 13 to 16 had already found P1s in MAT handling that earlier rounds added, and the lane monitor steered that the next one move out of section 25 rather than be patched there.

A: (main decided, 2026-12-02) Section 26 (runtime services on their own page table) owns it: it already rebuilds how runtime calls reach firmware memory, and the call gate's ownership check is part of that isolation. The item is filed there with the nested-device fixture as its done condition, and section 25 ships without it. Reversal cost: small; moving the item back means one more fix round in section 25.

## Q81 (01-boot-platform/TODO-01 §23 and TODO-03 §25): how does a machine report a refused handoff with its UART suppressed, and which clock does the kernel read at boot?

Round 1 of TODO-01 section 23 found that a refused handoff suppresses serial and then leaves only the generic 0xFE on port 0x80, so the operator cannot tell a stale loader from a corrupted body; round 26 of TODO-03 section 25 found that the kernel still calls firmware GetTime three times at boot, with no watchdog behind any of them.

A: (main decided, 2026-12-02) Each refusal writes its own port 0x80 byte (0xF0 pointer, 0xF1 magic, 0xF2 version, 0xF3 size, 0xF4 body CRC) and `boot_halt` keeps it; the BSP gs:0 self-check halts with 0xF5. The kernel wall clock reads the CMOS RTC and calls GetTime only on a platform with no CMOS, which is Linux's choice on x86; nothing calls GetTime on the boot path of a CMOS machine. SPCR is one rule: an I/O console the loader cannot drive blocks all legacy COM probing. Reversal cost: small; the codes are additive, and the clock order is one function.

Revised 2026-12-02 (round 27 of TODO-03 section 25): GetTime is not called at boot on any platform, and the loader no longer reads it for history timestamps. A failed CMOS read made the no-CMOS fallback reachable on CMOS machines, and the loader's watchdog-bounded read turned a stuck GetTime into a reset loop that also lost the fatal entry. Loader history entries carry 0 ("(no clock)") and are ordered by sequence; the kernel's Phase 3 entry carries the time. A machine with no readable CMOS clock boots with an unsourced wall clock until it is set. The CMOS read is now a coherent two-sample snapshot that fails on a stuck update flag, and the 12-hour decoder keeps the PM flag. A local-time CMOS clock reads as UTC until the basis is known: 02-kernel-core/TODO-08 section 20 owns RealTimeIsUniversal. Reversal cost: one function (restore a watchdog-guarded loader read) and one branch in `wall_clock_init`, both small; the cost of keeping GetTime is a machine that never boots on firmware whose GetTime hangs.

Revised again 2026-12-02 (watcher steer, rounds 25-29): the clock is not part of boot recovery. Recovery history reads no clock on the boot or EBS path (loader 0, ordered by sequence; kernel Phase 3 takes the seeded wall clock only if sourced, no hardware read). The CMOS driver and wall-clock seed are owned by 02-kernel-core/TODO-08 sections 20 and 21. The RTC fixes already committed stay: reverting them would restore GetTime on the boot path and the 12-hour and rollover bugs. Reversal cost: none beyond moving the TODO items back.

## Q85 (09-desktop-shell/TODO-06 §2): is the 4 MiB Argon2i work area reserved at boot or allocated per hash?

Per hash. The lane's design pinned 4 MiB from Phase 2 for the whole uptime; on integration the 96 MiB boot-matrix leg then failed its wallpaper decode (14 MiB contiguous), which passed before the merge. Hashing runs at logon and on a password change only, so `auth_argon2i_compute` now allocates the area, hashes and frees it (Monocypher wipes it first); the try-lock still bounds it to one area at a time and keeps the `AUTH_ERR_BUSY` contract. A failed allocation returns the new `AUTH_ERR_NOMEM` from hash (hash_out untouched) and fails closed in verify. Trade-off: a logon on a badly fragmented machine can fail with NOMEM where a boot reservation would not. Reversal cost: restore the reservation in `auth_init` (about 20 lines) and accept 4 MiB pinned on every machine.

Revised 2026-12-02 (round on 210bb964c): the PMM was not SMP-locked, so a per-hash allocation after SMP could double-allocate. The owning fix landed instead of returning to a boot reservation: every PMM entry point now takes one raw IRQ-off lock (03-memory-concurrency/TODO-03 section 1), which also closes the TLS-expansion race in 02-kernel-core/TODO-11 section 25. Reversal cost: drop the lock (about 40 lines in `pmm.c`) and the runtime allocators race again.

## Q86 (01-boot-platform/TODO-03 §25): with no watchdog, which firmware variable I/O does the loader still do?

Mandatory reads proceed, best-effort writes do not. When SetWatchdogTimer is missing or fails, the loader still reads the anti-rollback floor (the security gate needs it, and refusing would stop every boot on firmware that returns `EFI_UNSUPPORTED` for a timer it does not have), just as it still reads the kernel image and the boot store unbounded. It skips every write that only serves diagnosis: the history append, the BootError repair, and the fault and BootError records (`boot_fatal_may_persist`, now inside `bpp_persist_nvram_fault` and `nvram_write_boot_error`), so post-EBS rollback refusals are shown but not persisted: a floor that cannot be read takes the fatal path and resets, while a confirmed downgrade keeps its refusal screen up and halts until the operator power-cycles; either recurs on the next boot. A missing SetWatchdogTimer entry counts as a failed arm. The BootError read and the malformed crash-log delete are diagnostics too, so they also wait for an armed watchdog. Reversal cost: one predicate per writer; refusing on no watchdog would cost a whole class of firmware.

## Q87 (01-boot-platform/TODO-03 §25): with no watchdog, which firmware calls does the loader still make on its recovery and optional paths?

Only the ones it cannot do without. Q86 settled variable I/O; this extends the same rule to every other optional call. `fw_call_bounded()` (Boot Services intact and a watchdog counting) gates console text, key polling and Stall waits on the fatal screen, the store-rejection notice and the ABI-mismatch screen, Boot Loader Interface publication (reported degraded when skipped) and the informational boot-variable reads (BootCurrent, BootOrder, BootNext, Boot####, BootOptionSupport, OsIndicationsSupported, which keep their zero defaults). Without it the loader uses serial, the direct framebuffer and the TSC, and a wait that a failed Stall cut short finishes only its remaining seconds. ResetSystem is called before ExitBootServices only under a watchdog (the loader's own x86 reset otherwise); after an attempted ExitBootServices no watchdog can be armed, and ResetSystem stays the first choice there because it is the platform's defined reset, UEFI forbids it from returning, and Linux makes the same call; the x86 reset still follows if it returns. Reversal cost: one predicate per call site (`fw_call_bounded`, `boot_fw_reset_allowed`).

Extended 2026-12-03 (round 35): the same gate covers console printing and screen clears everywhere (`efi_print`, `efi_clear_screen`), Stall for TSC calibration (the rate is then unknown), every Boot Loader Interface read and write (one-shots stay pending, the saved timeout and default read as absent, applied once in the two adapters), the F11 probe and the boot menu (the selected entry boots with no menu), and the TCG2 measurement and event log (measurement reads degraded). The firmware's entry selection still reaches the policy, decoded from the image's LoadOptions, which firmware sets to the started option's OptionalData. Reversal cost: the same one predicate per site. The firmware RNG (GetRNG) is skipped the same way, and PCR 4 correlation makes no firmware call when the event log was skipped. Seed-file carryover is skipped the same way, and a failed watchdog refresh ends the bound (the timer may no longer count). Where the framebuffer can render, the ABI-mismatch screen uses it and makes no console call.

Extended 2026-12-03 (round 48): the ESP media-role marker (`role.txt`) is optional I/O for a disk kernel too, not only a UKI; a stall on its directory entry need not repeat on the kernel file, so without a watchdog it is not read and the media role defaults to normal. Reversal cost: one condition.

## Q88 (02-kernel-core/TODO-33 §18): does the PMM take a large contiguous run in one lock hold, or in bounded pieces?

In one hold, after the search has seen the run whole. The search stays chunked (at most 32,768 frames read per hold, nothing claimed). The take re-checks the run and sets it in the same hold, at count / 64 word reads and count / 64 word stores, work in proportion to the memory the caller receives. A piecewise take (round 35) claimed frames it might give back. That made a competing allocation report a false OOM, and the fix for that (waiting for pending claims, round 36) let a higher-priority waiter on one CPU starve the claim's owner. It also left APC_LEVEL callers and PE admission exposed and let a rollback behind a scan's cursor escape. One atomic ownership decision has none of those failure modes. Reversal cost: take_run and a pending-claim protocol with a blocking wait (about 150 lines in pmm.c plus a scheduler wait object). Addendum (round 18): the take rechecks only the part of the run read under earlier holds, finding the last frame taken there so the frames above it stay evidence for the next candidate; a contested request therefore never rereads a run, and a hold does at most one recheck.

Addendum (round 43, 2026-12-03): exhaustion is decided coherently. A failed search that saw a release while its lock was dropped searches again from the hint, up to PMM_SCAN_RESTARTS (2) times; if releases still raced, the last search runs as one hold over the whole interval (one bitmap pass, word skips), so its "no run" is exact. That hold is bounded by the bitmap size and is reached only under release churn. Reversal cost: one constant and one branch in contiguous_scan; the churn test in test_pmm.c fails without the final pass.

## Q89 (01-boot-platform/TODO-03 §25): when the loader cannot record the A/B boot attempt for the selected slot, does it boot anyway or stop?

It stops (boot_fatal "A/B: boot attempt not recorded"), the same fail-closed rule selection already applies when it cannot read both metadata copies. A slot that boots with its attempt unrecorded and then crashes never reaches AB_BOOT_MAX_TRIES, so rollback silently stops working on exactly the disk whose writes are failing; Android A/B (libavb's avb_ab_flow) likewise returns an I/O error rather than booting when it cannot write its metadata. The charge writes through the BlockIO and MediaId selection read from, so the only failures left are real ones: media changed, a copy unreadable, a write or flush error, or the generation counter exhausted. Read-only media is the one exception: no try can ever be written or reset there, so it boots uncounted with a warning. Reversal cost: one call site in efi_main (warn and continue instead of boot_fatal); ab_bl_increment_tries keeps returning its status either way.

Addendum (round 45, 2026-12-03): every A/B stop raises its own code, BOOT_ERR_AB_METADATA (0x001C), instead of the ESP type-GUID code. The charge writes factory defaults only when selection saw both copies all-zero and the reread still is; any other unvalidated reread stops the boot, because defaults would erase tries and a pending rollback. A write-cached device without FlushBlocks is refused before the write. Reversal cost: one constant and the recovery page if the code is folded back; the pristine rule is one condition.

## Q90 (01-boot-platform/TODO-03 §25): when may the loader write the A/B record, and what happens when it may not?

Only with evidence: both GPT headers checksum-valid, so both entry-array extents are known, and the metadata extent misses LBA 0, both headers and both arrays (`ab_meta_write_ok`). Without that evidence the slot is still selected from the record, but no attempt is charged, `ab_meta_lba` is not published (so the kernel does no mark-good) and the boot is uncounted with a warning. This replaces four rounds (45 to 48) of guessing where an unreadable copy's array lies: a guess was reopened every round, an exact extent cannot be. Windows and libavb likewise refuse to write boot metadata through a partition table they could not fully validate. Reversal cost: small, one predicate and one publish branch in efi_main.

## Q91 (01-boot-platform/TODO-03 §25): what do the loader and the kernel do with a GPT they cannot fully use?

Both apply one rule (`ab_gpt_extents_ok`, `AB_GPT_MAX_USED` in `include/boot/ab_boot_metadata.h`): a copy with an entry outside the usable range or two used entries sharing a block is invalid; a copy with more than 32 used entries, more than 1024 entries, entries over 4 KiB or an array over 1 MiB is unsupported, never "corrupt". The kernel rebuilds a primary only when it was read in full and proven wrong and its header (if checksum-valid) names the backup's map (same disk GUID, usable range, array geometry and array CRC); a primary that is unreadable after one retry, unsupported, or naming another map leaves the backup's partitions registered without a write path, so every filesystem mounts them read-only. The loader stops an A/B boot on any unsupported copy ("partition table beyond supported limits") rather than select from the other copy or charge a slot whose root the kernel would not register. The block-device and partition registries grow with memory (`grow_table`, round 51), so no number of earlier disks can crowd out the boot disk's partitions: a fixed ceiling, 16 and then 1024, was found exhaustible twice, so the ceiling was removed rather than raised. A partition also never publishes a write path its parent lacks. Linux and Windows both treat unknown GPT geometry as no-write. Reversal cost: small, one shared predicate, one status, the registries' grow table and the missing write callback; raising the 32-partition limit needs `struct gpt_table` off the stack.

## Q92 (01-boot-platform/TODO-03 §25): how does the VirtIO block driver recover a timed-out request, and what happened to its stripe set?

Decision (round 51, 2026-12-03): one request is in flight per VirtIO block device, owned by one thread through a re-entrant device gate (`virtio_blk_queue_enter`). A timeout is recovered while the owner still holds the gate and its stack buffers: the queue is reset (F_RING_RESET, complete only when queue_reset reads 0, VirtIO 1.2 section 4.1.4.3), or, when that is absent or does not complete, the device is fenced (PCI Bus Master Enable cleared first, so no DMA reaches the owner's buffers even if the status reset is never acknowledged) and taken offline. Recovery never re-initialises the device on the failing stack (round 52): a re-probe that can itself time out would recurse, so bringing an offline device back is a hot-plug rescan, not a timeout path. F_RING_PACKED is declined until every submitter uses the packed ring. An event wakeup rechecks the used ring, so a signal left by an earlier request cannot complete the next one. Multi-queue concurrency is 05-storage TODO-01's to add on top of this, and needs per-queue quiesce. The opt-in VirtIO-internal stripe set was removed: it programmed member features through the primary's configuration window, freed descriptors on timeout, bypassed the primary's prefetch cache and published capacity that was not whole stripe rows. Striped and spanned volumes belong in the volume manager above `blkdev` (05-storage TODO-03, item "Striped and spanned volumes in the volume manager"), where they work for any driver. Reversal cost: per-queue gates mean per-queue reset and an owner table for in-flight requests (about a day); restoring the stripe set means reimplementing it at the blkdev layer anyway.

## Q93 (01-boot-platform/TODO-03 §25): what does IXFS do at mount with a journal that holds an unreplayed interval?

Decision (round 53, 2026-12-03): it does not replay. `ixfs_journal_recover` checks the header and bounds; head == tail is clean, and any other interval is logged, left exactly as found and the mount falls back to read-only. Two review waves found defects in the committed-only replay added in round 52 (bitmap loaded before replay, records skipped, the superblock target filtered, the 16-byte tail, the interval retired before the home writes were durable), all inside a mechanism whose records hold 4080 of 4096 bytes and so cannot rebuild a block. This kernel's writer only ever publishes empty intervals, so the refusal costs nothing on its own volumes and keeps a foreign or damaged journal as evidence. Reversal cost: none to code beyond re-adding replay; the real fix, whole-block redo records with a writer that publishes and flushes the interval before the home writes, is owned by `05-storage-filesystems/TODO-06` section 1 (WAL journal item).

## Q94 (01-boot-platform/TODO-03 §25): are IXFS snapshots offered while blocks have no ownership model?

No. Decision (round 54, 2026-12-03): `ixfs_snapshot_create`, `ixfs_snapshot_restore` and `ixfs_snapshot_delete` refuse (return -1, log at INFO), and a volume whose superblock count or snapshot table records a snapshot mounts read-only. Four review rounds found the same class in different places: a block's refcount started at 1 from the bitmap, so a truncate or unlink freed blocks a snapshot still held, the backup run and its reservation were not durable before the snapshot was published, a flush failure was ignored, and a restore replaced the inode table piecewise. Each patch moved the defect; the mechanism (refcounts derived from allocation state and fixed up per caller) was the cause, so it was removed rather than patched again (`ixfs_alloc_run` and the `_held` bodies are gone). Copy-on-write of a block whose refcount is above 1 stays, since it is only reachable from a volume that already carries snapshots, which now mounts read-only. Owner of the real model: 05-storage TODO-06 §1 "CoW + snapshots" (live reference from allocation, release on truncate and unlink, durable backup before publication, staged restore, crash test). Reversal cost: restore the deleted bodies from 9ea6ded05 (about 250 lines) and lift the read-only rule; nothing on disk changes, since no shipped image carries a snapshot.

## Q95 (05-storage-filesystems/TODO-07 §17): where are storage findings reviewed once a boot section's review reaches them?

A: (watcher steer, 10:22 and again 11:16, 2026-12-03) In the storage TODO that owns each piece, never in the boot or relocation section whose review met it. IXFS write, truncate, snapshot, checksum and mount durability: 05-storage-filesystems TODO-07 section 17. Boot-disk volume identity (BlackBox X:, the GPT read-only attribute, misplaced GPT headers): 05-storage-filesystems TODO-03 section 9. VirtIO-blk offline state: 04-drivers-hardware TODO-13 section 11. The batched fix commits put this code in the fix ranges of TODO-33 section 18 and TODO-01 section 23, so both chains reported the same storage findings round after round; from now on those sections' passes name their own paths, storage commits carry the storage section's name, and 00-infrastructure TODO-08 section 96 tracks the batching cause. The staged check accepts a Spawned-by line only within one file, so each storage section is `root` with an Origin line, and 01-boot-platform TODO-03 section 27 carries section 25's findings to these owners. The fixes already on main stay (each has a regression test). Reversal cost: move the three sections' items back into the boot sections and re-review there, about one wave per section.

## Q96 (01-boot-platform/TODO-01 §23): what does the loader do when firmware hands off in five-level paging, and how does it reach the kernel when its own image lies above 4 GiB?

A: (run decided, 2026-12-03, on the section 23 round 34 findings) The handoff runs from a trampoline (`src/boot/uefi/handoff.asm`) copied into one EfiLoaderCode page below 4 GiB: it disables interrupts, moves to the reserved kernel boot stack, loads CR3, checks the direct map, reports on the UART and calls the kernel, so no loader instruction runs once the loader's page tables are live and the image may sit anywhere. Firmware that leaves CR4.LA57 set is refused before ExitBootServices with a visible reason, because the loader's root is four-level and the CPU would read it as a PML5; the mode change belongs to 02-kernel-core TODO-33 section 8, which replaces the refusal. Industry practice: Linux and GRUB both leave the firmware's stack and tables through a low trampoline; Linux performs the 5-to-4-level switch there too. Reversal cost: the trampoline is one page and about 90 lines of assembly with a mirrored argument block; going back means returning to the in-image continuation and losing boots on firmware that loads the loader above 4 GiB. Lifting the refusal is section 8's work.

## Q97 (10-platform-services/TODO-07 §4): does the PE loader refuse a section that asks for both write and execute?

A: (run decided, 2026-12-03, on the section 4 late plan pass) No. A section whose Characteristics set both MEM_WRITE and MEM_EXECUTE is mapped writable and executable, as Windows maps it (PAGE_EXECUTE_READWRITE): UPX and other packers ship exactly such sections, and refusing them would refuse real Win32 programs Windows runs. The kernel's own W^X rule covers kernel text and firmware runtime regions, not user images. Refusing write-plus-execute user mappings belongs to a per-process mitigation (the Windows ProhibitDynamicCode policy), which ships with its enforcement in 02-kernel-core TODO-21 section 11 (the DEP/ASLR/CFG flags item), not as a loader default. Reversal cost: one check in `pe_preflight` plus the policy flag it would read; no format or ABI change.

## Q98 (01-boot-platform/TODO-01 §23): in what order does the loader take memory while it loads the kernel?

A: (watcher direction, 2026-12-03, after rounds 39 to 43 each found a P1 in the grown-map placement) The Linux EFI stub's order. The kernel's PT_LOAD pages are claimed by address (AllocateAddress, all or none) as soon as its headers are read; only then are the file buffer (AllocateAnyPages) and any memory map copy (a firmware-placed page run sized from GetMemoryMap and grown on EFI_BUFFER_TOO_SMALL) allocated, so neither can land on the kernel and no placement search is needed. The destination policy runs only when the claim is refused, to name what holds the pages; otherwise the verified file's segments must be exactly the claimed ones. Reversal cost: restoring boot_span_place and the grown-map keep list from 321aeeef4 (about 150 lines) and reopening the five P1 classes they carried.

## Q99 (10-platform-services/TODO-07 §4): how long may an imported function name be, and how is the import walk kept linear?

A: (run decided, 2026-12-03, on the section 4 rounds on 321aeeef4 and 40957ec0f) As long as the image allows: the Windows loader sets no limit, and a cap refused images Windows loads. DLL names keep the 4,096-character limit (at most 64 are read). The walk is linear because it keeps one bit per name byte read, in single 4 KiB pages taken only as it reaches each 32 KiB of image, and reads each byte once; an IAT slot over a byte read as a name is refused, so a name once found terminated stays so. Reversal cost: restoring the per-walk name budget and memo (about 60 lines), which refused valid images that share long records.

## Q100 (01-boot-platform/TODO-01 §23): how does the loader read the memory map, and what does ExitBootServices retry with?

A: (watcher direction, 2026-12-03, after round 44 found three P1s in the grown map that Q98 kept) The standard shape, with no grown map, rooms or free-list union. Every map the loader reads is one pool fetch: GetMemoryMap with size 0 for the byte count, AllocatePool(EfiLoaderData) that plus descriptor headroom (boot_mmap_capacity), fetch, and loop only on EFI_BUFFER_TOO_SMALL (get_memory_map). The PT_LOAD destination check (only when the kernel's pages could not be claimed) and the low allocator for the boot stack and handoff page read the map that way; the low allocator takes the highest run inside one free descriptor, lets AllocateAddress decide, and after a refusal reads the map again offering only runs below the refused one. ExitBootServices retries only on EFI_INVALID_PARAMETER, reading the map again into the same buffer with no allocation in between, up to 4 attempts. The kernel copies the map from boot_info as before. Reversal cost: restoring the room machinery (about 400 lines of loader and header code and its tests), which three review rounds each found a P1 in; a buffer or run that spans two free descriptors is not offered, as in the Linux EFI stub.

Update (2026-12-03, closing performance pass): the headroom is 88 descriptors counted at the largest accepted stride (4096 bytes, 352 KiB), not 4096 bytes, because a byte count sized for 48-byte descriptors left four spare at a 1024-byte stride and halted before the first attempt. The handoff maps are derived once from the snapshot ExitBootServices accepts. Reversal cost: one constant.

## Q101 (01-boot-platform/TODO-01 §23): how does the loader place the boot stack and handoff page below 4 GiB?

A: (watcher direction, 2026-12-03, after rounds 45 and 46 found P1s in two hand-written low allocators) The firmware places them: one AllocatePages(AllocateMaxAddress) at 0xFFFFFFFF, after the kernel's pages are claimed, so it cannot hand out the kernel's pages or the map buffer, and framebuffers are MMIO it never allocates as conventional memory. No map is read, no run is searched for and nothing is held back. One check stays: a run in the low 1 MiB, the kernel image or the user page-table window (a stack there would vanish under the first user CR3) is given back and the boot halts naming the address, rather than being retried. The map has one buffer (watcher direction, round 50): it is sized once with 4 KiB of slack, the last read before ExitBootServices must leave eight spare descriptors in it or the boot halts with the reason, and the retry rereads into it with GetMemoryMap alone, the only call UEFI 2.8 section 7.4.6 allows there; a map that outgrows it halts. The regrow path (refetch into a larger pool, from UEFI 2.9) is deleted: every round from 39 to 49 found a P1 in map placement or growth. Reversal cost: restoring a picker, a hold-and-retry list or a regrow path (about 60 lines each), which drew P1s every round.

## Q102 (01-boot-platform/TODO-01 §23): does the boot console honour the SPCR flow-control byte?

A: (2026-12-03, round 53) Not yet: every transmitter sends on THRE alone, as Linux earlycon does. Round 52 added a CTS wait to the loader and the kernel's ordinary path, and round 53 found three P2s in that partial mechanism (a CTS pause latched the kernel's wedge, the trampoline and the emergency path ignored it, DCD and XON/XOFF were dropped), so it was removed rather than patched, with two passes left before the section's cap. Complete flow control (all three modes, every transmitter, backpressure distinct from a wedge, the requirement in the `_serial_pad` byte) is filed in 04-drivers-hardware/TODO-20 section 2. Reversal cost: that section's work, about 150 lines across the loader, the trampoline and serial.c.

## Q103 (02-kernel-core/TODO-33 §7): what does the page-table cast lint (Check 45) judge?

A: (run decision, 2026-12-04, after review rounds 2 to 6) The cast's own operand, by its tokens only: a masked entry (`PTE_ADDR_MASK`) or CR3 (a call or name containing `cr3`), in any cast spelling and in either branch of a conditional, with other helpers' arguments opaque. Not judged: a physical value that reaches a cast through a local, helper, macro or struct, and an entry read by indexing a page-table view. Both need types or data flow. A per-function dataflow layer (rounds 2 to 4) and then a view-type layer (rounds 4 to 6) each drew most of the next round's findings in their own code, so both were removed rather than patched (the Q39 shape: a text reader without a compiler front end guards honest direct forms). The class is closed at run time: once the identity map is retired (TODO-33 §5, with the identity-map-disabled walker test in §7), any dereference of a physical address faults whatever path it took. The type layer owns the class next: TODO-33 §19 makes page-table entries and CR3 distinct types so a raw pointer cast fails to compile (watcher steer 2026-12-04, taken), and Check 45 stays frozen at this contract as a backstop until then; a review finding about a cast spelling that does not occur in the tree is a rejected class (the Q39 threat model). Reversal cost: both layers are in history (28e442e75, 81b793caf); §19 is one type change across vmm.c, swap.c and the tests.

## Q104 (00-infrastructure/TODO-11 §18): how does a worker's review chain reach main, and who owns the section once it is handed off?

A: (run decision, 2026-12-04, across 20 review rounds and 3 closing passes) Nine choices, each the more reversible or the industry-standard one. (1) A pass carries to the integrated range only when that range makes exactly the change the pass reviewed: every touched path from the same blob to the same blob (`review_pin.same_transition`), not a patch-id, which ignores whitespace and context that a conflict resolution changes. (2) The import takes the chain as one unit (plan, round, performance, final pass); a pass that does not carry sends the whole section to main's own chain, never a partial credit. (3) A handoff at its pass cap carries no chain: main's stamp gate reads none of the worker's spend, so main reviews it on its own budget. (4) A job counts once, by its id, wherever it was published again. (5) Main stamps each handed-off section at its own integrated tip. (6) Review ownership moves with the handoff: the dispatcher asks `lane_bus.py review-admit` under the section lock and refuses a worker pass on a handed-off section until a fix request returns it. (7) The section lock has a `.hold` twin that every pass holds shared for its life and a handoff or import takes exclusive first, so neither starts beside the other on any tree. (8) A repair or fix base is the placed head of an imported receipt, not the worker's head (`review_pin.placed_head`). (9) A worker's filings leave `todo/implementation-plan.md` to main, which syncs it at the stamp. The open findings after the cap are in §97. Reversal cost: (1) to patch-id is one function and its tests; (2) to per-pass credit is the import loop and the stamp gate's reader; (6) and (7) are the dispatcher's lock block and review-admit, about 120 lines; the rest are single helpers.

## Q105 (00-infrastructure/TODO-11 §19): which paths are the boot path, and who reads the list?

A: (run decision, 2026-12-04) One list, `BOOT_PATHS` in `scripts/overnight/verify_tier.py`: the whole kernel and boot surface (`src/boot/`, `src/kernel/`, `src/libc/`, `include/kernel/`, `include/boot/`, `resources/boot/`, the secure-boot keys and shim) plus what only the smoke matrix exercises (the UKI packer, ESP staging and signing, the smoke verdict helpers and their baseline). The post-commit smoke hook fires on `product` or `boot` (never narrower than its old `src/` trigger), and the commit gate's step 16 and the section manifest read the same list instead of their 13-entry copies. That makes step 16 stricter (every kernel source needs the fresh smoke log); the hook's own record shows the narrow list missed two boot breaks, and a smoke run costs seconds. A path no rule names is `boot`. Reversal cost: restoring a narrow list is one tuple in `verify_tier.py`; the readers stay as they are. Round 1 (2026-12-04): step 16's evidence is now the green smoke receipt alone (`receipts.py`, recorded only by a passing `test-smoke.sh`), bound to the build inputs, the boot-tier files outside them, the toolchain and the built kernel and loader; the fresh-log-with-markers fallback is gone because a run that failed after printing its markers passed it. The receipt does not fingerprint `build/system-disk.img`: every boot writes to that disk, so a receipt bound to it would never be valid again (the reviewer's suggestion, rejected for that reason). Reversal cost: restoring the log fallback is one branch in `_step16_smoke_check`. Round 2: the receipt's membership is `verify_tier.is_boot` itself (an unclassified path counts), every receipt input that is unstaged or untracked refuses step 16 (a companion config left out of the commit included), the J1 smoke verdict carries `smoke_input_key` so a rollover cannot certify a helper edited after the smoke, a committed tree whose classifier fails to load counts every path as boot rather than borrowing the hook tree's rules, and `verify_tier --run --range` needs a clean checkout of the tip (the integrator's own worktree, reset each cycle, per the design). Reversal cost: each is one predicate or one comparison. Round 3: `abi/` is a build input (its generated contract header is compiled into the kernel), the control-plane suite is owed whatever tier the changed paths make, the review capture classifies with the reviewed tree's own classifier (`.claude/hooks/_tree_modules.py`, shared with the gate), a section that renames or deletes a boot config binds its review (rename partners in review scope join the evidence set; a deletion binds as `deleted`), and the manifest classifies tracked root files and proposed paths. Reversal cost: one list entry, one branch move, one loader. Round 4 (redesign, the convergent-review rule): rounds 2 and 3 carried boot configs, their rename partners and their deletions into the received-review fallback's per-path evidence set, and round 4 found three defects in that mechanism alone (a kernel source rename it broke, a product-tier rename destination it left unbound, a deletion its history branch could not read). It is removed: the fallback binds staged source content as it always did, and boot-tier paths, renames and deletions are bound by the reviewer pin's round receipt, which records the whole staged index (`index_tree`). A config-only section under the older review kinds has no fallback binding and uses the documented opt-out. Round 4 also widened the receipt to every product- and boot-tier path (packers, installed test manifests), and the manifest reads any path-shaped token. Reversal cost: restoring the per-path binding is the round 3 diff plus the three fixes round 4 asked for. Round 5: the build input key also fingerprints every product-tier path outside the build input paths, so a saved matrix image is not reused over a later packer or test-manifest edit; this rebuilds after an edit to a product-tier script such as `scripts/test.sh`, which costs one incremental build. Reversal cost: one line in `build_input_key`. Round 6: the build key covers the boot tier too (the ESP staging and signing scripts, the keys and the shim are read when the disk image is built), which made the separate smoke input key a second fingerprint of the same files, so it is removed; `record-smoke` now refuses unless the build receipt, written by `build.sh` before the image boots, still matches the tree, so an edit saved while the guest runs is never receipted. An edit to a smoke script now asks for a rebuild, one incremental build. Reversal cost: restoring `smoke_input_key` is the round 5 code; the admission check is one call. Round 7: the build key is one map of working-tree blob hashes (the index blob for an unchanged file, a fresh hash for a changed or untracked one), so staging the bytes a build or smoke already covered keeps its receipt; it adds the signing identity (whether `keys/MOK.key` exists, never its bytes, and the certificate's hash), because the key is git-ignored and the build branches on it. `build.sh` takes the key before it builds and `record-build --expect` refuses if it moved; `run-artifact.sh` keeps a J1 leg's start key and the rollover refuses a leg whose inputs moved while it ran. Reversal cost: the old key function is in git history; the two admission checks are one comparison each. Round 8: the build identity carries the kernel flavor (`KERNEL_TESTS`, default on, and `KERNEL_UBSAN`, default the flavor, read from the environment as `build.sh` does), `build.sh` withdraws the previous receipt (`receipts.py begin-build`) before it builds, so a refused record leaves nothing naming the new image, and `record-rollover` validates the legs and writes all three receipts against one sampled key. Reversal cost: one field, one unlink, one parameter. Round 9: the flavor list was the wrong shape (EXCEPT_TELEMETRY was the next knob it missed), so the build identity now reads every `NAME ?= value` line of the Makefile and takes each knob's environment value or its resolved default (`$(OTHER)` resolved, a branch-assigned default left to the knobs it depends on); a new knob is covered with no edit. `record-suite` needs the build receipt and takes `--expect` (test.sh passes the key of the image it boots), the rollover keeps the image it validated for the smoke receipt, and `build.sh` stops when `begin-build` cannot withdraw the old receipt (exit 3). Reversal cost: the knob reader is one function; the rest are single comparisons. Round 10 (redesign, convergent-review rule: rounds 9 and 10 found their defects in the admission checks rounds 8 and 9 added): a receipt no longer recomputes the key when the guest finishes and refuses when it moved; `receipts.py snapshot` gives the build key and image key of the build in build/ when the runner chooses the image to boot, and `record-suite --booted` / `record-smoke --booted` write exactly those, so an edit or rebuild during the boot leaves a receipt for the old identity that the check refuses, with no window to close. test.sh, test-smoke.sh and the rollover use it; the `--expect` admission on suite and smoke is removed. The identity also takes every name the Makefile reads but never assigns (KERNEL_EXTRA_CFLAGS), less make's own variables, the test target's SUITE and QUIET, and SOURCE_DATE_EPOCH, which build.sh derives from the tree. `build.sh` builds only once `build/build-receipt.json` is confirmed gone, and a refusal writes `=== BUILD FAILED ===` as the last log line. Reversal cost: the snapshot plumbing is three call sites; the round 9 code is in git history. The watcher's steer the same day (bind the receipt to the artifact hash and the tree hash taken before the build, re-hash both when read, drop hand-kept fields) is what this shape does: the image key is the artifact hash, the snapshot is taken before boot and the check re-hashes both. One part is not taken: a hash of the whole tree would change with the TODO and docs edits every section commit makes after its smoke, so every section commit would refuse its own smoke; the tree side stays scoped by verify_tier's tiers, the one classifier the gates already use, and the build configuration is read from the Makefile, not kept by hand. Reversal cost: widening `_worktree_blob_map`'s member to every path is one line. Round 11: the rollover writes no receipt; it requires the build, suite `all` and smoke receipts the legs themselves wrote (each naming what it built or booted) to cover the current tree and image, so a rebuild between the boot and the J1 wrapper's exit can no longer be receipted; the J1 verdict no longer carries an image key. test.sh names its suite receipt by the `SUITE=` category it ran, else `all`, and records none for a `UTEST_FILTER` run. The Makefile's flavor stamp carries `KERNEL_EXTRA_CFLAGS`, so changing the flags recompiles every object; this costs one full kernel rebuild the first time the new stamp line is written. Verified end to end on the tree: `test.sh SUITE=mm` recorded `mm` and left `all` missing, and `test-smoke.sh` recorded a smoke receipt that check-smoke accepts. Reversal cost: the rollover's old writes are in git history; the stamp is one field. Round 12: the suite receipt is named by `receipts.py suite-scope` from what the guest was told (test.sh's SUITE= or UTEST_FILTER=, else the source boot.conf's test_suite= and utest_filter=, which the patcher carries into the image) and is written to `$PROJECT`, the checkout that booted; the knob scan also reads the Makefiles the top-level Makefile runs with `$(MAKE) -C`, so the loader's EXTRA_CFLAGS is in the identity, and the loader sub-make gained a flags stamp every object depends on, with the outer EFI target depending on an EXTRA_CFLAGS stamp (measured: a flag change recompiles all 9 loader objects, an unchanged make compiles none); the post-commit boot smoke now runs, not skips, when git cannot list the commit. Reversal cost: each is a few lines. Round 13: test.sh reads the boot.conf back out of the image right after patching it (`mtype`) and `receipts.py suite-scope BOOT_CONF_FILE` names the receipt from it with the loader's lexer rules (blanks inside a key dropped, blanks around `=` and a `#` tail trimmed, an empty value leaving the earlier one, an unknown suite name meaning every category), so an edit to the source file while the guest runs cannot rename the evidence, and a read-back failure records nothing; the post-commit smoke lists HEAD against its first parent, so a merge's second-parent kernel change is seen; the loader's flags stamp lives beside the objects every OUTDIR shares (`src/boot/uefi/.uefi-cflags.stamp`, ignored), so an A/B/A build with different flags recompiles. Reversal cost: a few lines each. Round 14 (redesign, convergent-review rule: rounds 12 to 14 each found the host's re-derivation of the guest's test selection wrong in a new way: a CR in boot.conf, test_usermode_skip, the source file changing mid-run): the kernel now states what it runs. `boot_tests_run()` logs one line once boot.conf is parsed and every skip knob applied, `TEST-SCOPE: suite=<category|all> kernel=<run|skipped> utest=<all|filtered|skipped>` (`test_scope_format`, unit-tested in the harness suite, its control verified), and `receipts.py suite-scope GUEST_LOG` names the suite receipt from that line alone: the suite when both halves ran unfiltered, nothing otherwise, nothing for a log with no line or two. The boot.conf parser and the image read-back are removed. The suite receipt moved to `.claude/state/suite-receipts.json`, because the J1 smoke leg's `build.sh clean` removed `build/` and with it the test leg's evidence (verified: a full suite then a cleaning smoke leaves both receipts valid); test.sh publishes it from the cleanup handler after boot.conf is restored, so a run the restore turns red publishes nothing. Reversal cost: the line is one klog call and one formatter; the host parser is one function; the path is one line. Round 15: the TEST-SCOPE line is logged before the launcher starts, so `suite-scope` also takes test.sh's verdict that the launcher completed a framed run (`HAS_UTEST` and `FRAME_COMPLETE_RUN`) and names no receipt without it; the verify ci-parity leg runs `CI_PARITY=1 TIMEOUT=300 bash scripts/test.sh QUIET=1`, as `build.yml` does, since TCG overruns the 60 s default. Reversal cost: one argument; one command line. Round 16: a run whose guest announced the launcher (`TEST-SCOPE ... utest=all`) and completed no framed launcher run now fails (`receipts.py launcher-check`, counted as a user-mode failure), instead of exiting 0 as kernel-only, so the parity leg cannot pass without the user-mode half; a log with no scope line asks nothing. The section manifest drops named paths git ignores and does not track (`build/todo-cache.json`), so a tooling section no longer requires the boot gates; a proposed path no rule ignores still does. The loader stamp test reads the production Makefile's dependencies from make's database. Reversal cost: one check in test.sh; one set difference; one test. Round 17: the launcher opens its frame before it applies a filter, so `utest=filtered` owes a completed framed run as `utest=all` does (`launcher_announced`); the host poll asks `receipts.py launcher-announced` before it lets the kernel summary end the run, since the scope line is logged before the kernel sweep and the launcher starts after it; the section manifest drops named tokens that are local git refs and not worktree paths (`origin/main`). Reversal cost: one comparison; one poll check; one set difference. Round 18: `verify_tier.canonical` normalises every path once (`scripts/../src/a.c` is `src/a.c`); the CLI refuses a path outside the repository and `tier_of` reads one as boot, so a spelling can no longer drop the build, parity or smoke checks. The poll's scope read is `utest_scope_poll`, bounded by the remaining time, and only a confirmed absence (exit 1) lets the kernel summary end the poll; an unreadable log (exit 3), a timeout or a crash polls again until the deadline. Reversal cost: one function each. Performance pass (pass 21; the cap left only closing passes): `verify_tier --run` takes `--budget` (default four hours) and runs each check in its own process group, stopped TERM then KILL when the budget is spent; the poll samples guest liveness before each scan and ends the wait for an announced launcher once the guest has exited, and the scope read gets only the time the frame scan left; `QEMU_TIMEOUT` and `TODO_GRAPH_MD` leave the build key; the lint leg skips Checks 30 and 37, which the site and plan legs run in full; the changed-path listing is written only for a tooling leg and removed after; the post-commit hook resolves HEAD's parent once; the manifest asks git for refs only when a named token is missing from the tree. The rest of that pass's findings (an incremental scope parser, step 16 inside the gate's deadline controller, post-commit receipt reuse, one disk build per product verify, one rollover key, snapshot hashing, the signature's second index read) are filed in the cap follow-up, [section 98](00-infrastructure/TODO-11-lanes-and-integration.md#23-integration-check-scope-path-equivalence-stalled-checks-and-guest-locks), with the three P3s of that pass. Reversal cost: each is one function or one argument. Completion pass (pass 22): the build key takes variable assignments MAKEFLAGS carries over the environment, as make does, so `MAKEFLAGS=KERNEL_TESTS=off` keys the release flavor it builds; a budget expiry sends TERM to the check's group and gives the whole group (not only its leader) the grace period before KILL, so a supervisor such as run_all.py still stops the workers it runs in sessions of their own; `--budget` counts from CLI entry, so range discovery and planning spend it, and the plan is built once; the tooling guide and the integrator design describe the tiers as `verify_tier.py` classifies them. Reversal cost: one function each. A real docs-tier run of `verify_tier.py --run` then failed its lint leg on the row `review_spawn.py` had just filed (Check 17, unaligned columns): the spawner now aligns the file's tables with `format-md-tables.py`'s own renderer (`align_lines`) before it publishes, with a red-checked test. Stamp (pass 22): the reconciliation was refused because every section 92 receipt recorded the post-commit stat refreshes (`README.md`, `docs/test-coverage/coverage.*`) as uncommitted; as section 91 did, the section is stamped at the cap and section 98 owns the owed reconciliation and that receipt gap. Reversal cost: run the reconciliation once section 98 lands.

## Q106 (00-infrastructure/TODO-12 §5, §93): which section follows section 92's stamp?

A: (operator decision 2026-12-04, relayed by the watcher) Section 81, the spiral detector's threshold, is built before section 93. It gained two rules (`ff37349c9`): a plateau (three rounds without a fall in blocking findings refuse the next round; section 92's replay held at 2 to 4 P2 from round 7 to 18 and must stop by round 9) and how a chain stops (a `Redesign of:` plan names the mechanism it replaces, the class it kept producing and a regression for that class; a repeat after the redesign files a `Spawned-by` follow-up, not a second redesign). Section 93's row now depends on section 81. Reversal cost: none to the code; the order of two plan rows. Before section 81 starts, CI's tooling pack on `d9fd4918f` was red with two section 92 regressions the push gates do not run (Q40): five flavor-stamp checks still expected the stamp without its `extra=` field, and in the harness path the commit gate passed a commit unjudged when `_tree_modules.py` could not load, because signature detection now loads the boot-path classifier through it. The checks now read `extra=`, and `_dependency_issue` refuses without `_tree_modules`, with a red-checked test; both are filed done in section 98.

## Q107 (00-infrastructure/TODO-12 §5, §9): when does the spiral detector stop a chain, and when may a stopped chain end with nothing filed?

A: (run decision, 2026-12-04, building the operator's three rules of Q106) The detector stops a chain on two consecutive fixes landing one finding class (a finding in lines the last fix added that repeats a finding in lines the fix before added), or on three rounds without a fall in blocking findings, counted from the last clean round. Its replay passed and it acts: the held-out set (the five spirals the watcher steered, old TODO-08 section 92 by round 9, which it stopped at round 3) all stop, the five short converging chains stay quiet, and every attributable wave is decided once absolute paths from the old checkout are read by their repository suffix. Dropping nit-picking is a separate use, `smart-exit`, because its replay failed: the judge ended neither TODO-08 section 34 wave the operator ruled contrived in Q39 (one finding of each called a mechanism defect), though it called none of five real findings nit-picking. Until section 9 makes it pass, a would-be end is logged as `would_end` and its nit findings are filed, which is the behaviour before the rule. Replay labels carry their record and change only on a newly found record: the TODO-33 section 7 rounds 11 and 12 were pinned as nit-picking and are real, because the watcher's 03:53 steer filed them under TODO-33 section 19, a redesign. Reversing: drop the `spiral-detector` entry from `.conclave/mechanics.json` (the detector reports only again); `smart-exit` acts once its replay is recorded.

## Q108 (00-infrastructure/TODO-12 §5): does a recorded stop still count after the history it was recorded on is rewritten?

A: (run decision, 2026-12-04, round 3 of the spiral detector's threshold) Yes: every recorded stop counts, on whatever history. Round 2 filtered stops by ancestry in dispatch, filing and the stamp; round 3 found three ways the filters disagreed (an abandoned plateau recreated at dispatch, an abandoned redesign plan discharging a stop that survived, a dropped replacement round), all in that new code, so the filter was removed rather than patched (CLAUDE.md: two waves finding bugs in the last fix's code mean the mechanism is replaced). A stop is never dropped, so no finding it obliges is lost, and filing and the stamp read one list (`review_spawn.stop_findings`). Ancestry is kept in one place only: the one replacement round on a commit that a stop raised on uncommitted changes admits counts only on this history. Cost: after a rebase, a stop from the old history still holds the section until its findings are filed. Reversal cost: small (one `keep` filter in `review_pin.active_stop` and `stop_obligations`), but it brings back the disagreement class. Round 4 found the same class in the one replacement round that remained, so it went too: at the stamp, a stopped chain's round evidence is the recorded stop itself, on whatever tree or history its round read (the dispatcher refuses every later round), while the performance and last passes still read the candidate and every finding the stop obliges is filed. A redesign plan that cleared a stop counts on any history too, by the same rule. The redesign plan pass then removed the legacy path for a stop with no recorded findings: the ledger was born with them (448b1350f) and its only record carries them, so no such stop exists anywhere. The second redesign plan pass found that clearing one redesign discharged every mechanism finding of the stop, while a redesign names one class and a plateau can hold several; a cleared redesign now lifts only the round loop, and the stop's findings are filed in the reopened section itself (reversal cost: one filter in `review_pin.stop_required`). The third redesign plan pass then had the stamp accept each stop finding in the section or its follow-up, wherever an earlier filing put it, and let only a checked, recorded redesign name its trigger on the receipt. The fourth made that "recorded" literal (a failed ledger append no longer names the trigger) and gave the stop filer the stamp's own reading of a filed item (any state, the section or a follow-up). After six redesign plan passes (3, 2, 3, 2, 1, 3 findings), each reaching further into adjacent code (the worker handoff, recurrence identity, a provenance spelling), the section took the stop's follow-up exit instead of a seventh redesign: the two larger findings are filed in its follow-up (smart mechanics section 10), and the round 4 findings are ticked there with the commits that removed their mechanisms. Reversal cost: none, the follow-up is ordinary plan work. The watcher's steer (2026-12-04 22:03) then narrowed the section to the detector, the stop and its sort, and the replay: the performance pass's P1 (a FIFO in place of the stop ledger hangs dispatch) is rejected as contrived under Q39, the filing wait under the dispatch lock and the replay's missing decision deadline are fixed here, and the stamp re-reads, plateau rescans and the double plan sync go to the follow-up. The fourth performance pass (73eba6341) asked the replay to time the one-pass scan over the whole manifest rather than the section's rows: rejected as nit-picking, the difference measured 18 ms against the 90-second budget and the replay records credit to the second. The completion pass (7f6fa8255) found the replay credited a detector stop at pass 22, past the live cap: the replay now applies the cap and the endgame first, so Claude's section-74 spiral (15:50 to 16:58, in the endgame from pass 17) is stopped by the pass cap at 16:08 and recorded as the cap's (claude_stopped_by), while the agy spiral and the held-out set are still stopped by the detector. Reversal cost: one constant in the replay's criterion.

## Q109 (00-infrastructure/TODO-11 §20): what must the integrator shadow cycle isolate candidate checks from?

A: (run decision, 2026-12-05, plan passes 4 and 5 of the scripted integrator shadow cycle) The threat model is reviewed worker code making a mistake, not hostile code: every handoff has passed its worker Astra chain. The boundary protects what shadow mode promises not to change: the live lane bus and lane records, the primary checkout and the lane worktrees (read-only through bwrap), and push credentials (removed from the environment and masked). Each check must leave the candidate tracked tree as recorded, or its result is inconclusive. A full sandbox with a disposable HOME is not taken: the runner integrating by hand runs the same checks with full authority today, and bosun queueing, KVM and ccache need host state, so a finding that needs a check written to damage the operator home (a hostile check, or a fixture that rewrites the global git config) is the Q39 class. Reversal cost: replace the deny binds with a read-only root and named writable paths in integrate.py, about a day including bosun and KVM wiring.

Addendum (run decision, 2026-12-05, after seven redesign plan passes and a watcher steer): both mechanisms were replaced whole, because each pass found one more case in code the previous fix added. (1) The sandbox no longer masks named leaks: HOME and the config home are an empty tmpfs inside it, with only the tool, compile-cache and bosun paths in `HOME_KEEP` added back, so no credential store in HOME (git, ssh, gh, cloud and package-manager logins) exists for a check, whatever its environment; git reads no global or system config (`GIT_CONFIG_GLOBAL=/dev/null`, `GIT_CONFIG_NOSYSTEM=1`), the repository config is an allowlist of keys, and ssh and askpass are pinned off. This takes the disposable HOME declined above; bosun, ccache and the Python tools were checked working inside it on the operator host. (2) The ledger is one JSON document holding the records, their count and their SHA-256, replaced whole (temporary file, fsync, rename, directory fsync); a document that does not parse or match blocks the record as a whole, and the cycle refuses to append to it, so damage waits for a person instead of being resealed. If either class reopens, its findings go to a `Spawned-by` follow-up section, not another redesign pass. Reversal cost: about half a day each, the sandbox back to named masks or the ledger back to appended lines.

## Q110 (00-infrastructure/TODO-11 §27): how does the bus prove a CI rollback, and what does a stale attempt return?

A: (run decision, 2026-12-05, round 1 of the integrator checkout section) A rollback proof accepts `--rolled-back R` only when R's first parent is the batch tip T and R holds the batch base B's exact bytes and modes on every non-generated path (`git diff --quiet B R`). A patch-id comparison ignored whitespace, and a caller-chosen T that stopped at the pick let the stamp survive; with R directly on T neither can pass. When another commit lands between T and R, the proof is refused and the runner's ordinary rollback path (`integrate-rollback-begin`, newest-first reverts, `integrate-reject`) applies. A call made for an attempt that is no longer current (a record, import, requeue or defer, at its first check or its locked recheck, or a begin of an archived id) exits 67, its own class, since retrying cannot succeed; 75 stays for a call that can. Reversing either costs one predicate and its tests.


Addendum (run decision, 2026-12-05, two reconciliation waves on the content judgement): after a proven rollback the bus no longer re-merges the batch onto the tip to decide whether it is live; each wave found a case the merge missed (a nearby edit, a partial restore, a mode bit). Any net change between R and the tip to a non-generated path the batch changed now reads as live, so reject refuses and the claim stays with main. A false refusal costs the integrator one manual look; a false release would hand live work back to the worker. Reversal cost: one helper.

## Q111 (implementation plan): which rows come after TODO-11 section 27?

A: (operator decision, 2026-12-05 09:48, relayed by the watcher) The lanes and smart-mechanics TODOs are finished before any product row. Order, respecting each Depends On: (1) finish TODO-11 section 27; (2) TODO-12 section 7 (section 6's owed round); (3) the integrator chain TODO-11 sections 29, 30, 28, 24, 21, 25; (4) TODO-11 sections 22, 23; (5) TODO-12 section 8; (6) TODO-11 sections 16, 17, then TODO-12 section 4; (7) close TODO-12 section 1 (delivered by section 2), then TODO-12 sections 9, 10. Product rows wait until these are done. This replaces a product-first ordering the run recorded at 09:12 on the watcher's pass-share measurement (231 of 231 passes in 24 hours on `00-infrastructure`), which the watcher withdrew once the operator decided. Reversal cost: none beyond order; every row stays in the plan.

## Q112 (scripts/review_spawn.py): which findings does the cap file into the follow-up?

A: (run decision, 2026-12-05, TODO-11 section 28 at its cap) Only the findings of a pass that no later pass of the re-checking lens (the same lens; the reconciliation after a completion) read on a newer candidate. Measured that day: the old rule (every P1 and P2 since the last round) filed 37 items for section 28, 31 of them fixed and re-read by a later pass; the new rule files 6, all fixed but owed a review. A later pass reviews the fix range and repeats what is still open, so what it does not repeat is closed. Reversal cost: drop the `ANSWERED_BY` check in `cap_findings` (one line); a wrongly closed finding would surface again at the follow-up's own review.

## Q113 (.conclave/lanes.toml): which lanes may run at low effort?

A: (operator, 2026-12-05, on the watcher's recommendation) Lane-7 (docs and site) and lane-8 (Win11 parity inventory) run Gemini 4 Neon at low effort; every other lane stays at medium. Their work is prose and structured records that scripts check before review (site build check, docs coverage and freshness, link check, inventory record lint), so low effort should not add Astra passes. The review is unchanged at any writer effort, so low effort only pays where it does not add review rounds: kernel, boot, memory, drivers, storage, graphics and machinery lanes, and the review-debt helper, stay at medium. Measure: review passes per section on lanes 7 and 8 against medium once lanes run; keep low only if that does not rise. Reversal cost: set `effort = "medium"` on the two lanes (two lines).

Reversed by the operator, 2026-12-06, before either lane ran: every lane, lanes 7 and 8 included, stays at medium effort. Do not propose low effort for a lane again without the operator asking.

## Q114 (todo/implementation-plan.md): when is the higher-half kernel relocation built?

Operator, 2026-12-06: first among product work, and it cannot be forgotten or skipped. The kernel image ends at `0x7fe000`, 9,840 bytes below the `0x800000` user base, after seven tactical reclamation passes (TODO-33 sections 10 and 12 to 18). `D02 T33 §2` to `§7` now sit at the top of Phase 1, and `todo-plan.py --check` (lint Check 37) refuses a plan that puts any other open product row ahead of them (the plan's `Pinned first:` line). Machinery rows in Phase 0 are unaffected. Reversal: delete the `Pinned first:` line and move the rows back to Phase 2.

## Q115 (TODO-12 section 9): when does a follow-up lineage stop, and which paths are never narrowed?

A: (operator decisions 2026-12-05 20:55 to 21:08, relayed by the watcher; thresholds set by the run) A generation shrinks when its blocking (P1 and P2) count is at most 80% of its parent's; one that does not gets at most 2 final follow-ups (4 on `DEEP_PATHS`), then no new section: the last is stamped. A P1 always files. `DEEP_PATHS` (in `scripts/overnight/verify_tier.py`, the deep pass cap tier of 55): `src/kernel/`, `include/kernel/`, `src/boot/`, `include/boot/` (kernel and boot), `src/desktop/wm.c`, `src/desktop/desktop.c`, `include/desktop/wm.h`, `include/desktop/desktop.h` (the compositor; the graphics drivers are under `src/kernel/gfx/`), `src/installer/` (user-mode disk and filesystem writes), `src/libs/mbedtls/`, `src/libs/monocypher/` (crypto). `src/libc/` (the kernel's own libc, on the boot tier) is in it too. Evidence: TODO-11 s20>s26>s29>s31 ran 28, 25, 5, 2 blocking findings, so 20% separates the shrinking tail from the 28 to 25 plateau. Reversal cost: constants in `review_spawn.py` and one tuple in `verify_tier.py`. Built 2026-12-06: a generation's count is its P1 and P2 items, an item with no level sub-bullet counting as blocking (an undercount would end a lineage early); the walk follows a parent into a sibling TODO file (the cap filer reads it from disk, the stamp from the index) and stops only where the parent cannot be resolved or read (it then files more, never less). The judged narrowing is a new mechanics use, `narrow-scope`: until its replay passes it asks no judge and today's rule holds (narrowed outside `DEEP_PATHS`), and once it acts only a judge yes narrows. The cap's all-nit drop and redesign call act once the smart-exit replay passes. Reversal: drop the use and the `COUNT_DEEP` line in `codex-dispatch.sh`. Second round (2026-12-06): the reviewer twice asked that narrowing default to the full scope until the judge acts; kept as decided, because a full scope everywhere until a replay exists is the review chain the 2026-11-29 convergence rule ended (60 of 197 sections past 20 passes), and `DEEP_PATHS` already holds the hard code at full scope. A cap filer for owed passes was built and removed the same night: it approximated the stamp gate's own coverage rule (a dirty-tree receipt, a closing slot still open) and every approximation was a new finding; the stamp gate names the exact owed-pass item, as since 2026-11-29. Reversal: one function in `review_spawn.py`. Third (2026-12-06, performance passes): a recorded smart exit is bound to its findings' evidence and to the `todo/answers.md` decisions recorded against the section, not to the section's text, which the filer and the stamps write into (two waves of findings came from binding it); a threat-model change is recorded in this file, which the judge and the digest both read. Reversal: one function, `review_spawn.sort_digest`.

## Q116 (TODO-11 section 24): which gates does the scripted integrator's push and rollback pass?

A: (run decision, 2026-12-06) A landing push runs the candidate's own `pre-push` hook first, inside the same bwrap sandbox as its commit gates, then pushes with `--no-verify`: run by git, the hook would execute worker-carried code on the host, which the integrator never does. A refused gate publishes nothing; a batch goes back to be built one handoff at a time, a solo handoff is rejected with the gate output. A rollback after red CI is one commit made and pushed without hooks: it restores bytes main already reviewed and published, and holding main red behind a 20-minute gate (or a section gate that refuses a box flipping back to open) is the larger harm; CI then runs on the rollback like any push. Reversing it costs one argument each (drop `--no-verify` on the rollback commit and push) and accepts a red main for the length of the gate run.

## Q117 (TODO-11 section 24): where does a batch's rebuild budget live, and what may a stuck tool or gate decide?

A: (run decision, 2026-12-08) The rebuild count kept reopening while it lived in the journal (completion, reconciliation and round passes each found a stop that reset it), so it moved out: `rebuilds.json` in the integrator state records, per handoff, the rebuilds its batch spent. It is written before a rebuild retires its journal, read by every build of those handoffs, and cleared only when their batch pushes or gives up, so no stop and no other batch built first can reset it, and an unreadable record counts as spent. Reversal: drop the file and read `pushes` from the journal again, accepting the reset on a stop. Second, only main's own sandboxed code decides by not settling: a pre-push hook that times out or floods is the candidate's refusal, and a rollback's plan sync or count refresh that does is a hold (`ToolStuck`); a host git timeout (the destination check, the inverse diff or apply) crashes the cycle and is retried next cycle, because it says nothing about the candidate. The record charges and clears only the candidate's own handoffs (`landing`), a returning journal carries its rebuild decision (`rebuild_to`) so a replay repeats it, and an unreadable record is refused for a person like a damaged journal. A gate's verdict needs the sandboxed shell's start marker on its first line; without it the hook never ran and the batch stays built. Third, the integrator does not snapshot the push destination for the gates; it refuses unless origin pushes to exactly the URL it fetches from. Reversal of each: one handler.

## Q118 (implementation plan): what answers the public demo feedback of 2026-12-08, and where does it sit?

A: (operator direction 2026-12-08, shape decided by the watcher) Two testers ran the published image under KVM (7 vCPUs, 16 GiB) and deleted it: the terminal took no keystrokes, menu entries and window buttons did nothing, VirtIO graphics was slow and QXL only moved windows. No new section duplicates existing work: the fixes stay with their owners (keyboard and focus D06 T03 sections 1, 2, 3 and 5; terminal D09 T08 section 1; window state D08 T08 section 1), QXL gets its own module section (D04 T17 section 9) and a release gate holds them together (D15 T04 section 9: a scripted typed command in the terminal on four machine configs, no placeholder control in a release build, wired into the release workflow). The plan's Pinned first line now lists those seven rows right after the higher-half sections, so they lead every other product row. Window state is functional first: D08 T08 section 1 no longer waits on the decorations section or the animation engine (7 sections), and its animation calls are no-ops until that lands. QXL stays in Phase 4 because it needs the display vtable and the module loader (8 open sections); the gate's QXL and VirtIO legs prove input on those adapters through the GOP fallback. Reversal: delete the seven refs from the Pinned first line and run `todo-plan.py --sync`; restoring the window-state dependency is one table cell.

## Q119 (the runner suite gate): does the control-plane runner suite run at commit as well as at push?

A: (watcher decision 2026-12-08, on the operator's mandate that the session seeing the evidence runs the mechanics) At push only. Q75's sprint cut had moved it to push until 2026-12-07; it lapsed and the commit-time run returned with seven lanes live. That afternoon it ran past its 2400 s deadline on three commits at host load 24 to 30, two lanes sat about 30 minutes each inside `SKIP_RUNNER_SUITE=1 git commit` (the opt-out still runs the suite, then overrides it), and every run added the load that made the next overrun. The pre-push hook runs the identical suite on every control-plane push to origin, and worker lanes never push, so the commit-time run repeated a gate nothing could bypass. `RUNNER_SUITE_AT_COMMIT=1` still runs it at commit. Reversal: restore the commit-time run by deleting the push-only condition in `.githooks/pre-commit` (one `if` block).

## Q120 (implementation plan): how does a working list for a weekend stay in step with the plan?

A: (operator direction 2026-12-08, shape decided by the watcher) As a track: `todo/<name>-plan.md`, beside the implementation plan, lists plan rows in a hand-written order, grouped by hand-written headings, and `scripts/todo-plan.py --sync` writes each row's box, title, Needs and Items from its section as it does the plan's (`--check`, lint Check 37, refuses a stale track or a row naming no section). The first is `todo/weekend-plan.md`: worker hosts (the new TODO-14), the lane moves, the integrator's completion, trial and rollout (TODO-11 sections 21, 25, 22, 23, 31 to 35 and TODO-14 section 8), then smart mechanics (TODO-12). The new work is filed as sections of TODO-14, not in the track, so nothing has two homes. Reversal: delete the track files and the track block in `todo-plan.py` (about 35 lines); the sections stay where they are.

## Q121 (02-kernel-core/TODO-33 sections 3 to 7): when does the higher-half relocation run, and what stops the ceiling coming back?

A: (operator direction 2026-12-09, "it needs to be solved now") Now, ahead of everything else, including the 2026-12-05 lanes-and-mechanics-first order and the weekend plan. On 2026-12-09 three lane handoffs were rejected because each pushed the kernel image past `0x800000` (lane-1 to `0x81e000`, lane-2 to `0x805000`, lane-3's terminal work likewise); seven tactical BSS reclamation passes (sections 10 and 12 to 18) had already bought headroom that ran out each time. Main builds sections 3 to 7 in order on its own (kernel and boot paths need full builds, the boot matrix and deep review, which workers do not run); the lanes stay stopped until it lands. Section 7 now also owns a kernel-window budget that replaces the retired guard (warn at 75% of the higher-half window, refuse at 100%, CI records the size per commit, with a red-checked test) and the landing of the three parked handoffs from their preserved branches. Reversal: none intended; the relocation is the planned architecture, and the budget's thresholds are two constants.

## Q122 (implementation plan): what follows the relocation and the critics' first-use rows?

A: (operator direction 2026-12-09) The Windows 11 desktop's base and the SDK. The plan's Pinned first line continues after the demo-image gate with the sections the UI engines depend on (D08 T03 sections 1 and 2 theme, D08 T01 sections 1 and 2 render targets and clip/transform state, D08 T04 section 1 tween core, D08 T07 section 1 accessibility nodes, D09 T02 section 1 file associations), the Impossible SDK import (D11 T15 section 1, which brings in the Fluent component library that moved to the SDK repository), then the UI framework engines D08 T18 sections 1 to 24 in order. The shell surfaces themselves (taskbar, Start, Explorer, Settings) follow from the parity inventory (D08 T17) once the engines and components exist. Reversal: delete those refs from the Pinned first line and run `todo-plan.py --sync`; the rows return to their phases. Extended (operator, 2026-12-10): the visible desktop follows the engines directly, 19 sections covering window frames, wallpaper, desktop icons, taskbar, Start, tray, clock and the File Explorer frame (phase 7 of `todo/focus-plan.md`); they no longer wait for the rest of the parity inventory.

## Q123 (08-graphics-ui/TODO-18): which UI engines does the OS build, and which come from the SDK?

A: (operator direction 2026-12-09) The SDK's interface engine is the OS's, as the 2026-11-23 split intended (Q56); TODO-18 was written on 2026-11-14, before it, and half of it repeated that engine. Eight sections move to Impossible SDK, marked `**Moved:** impossible-sdk` with rows in `todo/imports.json` and a dependency on the SDK import (`11-apps/TODO-15` section 1), and stay open until shown to work on the imported copy: section 1 element tree (SDK `01-interface/TODO-01` section 3), 2 layout (section 3), 3 panels (section 16), 5 styles, templates and visual states (sections 2 and 4), 6 theme resources (section 14), 7 routed input and focus (section 6), 11 markup compiler (section 2), 12 composition visual tree (sections 9 to 11). The OS keeps what is its own: 4 scrolling, 8 gestures, 9 commands, 10 data binding, 13 backdrop materials (a compositor service fed by the wallpaper; the SDK draws the material) and 14 to 24 (popups, navigation, settings, shell namespace, extension points, app model, resources, shell process model and the rest). The original items of each moved section stay in it as plain bullets, the list of what the shell relies on, checked on the imported copy. The SDK is asked, through Heliograph, to finish its interface engine and cut an importable release ahead of its Isotone and Office work. Reversal: drop the eight `**Moved:**` lines, their rows in `todo/imports.json` and the import dependency, and turn the bullets back into items.

## Q124 (11-apps/TODO-15 section 1): who owns the UI symbol glyphs, and how do they stay one set?

A: (operator direction 2026-12-09) Impossible SDK owns them (its `01-interface/TODO-02` section 6): they are bound to the control templates that name their codepoints, the SDK must build Windows programs where neither Brand nor the OS exists, and the dependencies stay one-way (Brand serves the OS, the SDK feeds the OS). Two refinements. One glyph source: when the SDK is imported, the OS shell takes its glyphs from the SDK and retires its own Fluent codepoint table (`include/generated/fluent_codepoints.h`, `tools/gen_icon_map.sh`, the CSS it reads), an item in TODO-15 section 1. One drawing standard: Impossible Brand's art rules (`docs/icons.md` in Brand: grid, light, palette, small-size rules) apply to the SDK's glyphs too, so the system reads as one hand; the SDK owns the glyphs, Brand owns the style guide both follow. The SDK and Brand were told through Heliograph, with a licence check of Microsoft's Fluent UI System Icons (read its LICENSE file) as a possible starting set. Reversal: drop the TODO-15 item; the OS keeps its own table.

## Q125 (02-kernel-core/TODO-33 section 3): where does the kernel image load physically?

Q3 (b) set the rule: at or above `USER_PT_WINDOW_END` (0xA00000). The first address that meets it, 0xA00000, cannot be loaded on OVMF: its MEMFD holds the SEC page tables at 0x800000, the PEI FV at 0x820000 and the DXE FV from 0x900000 to about 0x1600000 (edk2 2025.11, the firmware the boot matrix runs), typed ACPI NVS or BootServicesData while the loader runs and ACPI NVS for good on an SMM build such as `OVMF_CODE_4M.secboot.fd`. The loader claims the image with `AllocateAddress` and loads only into Conventional memory, so it would refuse the image.

A: (run, 2026-12-09) `MM_KERNEL_PHYS_BASE` is 0x2000000 (32 MiB), in `memmap_boot.h` and `src/boot/linker.ld`: 2 MiB aligned, above OVMF's MEMFD with room for it to grow, and on the 16 MiB-aligned convention Linux uses for its physical start. It still meets Q3 (b). Reversing it is the two constants. The lasting fix is a load address the loader picks from free memory (the image VA stays fixed and only the page tables change), which belongs with the KASLR readiness in section 8.


## Q126 (02-kernel-core/TODO-33 section 3): the resolver cannot see load_kernel() once it passes 1,024 lines; fix the resolver now or record the floor?

Section 3 took the loader's `load_kernel()` from 1,017 to 1,042 lines. `resolve_symbol()` brace-counts at most 1,024 lines of a body, so the function's seven stamped refs went unresolved and Check 7 fell from 552 to 545. The resolver fix is three lines and was built and verified: 11 refs gain (`load_kernel` 7, `efi_main` 4), none lost, moved or dropped, and both bindings check out by hand. But `corpus_resolution_snapshot.py compare --strict` fails on any gain, the identity gate runs it at pre-push and in `todo-graph.yml` (a workflow `ci-wait.py` requires), and neither has a clearing path: the gate refuses a token a committer can mint, and the CI job keeps no baseline to regenerate.

A: (run, 2026-12-09) Section 3 ships with the stub-lint floor recorded at 545 and the population at 1,839, marked as a workaround in `stub-lint-baseline.json`; the resolver fix, its regression and the floor raise are filed as the TODO metadata layer's section 61, whose clearing path for a ground-truthed gain is parked on the operator (`**Needs:** operator`). Landing the fix now would leave `main` red with no way back. Nothing real is lost meanwhile: Check 7 looks for stubs behind stamps, and `load_kernel()` is a 1,042-line loader. Reversing costs the section 61 work plus the operator's clearing step.

## Q127 (02-kernel-core/TODO-33 section 3): the working-tree review keeps finding AHCI defects; fix them in section 3 or move them?

Rounds 1 to 6 returned P1 counts 3, 3, 4, 4, 5, 4, and from round 5 they were all AHCI ATAPI DMA-ownership and concurrency defects, most predating base `f64d051c9`. The watcher steered (2026-12-09) to replace the mechanism once and move the rest.

A: (run, 2026-12-09) Section 3 keeps one mechanism: a TFES record taken by the ISR and cleared at arm under `ahci_tag_lock`, one slot reclaim on every return and a retired-port refusal, plus the loader's bulk-allocation fallback. A per-port command lock was tried in rounds 5 to 6 and removed after round 7: the kernel mutex loses wakeups (filed in TODO-05 object manager) and a yield-based replacement livelocks a higher-priority waiter on one CPU, so serialising submitters waits for a sound blocking wait and stays with the block-storage item that already owned it. Hot removal of an active legacy command, host-side quiescence after a failed stop, and FLUSH/TRIM against reserved NCQ tags go to `05-storage-filesystems/TODO-01` section 4. Reversal cost: moving those three items back into section 3 is a TODO edit; the code is unaffected.

## Q128 (02-kernel-core/TODO-33 section 4): the cross-CPU TLB shootdown and the AP envelope identity leaf

The plan needs an acknowledged shootdown before a stack is published, and needs the kernel root to carry no envelope leaf. Neither existed: `tlb.c` flushed locally, and the 0x8000 page sat inside the kernel root's low 2 MiB huge page.

A: (run, 2026-12-09) Built both in section 4 instead of parking on `03-memory-concurrency/TODO-07` section 2. `tlb_shootdown()` sends one IPI round to every other online CPU and waits for each to acknowledge its flush, proven by a test that warms a translation on the remote CPU, remaps it, and reads the new frame there (red when the shootdown names another page). The envelope leaf is removed by splitting the kernel root's low huge page and unmapping 0x8000; that split leaves a kernel page table shared by every user root, so `vmm_set_user_page()` now gives a user root a private copy before setting User on it (it used to set User on the shared kernel table, and a forked child faulted). The loader claims 0x8000 with `AllocateAddress`, and a refused claim boots on the BSP alone (smoke leg `envelope-taken`) and leaves the page mapped, since it may be the firmware's. Reversal cost: dropping the shootdown restores the stale-guard window on other CPUs; keeping the leaf restores a low envelope mapping in every root, which section 5 must remove anyway.

A (round, 2026-12-10): From the pre-commit round, four more decisions. (1) A forked child gets its own copy of every image-window page its parent reaches from ring 3 (code, data and main stack, at most 1 MiB), with the parent's write and no-execute bits; a supervisor-only page is not copied, since the child must not read what its parent could not. A page with no direct-map leaf fails the fork. It is read by walking the parent's root, written through the direct map and mapped with `vmm_remap_user_page` at the same addresses in the child's root, which owns the frames. Two narrower designs were found wrong by review first: stack pages reached by their numeric addresses, then a stack-only copy that left the child on the identity image (wrong after the parent had exec'd, and a child's write changed its parent's globals before that). Reversal: cost, up to 256 frames and a 1 MiB copy per fork; copy-on-write is the cheaper successor. Fork is refused from a secondary thread (section 6 lifts it). (2) `vmm_set_user_page` and `vmm_set_user_range` return a result, and fork, `task_create_user` and exec fail closed when the root or a grant cannot be had; `task_create_user` no longer starts a task on the kernel root when its own root allocation fails. Reversal: one signature per function and the old degrade-and-continue paths, which run tasks unisolated. (3) A stack guard whose failed shootdown cannot be rolled back keeps its registration and returns `VMM_GUARD_VA_UNSAFE`, so `kstack_alloc` keeps the frames out of the PMM. Reversal: one return value; the old result freed frames with no direct-map leaf. (4) Every reason for no AP bringup (refused envelope, leaf not removable, no bootstrap-root frames, a trampoline page that does not read back) takes the one BSP-only path, never `LOG_FATAL`, which halts, which keeps the MADT's enabled CPUs as present and publishes only the BSP online; each AP records its CR3 and must be on the kernel root before READY. Reversal: the early returns, which skipped the BSP's feature, audit and rendezvous setup. (5) A private copy of a shared kernel page table is taken only under a page directory the root owns (`vmm_root_owns_pd_locked`); above the first GiB the directory is the kernel's, and the loader's shared PE mapping there stays shared. Reversal: one predicate; the copy then rewrites the kernel's entry for every process.

## Q129 (implementation plan): does a second model look at a section's plan before it is built?

A: (operator, 2026-12-10) Yes: Gemini 4 Neon at medium effort, one round, on every section Claude builds, as advice only. Astra stays the only reviewer and the only one that can block. The trial on `02-kernel-core/TODO-08` section 22 took 3 minutes 39 seconds, left the tree unchanged and found a boot hang in the plan; the reviewer removed on 2026-11-15 took about 14 minutes and reviewed code. The same day the operator added the mirror: a section a Gemini lane builds is looked at by Claude Opus 5.5 at medium effort through `agy`, which spends the Antigravity allowance and not the Claude subscription. High effort everywhere since the same day (operator): on one section it took 217 s against 158 s for about the same 2% of the week's Antigravity allowance, and alone found that the section re-planned work another one owned. When Antigravity is under a tenth of its week or fails, Opus runs on the Claude subscription instead; Gemini has no fallback, because Claude would be judging its own plan. Reversal: delete `scripts/plan-advice.sh`, its test and the three paragraphs that name it.

## Q130 (02-kernel-core/TODO-12 section 34): what happens to the Windows parity gaps the argument-count section keeps finding?

A: (operator, 2026-12-11, through the watcher) "We should close parity gaps as much as possible." Section 34 keeps to argument counts, the stack copy, the contract hash and unsafe writes through the arguments it made reachable, and closes first. Every other difference from Windows goes to its follow-ups, pinned straight after it: section 35 (native signatures), section 36 (options), section 37 (thread lifetime), section 38 (ALPC waits and timer expiry) and section 39 (costs of a native call, the P3s of its last performance pass, filed rather than reopening a wave); section 40 holds the registry query costs the last performance passes kept finding one site at a time in nt_registry.c (the watcher, 2026-12-11: stop patching that file; split from 39 at the eight-item rule), split at 8 items by subject, never trimmed. They build the Windows behaviour; refusing an option is only for what cannot be built yet, and then the item names the section that owns the missing part. The focus plan takes `02-kernel-core/TODO-05` section 9 (thread and process handles with rights) and `02-kernel-core/TODO-14` section 14 (registry locking) after section 6. The sections those two depend on (`TODO-05` sections 1 and 3, `TODO-15` section 4, `TODO-12` section 14) are pinned just before them. Reversal: remove the rows from the focus plan.

## Q131 (02-kernel-core/TODO-12 section 35): how far do the native file-service signatures go before the storage work they depend on lands?

A: (run decision, 2026-12-11) The handlers take Windows' native arguments now and act on every one the kernel can honour today; the rest are checked and named for their owner. A non-zero `Event` is looked up, must be an event (`STATUS_OBJECT_TYPE_MISMATCH` otherwise), is cleared before the work and set when the call ends, since every call completes before it returns. A completion `ApcRoutine` is refused with `STATUS_NOT_SUPPORTED` until storage TODO-05 section 9 delivers APCs. `Key` is read and has no effect until storage TODO-04 section 20 owns locks by open and key; `FailImmediately` FALSE still answers `STATUS_LOCK_NOT_GRANTED` until section 36 waits. `AllocationSize` is a hint: read, a negative one refused, otherwise not applied. `ShareAccess`, `FileAttributes`, the disposition and the options are checked against their valid masks and refused with `STATUS_INVALID_PARAMETER` outside them; storage TODO-04 section 19 acts on share and attributes. An EA buffer is refused with `STATUS_EAS_NOT_SUPPORTED`, as Windows does on a volume without EAs. The `FileName` of a handle's first directory query is decoded from UTF-16 (refused, not folded, past ASCII), upper-cased, stored on the file object by compare-and-swap and kept through restarts; the matcher (`*`, `?`, `<`, `>`, `"`) runs in the kernel. A first query that matches nothing is `STATUS_NO_SUCH_FILE`, a later empty one `STATUS_NO_MORE_FILES`. `ByteOffset` -2 is the handle's position and -1 on a write is the end of the file. Reversal: each is a few lines in its handler; the ABI change itself (the argument counts) reverses only with every caller and the generated contract.


## Q132 (reviewer pin): which model is Astra after the operator moved Codex to GPT-6.3 Astra?

A: (operator decision 2026-12-11, applied by the run 2026-12-12) `gpt-6.3-astra`. `~/.codex/config.toml` already named it while `.conclave/reviewers.toml` still pinned `gpt-6.2-astra`, so `review_pin.check_codex_model` refused every pass. The move made in the `../impossible-os-astra63` worktree (pin, Codex config policy, docs, judge routing in `scripts/mechanics.py`, their tests) was cherry-picked onto main rather than redone. Passes already returned on 6.2 keep their receipts; the TODO-12 section 35 round the move interrupted (rc 143, no verdict, not counted) is re-dispatched on 6.3. Reversal: point the config and the pin back at `gpt-6.2-astra`.

## Q133 (02-kernel-core/TODO-12 section 35, watcher class fixes): how does a filesystem hand out a directory entry?

A: (run decision, 2026-12-12) Only by copying it into the caller's storage: `vfs_readdir_entry()` returns VFS_DIR_ENTRY, VFS_DIR_END or VFS_DIR_ERROR, and the pointer `readdir` op and `vfs_readdir()` are deleted from every filesystem and caller (NTFS, FAT32, IXFS, WER, boot storage, klog, the legacy syscall). An unreadable directory is an error, never its end. Reversal: re-adding a pointer op is one header line, but every caller would again read storage a lock owns after the lock is gone.

## Q134 (02-kernel-core/TODO-12 section 35): how are writes to one file kept from overwriting each other?

A: (run decision, 2026-12-12) One `mutex_t write_lock` per `vfs_node`, taken by `vfs_write`, `vfs_append`, `vfs_truncate_node` and the held-write API (`vfs_write_begin` / `vfs_write_held` / `vfs_write_end`) that NtWriteFile uses to choose end-of-file and write under one hold. The lock is skipped while a panic is in progress, so the crash path can still write. It may be held across a copy from the caller (as Linux holds i_rwsem). Reversal: per-call, the lock is local to vfs.c; removing it reopens the lost-append race the regression test measures.

## Q135 (02-kernel-core/TODO-12 section 35): how do the file services touch the caller's memory?

A: (run decision, 2026-12-12) Through a kernel buffer of at most 64 KiB per step (kmalloc up to 4 KiB, a page run above), filled and drained with `nt_get` / `nt_put` by previous mode, after a probe of the whole buffer before any side effect; the IO_STATUS_BLOCK, handle and Key out-parameters are written the same way and only after the operation succeeded. A partial transfer returns success with the count moved, except when the caller's memory faulted. New statuses: STATUS_PIPE_BROKEN for a closed pipe, STATUS_IO_DEVICE_ERROR or STATUS_INVALID_DEVICE_REQUEST for a failed or unsupported filesystem write (it was STATUS_INVALID_HANDLE). The legacy SYS_READHANDLE / SYS_WRITEHANDLE copy the same way at the syscall entry, and a FAT32 write that stores none of its bytes returns -1 instead of 0. Reversal: the chunk size is one constant; the statuses are ABI and would need every caller checked.

## Q136 (operator via watcher, 2026-12-12): what stops writer-side defect classes from recurring?

A: (operator direction, recorded by the run 2026-12-12) Three rules. kernel-code-quality Gate 5 gains "publish a handle, offset or out-param only after the operation succeeded" and "never hand out storage a lock owns". Every regression test runs red first: revert the fix, rebuild, see the new assertion fail, and say so in the commit body (`Red-first:` lines, implement-todo-section step 8). A script that runs that control from the staged diff is filed as 00-infrastructure/TODO-03 section 14. Reversal: the rules are text; the script is a section not yet built.

## Q137 (02-kernel-core/TODO-12 section 35): how is a handle's file position kept when several threads use it?

A: (run decision, 2026-12-12) One `mutex_t pos_lock` per `FILE_OBJECT`, held across choosing the position, the transfer and storing the new position, as NT does for a synchronous file object. NtReadFile, NtWriteFile, `ob_file_read` / `ob_file_write` and FilePositionInformation take it. Lock order: `pos_lock` before the node's `write_lock`. Every call that takes an Event (NtReadFile, NtWriteFile, NtQueryDirectoryFile, NtLockFile) proves all of its caller memory before taking it: the status block is required, a source buffer is read-touched page by page (`ProbeForReadTouch`), a destination write-touched, ByteOffset and FileName captured, so a refused call leaves the Event and the status block as they were. Reversal: drop the lock and the order rule; about 40 lines in three files, and duplicated handles lose or repeat records again.

## Q138 (02-kernel-core/TODO-12 section 35 round 3): who fixes the FAT32 and NTFS defects the native file review found?

A: (watcher direction, recorded by the run 2026-12-12) The storage drivers own them: `05-storage-filesystems/TODO-04` section 21 (FAT32 chain reads and held nodes) and `05-storage-filesystems/TODO-02` section 7 (NTFS walks and held nodes), reviewed there, so section 35 stays on the native call layer. FAT32 gives `finddir` nodes their own table of 64 (`open_files`) apart from the listing; NTFS keeps 16 pool slots and never reuses a held node, the directory being searched or a held node's parent. Reversal: move the items back under section 35; the code is the same either way.


## Q139 (02-kernel-core/TODO-12 section 35, watcher steer 2026-12-12): replace the per-call caller-memory checks with one capture step?

A: (run decision, 2026-12-12) Not now. The steer came after plan pass 11 ended at P3. The first round pass (whole-section scope) then returned five findings, all in the VFS, FAT32 and NTFS backends and none in the native call layer, so the caller-memory class did not return there. The backend findings are recorded in `05-storage-filesystems/TODO-04` section 22, per the steer. If the round that follows returns a caller-memory or status-block finding, the per-call checks get replaced by one capture step (status block, object attributes, file name, buffers and Event copied into a kernel argument record before any effect) with one table-driven ring-3 test over every file service. Reversal: building that capture step now costs about a day of refactoring across `nt_file.c` and `nt_syscall.c`, plus a full review wave.
## Q140 (implementation plan): who builds the integrator path the lanes need, and which lane takes which focus phase?

A: (operator, 2026-12-12) Lane 10, the mechanics lane: a Claude session beside the run (`scripts/mechanics/mechanics.sh`, its own worktree `../impossible-os-mechanics`), not a lane-system worker, builds [the lane test plan](lane-test-plan.md) in order: sections 21 to 37 of `00-infrastructure/TODO-11`, section 4 of `00-infrastructure/TODO-12` (the judge pre-reads each worker diff) and section 8 of `00-infrastructure/TODO-14` (the integrator trial). The run on main stays on the focus plan. The two take turns: every push under the lane bus push lock (`integrate.py push-lock`), every heavy suite through `bosun run --` (on 2026-11-30 two sessions that did neither timed each other's gate suites out). The rest of the weekend plan (worker hosts, the other smart-mechanics rows) stays unpinned. Lanes 1 to 3 keep their domain affinities (a pin to the focus plan's independent phases was tried and withdrawn the same day, operator). Tracks that both build first run in their `order N`. The operator starts every lane. Reversal: stop the mechanics session and let the run take the lane test plan (add a `Builds first` line); nothing else to undo.

## Q141 (00-infrastructure/TODO-11 section 38): which lanes take the focus plan's independent phases, and on what engines?

A: (operator, 2026-12-12) Four temporary lanes, removed when the focus plan's independent phases are done: lanes 11 to 13 on Gemini 4 Neon at medium effort (agy, as lanes 1 to 3), lane 14 written by Codex on GPT-6.3 Astra at medium effort and reviewed by Gemini 4 Neon at medium. Strict pins (a lane takes only its own rows and their follow-ups, and waits rather than take main's kernel rows): 11 phase 3 kernel (scheduler, SMP, APIC, time), 12 phase 3 desktop (input, window manager, terminal, release QA), 13 phase 8 (memory), 14 phases 4 and 5 (the Windows 11 desktop base and the SDK import, away from the kernel, the operator's choice). Phase 3 is split by subsystem so lanes 11 and 12 never race for the same rows. Lane 14 was first to be reviewed by Neon; the same day the operator kept Astra as its reviewer instead (Codex reviewing Codex did well on its first section, it spends the Codex window rather than the Gemini one, and the Gemini plan look from `plan-advice.sh` keeps a second model in the loop), so no reviewer exception exists; the Codex writer was tried and removed on 2026-12-04 (2531384d1) and the operator chose to try it again knowing that. Lane 10 builds section 38 first, before the integrator rows. Lanes 1 to 3 keep their domain affinities. Reversal: `lane.sh retire` on lanes 11 to 14 and drop section 38.

## Q142 (00-infrastructure/TODO-11 section 39): which lanes do the integrator and the watcher know?

A: (operator, 2026-12-12) All of them, 1 to 16, from one registry. 1 to 8 and 11 to 14 are OS lane-system lanes: the integrator lands their handoffs and the watcher records and steers them. 9 is the watcher. 10 (the mechanics session) and lane 14's session register with the watcher now and with the integrator once they hand off instead of pushing. 15 (Impossible SDK campaign) and 16 (Impossible Brand campaign) commit to their own repositories, so the watcher reads and steers them and the OS integrator never lands their work. Lane 10 builds it after section 38. Reversal: drop section 39; the watcher keeps main and lanes 1 to 8.

## Q143 (focus plan): which other work gets a Codex session beside the run during the Codex reset window?

A: (operator, 2026-12-12) Lane 5 on Codex: `bash scripts/codex-lane/codex-lane.sh 5 start`, brief `docs/infrastructure/lane-prompts/lane-5-codex.md`, worktree `../impossible-os-lane-5-codex`. It clears the review debt first (`scripts/lane5/pile.py`: open `Spawned-by` follow-ups no other session owns, checked again after every section) and then takes the ready rows best suited to Codex that no other session owns (well-specified product work with concrete checks, never the kernel, drivers, machinery, hardware-bound rows, rows pinned to lanes 11 to 13, or published page copy; lane 12 keeps the desktop half of focus phase 3, the operator's choice), and review debt that appears again comes first before every section. The role is permanent and the engine flexible (operator, the same day): Codex while Codex has quota, the Gemini helper lane 5 with the same pile as its fallback, never both at once. Section 40 of `00-infrastructure/TODO-11` brings lane 5 into the lane system as a Codex worker with real claims. Astra reviews every section through `codex-dispatch.sh`, as for every writer, and `plan-advice.sh` gives it the Gemini plan look. Reversal: stop the session and start the Gemini helper lane 5.

## Q144 (00-infrastructure/TODO-11 sections 43 and 44): what happens when the SDK adds a need or cuts a release?

A: (operator, 2026-12-12) New SDK needs never block a commit again: lint Check 42 only warns, and a job runs `scripts/imports.py --file-needs` within minutes of the SDK adding a need and pushes under the push lock (section 43; that day every commit on main was refused twice until needs were filed by hand). The SDK import runs itself (section 44): a new release tag or a Heliograph release message from `impossible/apps` pulls that tag into a throwaway worktree, runs the full build, the boot matrix and the SDK tests, and lands on main by itself under the push lock when every check is green (operator: yes, automatic); otherwise it files a section naming what broke and the pin stays. The watcher digest gains a drift line per imported source, every import commit carries its ABI manifest diff, `--propose` pull requests are tracked until merged, and the SDK and the OS exchange a release and pin handshake over Heliograph. Order in the lane test plan: section 43 first, section 44 after the integrator rows. Reversal cost: low for 43 (one lint level and one job); 44 is a new job with its own gates, reversible by disabling its trigger.

## Q145 (08-graphics-ui/TODO-01 sections 12 to 15): how do the OS's art, wallpapers and cursors come from Impossible Brand?

A: (operator, 2026-12-12) The same way as the SDK. Sections 12 (the brand import kind), 13 (the switch-over to the pack), 15 (asset loader and packer integrity) and 14 (defaults from the pack's `defaults` map) are pinned in the focus plan's phase 4, which lane 14 builds. The pack's defaults are the Silk wallpaper pair and the Windows 11 cursor theme; the Mac cursor set ships as a second theme that Settings lists, and the current Adwaita set (GNOME, LGPL v3 or CC-BY-SA 3.0) stays in the OS tree as a third built-in theme named Linux, after Mac; it does not move into the Brand pack, which holds only original art. Impossible Brand is asked to set that `defaults` map and announce each release over Heliograph. The automation lane 10 files for the SDK import (Q144) covers every imported source, Brand included: a new Brand release or new assets are pulled, built and checked, and land on main by themselves when every check is green; asset drift shows in the watcher digest. Reversal: drop the four rows from the focus plan.

A (also, 00-infrastructure/TODO-11 section 44): (operator, 2026-12-12) Every imported source updates itself, not only the SDK. Impossible Brand comes in through the `brand` import kind (graphics asset foundation sections 11 to 15, which lane 14 builds now): a Brand release announced over Heliograph, or new assets in the pack, is pulled, built and checked, and lands by itself when every check is green. The watcher digest shows asset drift per source: pinned versus latest, and the new icons, wallpapers and cursor sets waiting. Section 44 is widened to "Every imported source updates itself". Reversal cost: low, a source can be left out of the trigger.

## Q146 (08-graphics-ui/TODO-03 sections 2, 4 and 5): which accent colors does the desktop use for hover and pressed states?

A: (run decision, 2026-12-12) Keep each preset's authored accent, hover and pressed tokens together, including when a saved accent matches the active preset. Apply the per-channel formulas only to a different custom accent. The light pressed formula gives #337FC6 while the authored token is #2C77BF. Verify the preset against its exact tokens and custom colors against the formulas. Reversal would require changing the selection rule and its tests, then checking both themes for visible changes to controls. No saved settings would need migration.

## Q147 (00-infrastructure/TODO-11 section 40): which focus phases does lane 14 take as a lane-system worker?

A: (lane 10, 2026-12-12, deciding under the Operating Mandate) Phase 4 only. Phase 5 is the SDK import (`todo/11-apps/TODO-15-imported-programs.md`), a file the lane map reserves for the orchestrator, and several phase 4 rows touch protected import or Brand files too; a worker lease can never hold them, so a pin on them would leave lane 14 waiting on rows it can never claim. The SDK import stays with main, as CLAUDE.md keeps cross-repo bridging there. Section 46 adds the handoff that lets a worker build such a row while main lands the protected change; then phase 5 can return to lane 14's pin. Reversal cost: one pin line in `.conclave/lanes.toml` once section 46 lands.


## Q148 (08-graphics-ui/TODO-03 section 10): which foreground goes with a custom accent?

A: (run decision, 2026-12-13) Choose black or white independently for normal, hover and pressed control fills by the higher contrast ratio. A single foreground can leave a middle tone unreadable after the fill changes. Keep Q146 defaults and the independent badge colours. Reversal would change the runtime pair selection, the design guidance and contrast tests. Saved preferences would need no migration.

## Q149 (00-infrastructure/TODO-11 sections 38 and 40): which lanes take focus phases 6 and 7?

A: (operator, 2026-12-13) Lane 14 takes phase 6, the UI framework engines (`08-graphics-ui/TODO-18`), after phases 4 and 5, which held six open rows; phase 6 builds on phase 4's tween engine and semantic node tree. Lane 12 takes phase 7, the desktop in the picture, after its phase 3 rows; it already owns the window manager file that holds phase 7's decorations and desktop icons. Neither phase had a lane, so both waited for main behind phases 1 and 2. Reversing it is one pin edit per lane in `.conclave/lanes.toml` and the shipped-pin test.

## Q150 (02-kernel-core/TODO-12 section 44, 05-storage-filesystems/TODO-04 section 17): does the native replace wait for the FAT32 volume lock conversion?

A: (run decision, 2026-12-13) Yes. Section 44's review rounds 3 to 5 kept returning P1 races between the replace (a writer under `vol->lock`) and the FAT32 read side, which runs with no lock at all: the sector cache fills, the FAT walks and the directory listing. The two cheap parts are fixed in section 44 (private FAT walk buffers, reads never write back, a sealed volume refuses a replace). The rest is the read side taking the volume lock, which needs that lock to be sleepable, because readers do device I/O and the panic, error-report and klog writers reach FAT32 from atomic context. That is TODO-04 section 17, so it is pinned right after section 44 and section 44 depends on it: section 17 builds next, then section 44 finishes its review on top, and both go out together. Reversal: unpin section 17 and stamp section 44 with the reader races as an accepted XREF to section 17 once its pass cap allows, which leaves the races open meanwhile.

## Q151 (02-kernel-core/TODO-12 section 44): does dirty-mount fsck recover lost chains to FOUND.NNN now, or keep them allocated?

A: (run decision, 2026-12-14) Keep them allocated and report them, as chkdsk without /f does; recovery to `FOUND.NNN` waits for section 45's volume-wide owner map. The recovery built in section 44 drew five defects in two review rounds (incomplete recovery reported clean, a stale free count, a short size, a directory published before its allocation was durable, chain order lost on a reread), and the second round's findings sat in code the first round's fixes added: the mechanism was the problem, so it was removed rather than patched. What a user keeps: no data a torn write left unnamed is ever freed. What a user loses until section 45: the space those chains hold, and a file to read them back through. Reversal: restore `fsck_salvage_lost` from commit 95dcb0ab8 (about 200 lines) with the round 2 fixes.

## Q152 (00-infrastructure/TODO-14 sections 8 and 9): what is the trial, integration-read, and switchover plan for the scripted integrator?

A: (operator, 2026-12-14) Build `integration-read` (section 9, report-only) in parallel with the section 8 shadow phase rather than after it. Lanes keep running throughout. The integrator shadows until 10 handoffs have landed through main and are compared, logging each handoff's report-only `integration-read` verdict beside main's landing so those 10 handoffs become the replay dataset; if anything disagrees, fix the integrator with a test and shadow 3 more. Once the shadow record and replay pass, the switchover turns on live landing and `integration-read` together, and the integrator lands 3 handoffs with main not integrating them (leaving main only `route: main` handoffs). Reversal cost: low (withdraw every approved `integration-read` pair from `.conclave/mechanics.json` so `_step()` admits no new live batch, allow any in-flight landing journal to reach terminal disposition and verify the daemon is idle, then stop the daemon via SIGTERM on its `serve.json` PID and clear `live.json`; if SIGTERM interrupts an active landing step, run `integrate.py step` repeatedly until the unfinished landing journal is retired, resolving any held journal if CI or rollback stalled, and verify shadow mode before declaring rollback complete).

## Q153 (00-infrastructure/TODO-11 section 61): what replaces the integrator and the many lanes?

A: (operator, 2026-12-14 23:30) Simplify. Main builds section after section and lands every handoff by hand; at most three interchangeable worker lanes, lane-1 to lane-3, each pinned per run and naming its own engine in the lane map; remove the scripted integrator, the helper lanes 4 to 8, the temporary lanes 11 to 14 and the lane 10 mechanics session (kept in git history). Keep smart mechanics, the watcher, and the SDK and Brand campaigns. Review chains stamp at their cap plus closing passes and file the rest as a follow-up, never more rounds. A dedicated Claude session builds it in a worktree while main keeps landing handoffs. Supersedes Q152. Reversal: restore from git and re-review, about a day per mechanism. Design: docs/specs/2026-12-14-three-lane-simplification-design.md.


## Q154 (00-infrastructure/TODO-11 section 61): which open sections of the removed lane test plan are closed Deferred?

A: (decided by the section 61 session, 2026-12-15) Only the ones whose work is the integrator: TODO-11 sections 31, 32, 34, 35 and 36, TODO-14 sections 8 and 10, and TODO-12 section 4, each with a Deferred stamp naming section 61's integrator-removal item. Sections that serve the kept system stay open in the implementation plan: TODO-11 section 37 (main's handoff import still carries a review chain), 44 (imported sources update themselves), 55 (the blocking bus wait the design keeps) and 56 (plan-track patch identity in the lane bus). The weekend plan keeps its file name and becomes the worker-hosts plan, TODO-14 sections 2 to 7, gated on the three-lane system proving itself. Reversal: reopen a stamped section by removing its Deferred line, minutes each.

## Q155 (02-kernel-core/TODO-12 section 44): is a volume whose repair kept lost chains marked clean?

A: (run decision, 2026-12-15) No. The volume mounts writable, but it is not marked clean at shutdown and `fat32_is_dirty` reports it, the rule the driver already applies to every other lost cluster. Marking it clean told the user the disk was repaired and stopped anything from looking again. The cost: each mount of such a volume runs the full repair pass until section 45 recovers the chains to files. Reversal: remove the `needs_repair` line in the lost-cluster branch of `fat32_fsck()`.

## Q156 (02-kernel-core/TODO-12 section 44, 02-kernel-core/TODO-08 section 18): does the ATA driver bound its waits against a system clock that stops?

A: (run decision, 2026-12-15, corrected the same day) No: the clock layer replaces a source that stops, and then every wait timed by the monotonic clock ends, the driver's included. A wait that reads the raw TSC is not helped by that and needs a limit of its own: the cross-CPU waits, the virtio poll and the panic countdown have one, the TPM steps and the boot prompt do not yet (open in TODO-08 section 18). The first answer left that replacement filed for later on the ground that the whole machine hangs anyway. That was wrong: only waits counted in nanoseconds hang, the tick interrupt and tick-counted timers go on, so the rest of the machine would run while one ATA owner held the channel for ever. The replacement is built (`mono_clock_stall_check()`, TODO-08 section 18). The driver keeps what only it can do: the short waits that time a reset are measured on the counter and fail when it does not move. Limit: with the active clock stopped, waits stand still for up to about 24 ticks before it is replaced. Reversal: remove the two calls in the tick handlers and bound `ata_poll_again()` by a count of reads.

## Q157 (02-kernel-core/TODO-12 section 44): does the wait for a starting CPU change counters when the TSC has stopped?

A: (run decision, 2026-12-15) No. With a TSC that has stopped and a CPU that never answers, the 150 pauses of 1 ms each end by their limit of looks, 1.3 to 7.7 ms at 10 to 60 ns a look, so the two windows take up to about 1.15 s instead of 150 ms, once per boot. It needs both faults; with either one alone startup takes its normal time, and before section 44 this case never ended. A second counter for these pauses would be failover code that only such a machine runs. Reversal: use `timer_stall_us()` in `smp_poll_pause()` and remember a counter that failed.

## Q158 (02-kernel-core/TODO-12 section 44, 02-kernel-core/TODO-08 section 18): which clock failures must the kernel survive?

A: (run decision, 2026-12-15) A counter that is absent, that is dead from the start, or that stops once and either stays stopped or runs again. Every wait then ends, and no startup minimum is cut short by a rate taken while the counter stood still. Not covered: a counter that stalls and resumes again and again within a millisecond, so that its rate looks plausible and is wrong. No measurement can be trusted on such a machine, the loader's included, and the only defence is to run every CPU startup delay at 100 GHz, which would cost about a third of a second of boot on healthy machines without a PM timer. Such a TSC is the drift watchdog's to find, where there is an HPET. Test fixtures need not survive a genuine clock failure in the instant they inject one, and a live calibration test that fails on a TSC that loses time is right to fail. Reversal: use `MONO_TSC_HZ_MAX` for every unmeasured delay in `smp_delay_us()`.

Correction (2026-12-22): one stall did cut a startup minimum short where the loader measured against UEFI Stall, because it took the smallest of its five samples. So did a measurement against the PM timer, which took its first sample. A rate counts only once five windows in a row, not counting one that measured nothing, agree on it to 1/32 now, against either clock, and it is their median: one stall of any length spoils two of them in part at most, so it moves neither. The syscall benchmark takes its tenth fastest yield: one interruption can make two look quick, so a pass proves that eight truly were, and with eight or nine quick yields either verdict may come, an edge that no rule on samples is free of. Where the interruption leaves fewer than ten it skips. What the calibration and the syscall benchmark are built for is one interruption of any length in a measurement, tested at every position; two in one measurement are out of scope, and leave the rate unknown or within 1/32 of the true one. Beyond that, and a startup minimum trusts a measured rate only on an invariant TSC.

## Q159 (08-graphics-ui TODO-01 §21, TODO-02 §13-§14, 10-platform-services TODO-03 §10): how the system font pack is shipped, kept safe and kept through an update

Three choices the requests of Impossible Fonts (2026-12-15) left to the OS: whether Argon Narrow (GPL-2.0 with the font exception) ships, when a font that is not in the pack may be read, and where a font installed for all users lives when each slot is a whole `C:`.

A: (run decision, 2026-12-15) Argon Narrow ships, as separate data: no OS code links it, its licence and authors files go with it, and its `CREDITS.md` row names the source. The rule against GPL-2.0-only code is about code and stays. The kernel reads only pack fonts whose hash is in the manifest, for good; every other font goes through the font host, which is built before installing is. Fonts for all users live in `C:\Impossible\Fonts` of the running slot, as in Windows, and the first boot after a switch, forward or back, brings them over from the slot that ran before. Reversal: Argon Narrow is one family taken out of the mapping; a place both slots share would replace the copy step alone (10-platform-services TODO-03 §10).

## Q160 (00-infrastructure/TODO-11 section 61, todo/focus-plan.md): do the worker lanes stay, and what happens to the work parked on their branches?

A: (operator direction 2026-12-16) No. Main builds faster without lanes interrupting it, so the lane system goes completely: worker lanes, handoffs and the integration step. This supersedes Q153 (three interchangeable lanes). The work parked on the lane branches is dropped, not landed, because bringing a week of drift up to date costs more than building it again: stable ids for discovered OS entries (`01-boot-platform/TODO-27` section 9), base relocations (`10-platform-services/TODO-07` section 5) and the terminal cell grid (`09-desktop-shell/TODO-08` section 1) are built fresh in their planned places. Never cherry-pick from a `lane/*` or `lane5/*` branch. Reversal: the branches are in `~/backups/impossible-os-all-refs-20261215-0019.bundle`, and the lane code is in git history before its removal.

## Q161 (05-storage-filesystems/TODO-04 section 24): how does the repair know that two empty entries are one renamed file?

An empty file has no cluster chain, so after a rename is cut off half way nothing on the disk says the two names are one file. The choices were to give the file a cluster first, to match timestamps, to mark both entries in the unused bits of the NT byte, or to write the rename down in one place.

A: (run decision, 2026-12-15, replaced 2026-12-16) It does not need to know. A rename of an empty file that power cuts off leaves two empty files, and the repair keeps both. The rename is noted in the reserved bytes of the FSInfo sector before the new name goes to the disk and the note is wiped when the rename ends; a repair that finds it, with both entries as noted, names the two in the log and wipes it (on a volume marked clean it stays, since it is not worth a write there). Nothing is deleted, refused or marked on its word. The first form let the repair drop the old name where both entries matched the note, and review after review hardened it (byte match, directory match, a SHA-256 of the long names, a repair at every mount that finds one, a read-only case). It was dropped because the last case has no answer: another system can delete the old file and make one equal in every byte in its place, and an extra empty name costs the user less than a lost file. Marks in the entries can pair with another file's, timestamps can match two files the user made, and giving the file a cluster first would make a rename need free space. Reversal: let the pass in `fat32_fsck.c` that reports the note remove the old entry instead; nothing on the disk changes.

## Q162 (05-storage-filesystems/TODO-04 sections 25 and 27): how long may a FAT32 name be?

Windows allows 255 UTF-16 units, which is up to 765 bytes of UTF-8. Every name in the VFS is a 256-byte array, held in directory entries, nodes and on kernel stacks.

A: (run decision, 2026-12-16) 255 bytes of UTF-8, for now. That is 255 letters, about 127 Cyrillic or 85 Chinese characters. A longer name is refused before anything is written, and one another system wrote is listed and opened by its 8.3 name, so nothing is hidden or cut. Tripling the arrays would add about the size of two names to every listed file and overrun 8 KiB stacks in rename, so the longer names need storage sized for the name, which is section 27. Reversal: raise `FAT32_MAX_NAME` once the VFS entry holds more; nothing on the disk changes.

## Q163 (02-kernel-core/TODO-20, the SDK's native build): which binary format do Impossible OS's own programs use?

EIF validates more strictly than PE or ELF and carries metadata, LZ4 segments and integer service imports, but it has no enforced segment protection, no ASLR, no signing, no shared libraries and no resources, and every one of those is already specified in PE32+, with its tools (clang and lld-link, PDB, Authenticode). Win32 is the native API.

A: (operator, 2026-12-17) PE32+ (.exe and .dll) is the native program format. EIF is frozen: no new EIF features, and its strengths move to the PE loader (strict canonical range and overlap validation before any byte is copied, an API version gate, metadata and optional compression in a custom section, and a caller that runs on after any refused exec). The kernel image stays ELF (CLAUDE.md, pinned). An SDK app builds one .exe for Windows and Impossible OS. Reversing it costs the PE loader hardening and the SDK's build-target change, more for every app shipped as PE.

## Q164 (05-storage-filesystems/TODO-02, TODO-06): IXFS or NTFS on the system disk?

NTFS on the system disk would let Windows read it directly, but no licence-compatible implementation exists (NTFS-3G is GPL-2.0), Microsoft publishes no specification, and its $LogFile must be followed exactly or a Windows chkdsk damages the disk. IXFS still has to become crash-safe either way.

A: (operator, 2026-12-17) IXFS stays the native system file system, crash safety first (the redo journal in TODO-06's Subsystem Verification before any new IXFS feature), and NTFS read/write (TODO-02) is first-class for Windows disks. Reversing it means a from-scratch NTFS with exact $LogFile behaviour and stopping IXFS.

## Q165 (02-kernel-core/TODO-19 section 4, 10-platform-services/TODO-07 section 11): how is a native PE program signed?

Q163 makes PE32+ the native program format, so EIF's own signature block (02-kernel-core/TODO-20 section 11) will not ship. A signed PE carries an Authenticode `WIN_CERTIFICATE` (PKCS#7 SignedData over the image digest with the checksum, certificate-table entry and certificate table excluded), which Windows tools and signtool already produce. The TODO-19 section 4 item asked whether to invent a simplified `wCertificateType` instead.

A: (run decision, 2026-12-18) Real Authenticode, `WIN_CERT_TYPE_PKCS_SIGNED_DATA` only, parsed with the vendored Mbed TLS PKCS#7 and X.509 code; the signer certificate's key must chain to a code-integrity trust anchor, and Ed25519 anchors stay valid for Impossible OS's own signer. No custom certificate type. Reversal: drop the PKCS#7 path and define a custom one, which every Windows signing tool would then not produce.


## Q166 (02-kernel-core/TODO-12 section 51): what does an IXFS mount do with a volume a crash or damage left inconsistent?

Until the redo journal (05-storage-filesystems/TODO-06 section 1) carries a whole change as one transaction, a crash can leave an entry naming a freed inode, a block in use that the bitmap calls free, or free counts that drifted. The allocator would then hand out an inode or a block something still names. The choices were to check nothing at mount (Windows marks a dirty volume and runs chkdsk at boot), run the full repair tool, or check once and repair only what a crash can leave.

Changed 2026-12-18 after the watcher's steer: a repair only ever adds. The inode table has no checksum, so one wrong read of it could clear a live name. The mount check and the repair tool now mark blocks in use and recount free space, and clear, free or lower nothing. An entry naming a free inode is kept and that inode is withheld from the allocator in memory until the next mount. The cost is leaked space after a crash until the redo journal reclaims it.

A: (run decision, 2026-12-18) A writable IXFS volume is checked once at mount, before it is published, reading only: one inode-table pass and a walk of every folder. What a crash leaves is put right: in-use blocks are marked, the groups are rebuilt and both free counts are recomputed. Anything else (a cross-link, a bad or doubly named inode, an entry naming an inode past the table, two alike names in a folder, a folder without one "." and one ".." naming its parent, a listing past its blocks, a malformed inline inode, a damaged listing, an unreadable block or refcount table) mounts the volume read-only with a line naming what was found. Orphans and blocks marked but unused are left alone. The check's scratch is capped at 16 MiB; a volume past that mounts unchecked and the per-create checks of section 49 still guard it (superseded by Q170: it mounts read-only). A flush stops at its first failed write, and a read-only volume writes nothing at the device layer (`ixfs_disk_write`), so a failed repair leaves a prefix that the next mount finishes. Any write that fails during a repair or a create's undo makes the volume read-only through one helper (`ixfs_enter_read_only`): what the cache holds still reads, nothing owed is written, as a journal abort does on ext4 (errors=remount-ro). The repair tool (`ixfs_fsck_volume`) repairs only when the scan and the journal were read whole and nothing that decides ownership (a superblock field, an inode, a name) is damaged. A rename onto a name another entry holds is refused, so normal use never makes two entries alike. The repair tool never writes the journal: nothing replays it yet (Q93), so a journal out of contract, or one holding writes not yet replayed, stops every repair and is left for the redo journal's recovery. A data-checksum mismatch is reported before any write but does not stop a repair, because a flush writes blocks before the checksum table and a crash between them leaves one. An extent map that does not cover exactly `i_blocks` blocks is damage, the rule the file operations already apply; an inline inode owns no extent and no block. Only an all-zero journal header reads as a journal never written, at mount and in the repair tool alike: every formatter signs it. The repair tool compares only the refcount entries the disk keeps (two blocks), where 0 and 1 both mean "not shared", and writes none; the rest of the table is filed with the CoW refcount item. A folder or snapshot block whose checksum fails is never grounds for a repair: the repair tool refuses, and the mount goes read-only when an entry would be cleared from one; a crash between a flush's blocks and its checksum table leaves the same mismatch, which stays read-only until the redo journal (05-storage-filesystems/TODO-06 section 1) removes that window. Reversal: drop the `ixfs_mount_check` call in `ixfs_mount_volume`; the flush and read-only write rules stand on their own.

## Q167 (02-kernel-core/TODO-12 section 51): what does the IXFS repair tool do with an inode no folder names?

An unnamed inode is either one a crash left between freeing its name and freeing it, or a live file whose name damage took (a cleared entry, a folder whose size shrank). The repair tool freed every one, which erases the second kind. e2fsck reconnects such inodes under lost+found and chkdsk under found.NNN.

A: (run decision, 2026-12-18) The repair tool reports every unnamed inode and frees none, empty or not; the run then fails, so it is never called clean. An earlier form freed the empty ones, which rested on a read nothing can check. Reconnecting such files under a found folder, or reclaiming them, belongs with the redo journal (05-storage-filesystems/TODO-06 section 1). Reversal: a pass that frees unnamed inodes, with proof of each one; until then they cost an inode and their blocks.

## Q168 (02-kernel-core/TODO-14 section 17): how does a hive file prove its payload whole?

The hive header CRC covered only the 4 KiB header, so a payload torn or damaged after its header was written could still parse and be loaded, or promoted over a good copy.

TODO-14 section 17 shipped it on 2026-12-19, without reading version 1.

A: (run decision, 2026-12-18) Hive format version 2 stores a CRC32 of the payload in the header's former `reserved0` field (`data_crc`, under the header CRC). Every reader checks it. (This answer first let version 1 load unchecked; the next one replaced that before it shipped.) Reversal: drop the check in `hive_check_payload`.

A: (run decision, 2026-12-19, replaces the part about version 1) Version 1 is refused as damaged. Three review passes in a row found another way for its unchecked payload to be taken half written, and only development builds (March 2026, and one of 14 December) could have written such a file; no build loads hives at boot today, so refusing it loses no setting anyone uses. What becomes of such a file already on a disk: it is not read; a load takes a whole version 2 journal or backup beside it, else the system keeps its defaults, and the next save writes a version 2 hive over the file without a backup of it, so its settings are gone. Reversal: accept version 1 again in `hive_header_fields_ok` and skip its payload check, which brings that fault back.

## Q169 (02-kernel-core/TODO-12 section 51): does an IXFS listing that fails its checksum mount read-only?

Round 14 asked for read-only on any listing checksum failure, since entries swapped by damage parse as well as the real listing. A flush writes a listing block before the checksum table, so a crash between the two leaves the same mismatch over a sound listing, and no repair can tell the two apart today: read-only there would leave a volume no tool makes writable again after an ordinary power loss (the failed mount repair test hits exactly that).

A: (run decision, 2026-12-18) Keep it writable when the structure checks find nothing (a second name for a file, a name past the end, a free or missing target all still mount read-only); the redo journal writes a listing and its checksum as one record, and from then any mismatch is damage and mounts read-only (05-storage-filesystems/TODO-06 section 1). Reversal: one condition in `ixfs_mount_check`; doing it before the journal costs a read-only volume after any crash in a folder flush.

## Q170 (02-kernel-core/TODO-12 section 51): what decides whether an IXFS volume mounts writable or the repair tool writes, and what happens when the mount check cannot afford its scratch?

Rounds 14 and 15 each found three writes allowed on evidence never proven (a failed read, a zero checksum entry, an inode count past the table, a dropped write). Each was a separate condition in a separate place. The mount check also skipped volumes whose counts needed more than its 16 MiB of scratch, and mounted them writable unchecked.

A: (run decision, 2026-12-18, after the watcher's steer) One default-deny predicate, `fsck_gate()` in `src/kernel/fs/ixfs/ixfs_fsck.c`, makes both decisions for the mount check and every repair pass. It allows only on positive evidence: every read made, the tables loaded whole, no write lost, every folder and snapshot block read under a stored checksum that matched (a zero entry is `unverified_blocks`), every folder reached from the root, the on-disk superblock sound in itself and equal to the mounted one byte for byte (the free counts and journal sequence a mounted volume keeps in memory aside), every snapshot followed whole, and no ownership damage. The superblock's stored checksum must equal the computed one, so a 0 left by a lost checksum mounts read-only. In the block table 0 means none was stored, so a block whose CRC32C is 0 stores 1. File data with no stored checksum is an error (`unverified_data`) that does not stop a repair, since no repair rests on it. A mount check that cannot run (over its budget, which only an inode count in the millions reaches) mounts read-only with a line saying why; the redo journal (05-storage-filesystems/TODO-06 section 1) removes the need for the whole-volume scan. Reversal: allowing an over-budget volume writable again is a one-line change, at the cost of a writable mount whose ownership was never checked.

## Q171 (02-kernel-core/TODO-12 section 52): which device faults does IXFS defend against, and where?

Five findings in one evening each named another read that a device could answer with wrong bytes and success. A second read in every metadata cache miss answered them one read at a time, slowed each miss, and left the next read as the next finding. NTFS and ext4 do not read twice; ext4 detects this with metadata checksums.

A: (run decision, 2026-12-18, after the watcher's steer) A device may fail a read with an error, and may lose, tear or reorder writes at a power cut. Wrong data returned with success is caught only by a stored checksum. The mount check, which runs once, keeps reading the inode table twice because that table has no checksum yet, and reads a listing again when its checksum fails; the everyday read path reads once. Checksums for the inode table and the checksum table, written with their blocks as one record, belong to the redo journal (05-storage-filesystems/TODO-06 section 1). A review finding that needs wrong data with success is answered by this and is not a defect of the section under review. Reversal: a second read at the cache fill is about 45 lines, at the cost of one more device read on every metadata miss.

## Q172 (05-storage-filesystems/TODO-06 section 1): how does IXFS make a crash and a damaged block safe, and what does it cost the disk format?

The journal today holds only commit records and no data, so nothing can be replayed; the inode table, the bitmap and the checksum table have no checksum, and a block whose checksum does not match is logged and used.

A: (run decision, 2026-12-19) One redo journal for all metadata. A transaction is every changed metadata, bitmap and checksum-table block and the superblock; whole blocks go to the journal, each with a checksum, then a flush, a commit record, a flush, the blocks in place, a flush. Recovery replays whole transactions only. New file data is written before its commit; a write over existing data goes through the journal with its checksum. No changed block reaches its place before the commit. Every read into the cache is checked: a mismatch or a missing checksum fails the read and makes the volume read-only. Commits come at a flush, when room runs out and about every 5 seconds. This is format version 3 (a larger journal, a checksum for every metadata block); a version 2 volume mounts read-only, and the larger inode of section 2 becomes version 4. The section is split when it starts: volume basics, the extent engine, snapshots and the reclaim of leaked blocks become sections of their own. Reversal: before it ships, nothing; after it, version 2 code cannot write a version 3 volume.

## Q173 (02-kernel-core/TODO-35 section 1): once hives load at boot, which registry values come from the disk and which from this boot?

Every default was written without looking at each boot, and hardware facts sat in saved hives. Loading hives into that would undo a changed setting, or show the disks and firmware of an earlier boot.

A: (run decision, 2026-12-19) The hives load first and a default is added only where there is no value. Facts of this boot go into volatile keys and are never saved; `HKLM\HARDWARE` stops being a hive, as on Windows. The automatic heap limit is not stored. A boot that runs the kernel tests neither loads nor saves, because the tests change settings at will. Cost: a default the user deletes comes back at the next start; a version number of the defaults in each hive would close that. Reversal: one table row for `HARDWARE` and the volatile option at each writer; no disk format changes.

## Q174 (02-kernel-core/TODO-14 section 20): do registry readers need a shared lock?

One exclusive lock guards the registry, taken with interrupts off. A reader/writer lock would let readers on several CPUs go at once, at the price of a dearer take for everyone and a rule for writers that wait.

A: (run decision, 2026-12-20) No. Measured with a counter patch that does not ship, under KVM on an i5-11600K, over a boot to the desktop and a minute after it: 468 takes on 2 CPUs and 496 on 4, none of which found the lock held; the lock was held 2.2 ms and 1.6 ms in all, and 0.22 ms and 0.18 ms at the longest. Every take was on the first CPU, because the other CPUs run no scheduled threads yet, so this says the load is small, not that it never meets. The same numbers are taken again once threads run on every CPU (03-memory-concurrency/TODO-07 section 3), and a wait that matters there reopens the question. Reversal: `reg_enter()` and `reg_leave()` are the only two places that know the kind of lock.

## Q175 (02-kernel-core/TODO-35 section 7): what does a registry save write, and how does a load know which journal to trust?

A save wrote the whole hive three times (journal, backup, hive) through one journal. The roadmap asked for two alternating journals as Windows NT has them, with dirty pages, a commit marker and a sequence number.

A: (run decision, 2026-12-20) Two journals in turn, each holding one entry of the last save that used it: only the 4 KiB pages that change. An entry is laid over the hive, or over its backup, and the result counts only if the hive's own checksums prove it whole and it has the entry's sequence number, so one write and one flush make an entry, no commit marker is needed, and nothing rests on the entry being right and no journal has to be cleared. Over a whole hive only an entry counts that was made against that hive and not marked installed, and the older of the two only while the newest is such an entry too (a save cut short in its own journal), so a hive file restored by hand wins: a save ends by marking its entry, and one an earlier save left unmarked, on the device, and a start that loads the hive marks it when a crash left it unmarked. Without a whole hive the state with the highest sequence number wins, whether an entry over the hive or the backup, or the backup alone, and it is held while the backup is unreadable or of a newer format. A save fails rather than touch the hive without its backup (a backup that has to be kept is renamed first, and with no free name the save fails), so no state ever rests on two journals; one damaged file costs nothing, and two damaged after a save, in pages the newest entry leaves out, cost that save; round 2 removed the chained state that allowed it. Accepted: a note that the disk lets nobody overwrite or delete can make two failed reads that were not at consecutive starts count as such, and the file is then only renamed. A kept file goes alone: until 2026-12-20 a copy of the others went with it, under one number, and finishing such a set after a crash gave a finding in each of four reviews, while a lost file costs no finished save without them; and a refused allocation anywhere during a read makes that read count as short of memory, so the hive is held one start longer. The whole backup written once, by the first save after a hive is made, is accepted: at most 1 MiB per hive, on the saving thread. A hive put back from another system between a power cut in a save and the next start, when it is the very hive that save started from, gets that save again: the files are the same as after the cut. Windows tells them apart by a mark in the hive itself, set before each log write; here that would be one more write and flush of the hive in every save, so the manual says to delete the journals with such a restore. A `.log` file of the one-journal format is ignored: only development builds wrote one, and the hive and its backup are beside it. Reversal: cheap. The hive file keeps its format (the sequence number is in former padding, where an older file has 0), so going back means one journal of whole images again.

## Q176 (02-kernel-core/TODO-35 section 9): how does a registry save keep the last acknowledged state through a cut and the loss of any one file?

Section 7's journal held only the pages that changed, laid over the hive or its backup. Every case its review found was a step that rewrote or recreated the one file such an entry rested on, and each fix closed one step and exposed the next (section 7, 17 passes).

A: (run decision, 2026-12-21) Both journals hold the whole hive. A save writes and flushes a full entry to the journal the last save did not use, and only then writes the hive over its changed pages; the backup is no longer written, and a save that writes tries to delete one an earlier build left. (Q178 refines which journal is written, and repairs a hive that is not whole first when both journals rebuild a whole hive by themselves.) Then every state that matters is whole in a file the save does not touch: the newest journal and the hive each hold the newest acknowledged state once a save completes, and while a save runs the other journal and the hive still hold the one before. Losing any one file after a cut leaves the last acknowledged state or a newer whole one, with no base to compose, so growth, a recreated file and a lost journal are one case, not several. A load still reads a backup and a partial entry written by an earlier build, and a save that writes tries to delete the backup, again at the next such save when another program had it open. Cost: an entry writes the whole hive where a partial one wrote its changed pages, which the backup write it replaces cost already, so a save writes about what it did. Reversal: go back to partial entries and composition (section 7 at a85224ea9), and reopen every growth and lost-file case of section 9.


## Q177 (02-kernel-core/TODO-35 section 9): should a hive load recover the readable sectors of an IXFS block whose read fails?

Section 7's review asked for an IXFS recovery read that returns the sectors of a final block whose whole-block read fails, so a hive whose fault lies beyond its payload still loads.

A: (run decision, 2026-12-21) No. IXFS proves a block by one CRC over the whole block, so bytes read from a block that fails that check cannot be proved, and a reader that took them would trust unproved bytes. Since Q176 the newest journal holds the whole hive, so a hive file that cannot be read loses nothing: the journal loads and the next save writes the hive anew. Reversal: an IXFS read that returns sectors under a separate per-sector check, which needs a per-sector checksum the format does not have (a format change).

## Q178 (02-kernel-core/TODO-35 section 9): how does a registry save choose the file it writes over, after three review rounds found new cases of the same choice?

Rounds 1 to 3 of section 9's review each found a sequence of failed or cut saves after which the save wrote over the one journal that still held a whole state: a journal number, a matching hive number or "the other one" was taken as proof of what a file holds.

A: (run decision, 2026-12-21) The save decides from what each journal rebuilds by itself, laid alone and proved by the hive's checksums (hive_set_alone), never from a number. It never writes over the journal its loaded state came from; beside a hive that loaded it writes a journal that rebuilds nothing by itself, else the older; it writes over one of two self-sufficient journals only after rewriting a hive that was not whole; an unchanged save is skipped only while such a journal holds the hive's state. Regression: the cut-and-loss test of every write with an entry of an earlier build over a damaged hive, and two FAT32 sequences of failed saves. Reversal: drop hive_set_alone and choose by number again; one lay of each journal per save is the cost kept.

## Q179 (02-kernel-core/TODO-35 section 10): when does an IXFS read note the file's access time?

An unchanged registry save read its files and then flushed them: every IXFS read wrote the inode's access time, so a save that changed nothing still wrote five blocks.

A: (run decision, 2026-12-21) As Linux's relatime, the default on Linux since 2.6.30: a read notes the time only when the file changed since its last noted read or the noted time is a day old (IXFS_ATIME_INTERVAL), and never moves it back: a noted time at or past now (one SetFileTime put in the future, or a machine with no clock, where now is 0) is left as it is. Windows turned last-access updates off by default in Vista, and has managed them by volume size since Windows 10 1803. Reversal: one function in ixfs_ops.c (ixfs_note_read), and the test that a read is no write.

## Q180 (02-kernel-core/TODO-35 section 10): what does a registry save do beside a journal whose hive is for a newer or larger system?

The round 1 review of section 10 found that the check of what a journal makes by itself took such a journal for one that makes nothing, so a save could write over the only copy a newer system wrote.

A: (run decision, 2026-12-21) The save is refused and logged, and neither journal is written, as the backup of such a hive is kept. Windows does not load a hive of a newer format at all. Reversal: one line in `hive_set_alone_one`; the cost is that a system booted after a newer one saves no registry change until that journal is removed.

Redesign (2026-12-21, after the same class came back in three review passes): which files are another system's is decided in one place, by the reader. A journal whose sum proves it but whose fields say a newer format or a larger hive (`hive_log_for_other`) reads as unread in `hive_set_read`, so every save is refused by the rule that refuses any unread copy; a hive header the same way (`hive_not_ours`); and the journal a save would write over has its embedded hive's header checked before any write (`hive_set_target_ok`). Reversal: the reader's one branch, and the cost is the same as above. The fifth reconciliation pass found the class again at the main hive and the installation mark, so the per-site checks were replaced (operator rule, CLAUDE.md section 7; recorded under the section's completion review): one predicate, `hive_set_writable`, answers for every file a save or a start writes over, marks or deletes. It allows a file only when there is none, or when the save holds all of it, read to its proved length and alike in both reads (`hive_set_body`), and its reader judged it this system's or damaged; anything else refuses. `hive_check` judges a hive another system's (newer format, larger data, more keys or values) before it judges any field damage. The class regression is `test_hive_writes_one_rule`, which drives each kind of foreign file through a changed save, an unchanged save and a start's load. Reversal: the one predicate; cost as above. The sixth pass refined the predicate, not the shape: every mark is checked before the first is written, and a held set marks nothing. The seventh pass found the damaged-journal read was a side door (no identity check, a leak, a reread after the mark, a cap), so it was removed: the reader alone judges a file whose own header proves nothing, once, from a bounded read of two pages compared with its first read. A torn journal of ours (a hive this system made at its first page) is written over; anything else is renamed aside unread, so nothing in it is lost and the save goes on. Refusing instead was rejected: every journal a power cut tears would block saves until a person acted. Reversal: refuse instead of rename in `hive_set_writable`, one line.

Redesign under the completion review (2026-12-21, eighth and ninth reconciliations; the Watcher read every wave since 17:00 as one class, a save destroying a file on an ownership judgement). The ownership checks now decide only whether the save may go on and which files are moved aside. They never decide what is destroyed. The rule:
- The hive set is the unit of ownership. If any one of its files proves it belongs to another system, the whole set does: every save refuses, changed or not, and a start holds the hive. A file proves this through its own header at any position, or through a hive at its second page when its first page is no hive's header. A newer-format backup now holds the hive too: the FAT32 test said otherwise and was changed.
- A file is written over or deleted only once it is proved ours, and only if two reads of it agreed. Proved ours means a whole file whose header sums and holds fields this system reads; a journal a crash tore, holding this system's hive at its entry's first page; or an empty file. A journal that makes no whole hive is read a second time before a save writes over it, so a read that goes wrong once refuses the save instead of choosing the target.
- A journal that proves nothing either way (short or unrecognised) is renamed aside byte for byte before the first write. If the rename fails, the save refuses. A backup that proves nothing stays where it is: a save only ever deletes a backup, and an entry of some pages may still rest on it. Renaming it first lost a finished save when the save after it was cut short.
- A file that changed between reads, or does not read, refuses the save, and a start holds the hive.
One exception is kept: a main hive whose header proves nothing is written over. Such a main is our own cut write. It is rewritten whole first only while the journals alone hold whole states (Q178), and otherwise only after a journal of the same state is on the device. Keeping it aside instead filled the kept names under the cut-at-every-write test (27 failures).
The class regressions:
- `test_hive_writes_one_rule`: twelve kinds of file, each through a changed save, an unchanged save and a start, except one case run only through a changed save.
- `test_hive_reads_twice_before_writing_over`: a file whose first pages change between two reads. Q182 replaced the second read of a whole journal or backup.
Reversal: one predicate (`hive_not_ours`) and one table in `hive_set_writable`.

## Q182 (02-kernel-core/TODO-35 sections 10 and 11): how does a registry save keep the last state when a file it reads may be read wrong?

A save chose what to write over from what each file seemed to hold. One wrong read could make the only copy of the last state look like nothing, and each review pass found another file or order where that lost it: a journal, the backup under a partial entry, then the hive itself.

A: (run decision, 2026-12-22) A save acts at once only on what is proved to be there, never on what seems to be missing: the hive and a journal both hold the last state, and no other journal, backup or `X.new` has a higher number; or the state came from `X.new`, and each journal with a higher number read twice alike and makes no state; or none of the five files is there, so there is no state to lose. In every other layout it first writes all of the new state to `X.new.part`, reads it back, renames it to `X.new` and has the device hold it, and only then writes a journal and the hive. `X.new` is deleted last. A start takes it when no save as new was finished, after a journal of a later save cut in turn. This replaces the choice of target by what each journal makes alone, the order that wrote a damaged hive first (Q178), and the second read of each rejected file. Cost: a save after a crash, or over an earlier build's files, writes the hive once more; an ordinary save writes and reads what it did. The class regression is `test_hive_save_loses_nothing`: fourteen layouts, the save cut at every write with sound reads, and each read of it wrong in turn (with a wrong read, nine layouts are cut at every 16th write and five at every fifth, the start moving with the read), with `test_fat32_hive_only_its_own_file` for a file system that frees the name first; its first run found a journal pending over the hive that a wrong read hid, which is why `X.new` also loads over a whole hive. Reversal: `hive_set_safe` returning 1 gives the plain order back, and the losses with it.

Changed 2026-12-23: the second read is no longer made file by file. Each pass had found another file or order without one, so the one reader of a hive's files (`hive_read_bytes`) now answers only with what two reads in a row gave alike, and a file that keeps differing counts as unreadable. It covers one wrong read of any sector, valid or not. Cost: each hive file is read twice at a start and at a save. Later the same day the rule was carried to the two reads below the hive: FAT32 uses a sector of the FAT or of a folder only when two reads of it agree (`fat32_read_dir_sectors`), so no name, length or place comes from a single read and no change writes a wrong one back, and a journal's mark is written with its whole page, so no write reads a journal's sector first.

State (2026-12-23): the reviewer's provider refused the passes of 2026-12-22, so the fallback reviewer of Q185 read them; its findings are items of section 10 of TODO-35.

## Q181 (02-kernel-core/TODO-35 section 10): what do IXFS's v2 inodes keep of SetFileAttributes, and in what clock are IXFS times?

`ixfs_vfs_set_attr` wrote FILE_ATTRIBUTE_* bits into the Unix permission bits, and IXFS stamped times with the uptime while SetFileTime and every reader used Unix seconds.

A: (run decision, 2026-12-21) Read-only is the write bits, as Samba and WSL map it; archive and normal are accepted and keep nothing; hidden, system and the rest are refused until the v3 inode's `i_win32_attrs` (05-storage-filesystems/TODO-06 section 2), never accepted and dropped. Every IXFS stamp is Unix seconds from the wall clock (`ixfs_now`), and the NT layer turns VFS times into FILETIMEs with no fixed epoch, 0 for a time not kept. Reversal: the mapping is one function; the clock change leaves times stamped by earlier builds as small numbers, which read as 1970 and are refreshed by the next write.

## Q183 (05-storage-filesystems/TODO-06 section 1): how does the redo journal of Q172 lay out, order and retire its transactions?

Q172 fixed what a transaction holds and the order of its flushes. It left open what keeps a committed transaction whole while the next one is written, how an operation that fails is undone, what new data may skip the journal, and what checks the checksum table itself.

A: (run decision, 2026-12-22; revised the same day after the plan pass) Two journal areas used in turn, each for one whole transaction, so the last committed one is never overwritten and no record has to retire it: a commit costs two device flushes. The commit record is one sector, which a device writes whole or not at all, so a bad record is damage and never a cut: recovery takes the higher number or replays nothing, and never falls back to the older transaction. A block goes in place before the commit only when the running operation allocated it; every other write goes through the journal, an overwrite of a block allocated earlier in the same transaction included, and an operation's changes stay its own until it succeeds. A block the last commit calls used is not handed out again until the next commit, so no revoke record is needed. Journaled blocks wait in a store of their own, sized as an area, and never in the 64-block cache, whose evictions write home. An area holds every bitmap block plus 64, so a mount repair over all 256 groups is one transaction. Operations change memory only and join one running transaction when they end; a failed one undoes itself in memory. A checksum-table block gives up one entry for its own CRC, and the superblock, which is in every transaction, holds one CRC over all of those, so an older copy of a table block is refused. A read that fails its check commits what is owed first, then makes the volume read-only, so a damaged block never costs an acknowledged write. The host mount tool reads version 3 and does not write it, because its writes have no transaction.

Limit: a commit record that reads back as its older copy after its own flush completed is not told from a cut before it was written. A device that undoes a completed flush is outside the fault model of Q171, and no layout on that device alone settles it.

Costs: two areas of 68 blocks or more (272 KiB each) on a volume of 32 MiB and up, about 1.3 MiB each at 32 GiB; an overwrite is written twice, in parts; a change is on the disk only after a flush or about 5 seconds, as on Windows and Linux, where today each write goes out at once; a version 3 volume is read-only from a Linux host. Reversal: before version 3 ships, nothing; after it, the layout is fixed by the format number.

## Q184 (12-user-platform-sdk/TODO-06 section 9): under what licence may a closed-source app link the SDK's runtime?

A: (operator, 2026-12-22) GPL-3.0 with a linking exception modelled on the GCC Runtime Library Exception. The kernel stays GPL-3.0-only. The exception's text is checked against every vendored library the runtime links before it is applied. Reversal: hard once apps ship, since a permission given with a released runtime cannot be taken back for that release; before the first SDK release it is a change of text.

## Q185 (00-infrastructure/TODO-12 section 16): what counts as the same candidate, and how long does a section stay with the fallback reviewer?

The operator decided on 2026-12-22 that Gemini 4 Neon at high effort reviews a section Astra's provider refuses twice in a row, and that main signs the section off on record when Gemini cannot either. Two points were left open.

A: (run decision, 2026-12-23) The two refusals have to be on one candidate, the same commit and working tree. From then on every pass of the section goes to Gemini, its fix commits included, until Astra returns a verdict: asking Astra twice again after each fix would send it the text its provider has just refused. Refusals on two different candidates do not open it. An end without a review is `no usage` or `no verdict`; a Gemini refusal and a time-out of its pass both read as `no verdict`.

Costs: a section can finish its chain without Astra. Each receipt and the stamp say so. Reversal: take `[fallback]` out of `.conclave/reviewers.toml`, and the dispatcher refuses such a section again.

## Q186 (05-storage-filesystems/TODO-06 section 1): does the host mount tool keep its writer for version 2 volumes?

`tools/ixfs-mount` could create, write, rename and delete on version 2 volumes. Three review rounds running found another way for it to lose files: a change cut short, a bitmap it did not check, a truncate that only said it had worked.

A: (run decision, 2026-12-23) No. The writer is removed and the tool only reads, opening the image for reading. Nothing makes version 2 volumes any more and the kernel itself mounts them read-only, so the writer served no volume in use. A writer for version 3 belongs in the volume's journal and is an open item in 14-host-tools/TODO-02 section 6. Reversal: revert the commit that removed it (about 900 lines).

## Q187 (08-graphics-ui/TODO-01 sections 12, 14 and 23): which system sound files does the OS take, who reads them, and who names the default set?

The operator decided on 2026-12-23 that icons, cursors, wallpapers and sounds each have a public repository of their own and that the OS imports them. Impossible Sounds holds each sound twice: masters of 48 kHz, 24 bit, stereo, and files of 22,050 Hz, 16 bit, mono made for the OS. Its manifest names Four notes as the default.

A: (watcher decision, 2026-12-23) The OS takes the files made for it, as the correction 1798054571962587-8acfff asks. One decoder reads them, the SDK's WAV decoder of `10-platform-services/TODO-01` section 3, in place of the second parser that `09-desktop-shell/TODO-02` section 7 planned, and the mixer converts rate and channels. The default is the set Impossible Brand's `defaults.json` names, and until that file has a `sound_set` the one the sounds' own manifest names.

Costs: system sounds wait for the SDK's decoder and the mixer, so their row moved behind both. Reversal: map `masters` in place of `os-format`; nothing else changes, because no section states a rate the code relies on.

## Q188 (00-infrastructure/TODO-12 section 16): who reads a review pass while Codex has no usage left?

Codex runs out between 26 and 27 December 2026 and is back on 30 December. Until now a pass it could not read was an outage: the review was owed, and pushes waited for it.

A: (operator, 2026-12-25) "use agy with Gemini Neon as a reviewer backup", and work never stops for a review.
A: (run decision, 2026-12-25) The dispatcher asks Codex for every pinned pass. When Codex ends it with its usage limit, the fallback of Q185 reads it in the same dispatch, and the receipt carries `reviewer` and `refusals[0].why` = `usage`. The stored usage figure is not consulted: it stays at zero after a top-up, and Codex also runs on credits. When agy has no usage or gives no verdict, the section is stamped with the missing pass on record, as Q185 says. Every other failure of Codex is still an outage. Reversal: revert one commit.

## Q189 (05-storage-filesystems/TODO-06 section 1): which disk faults must IXFS survive, and which may end in a refusal?

Forty review passes had no written answer, so each could combine one more pair of faults.

A: (run decision, 2026-12-26) After a power cut at any write: one read that goes wrong costs nothing; one block that never reads costs what stands in it (metadata: the volume is read-only; file data: only its reads fail), and refuses the mount only when the disk holds that once and a mount needs it (superblock, bitmap, root inode, its checksums, the journal of a commit that is not in its place, or where that cannot be told). A mount refused over the journal writes nothing and leaves it as it is, so C: can take the other boot slot; one refused over another block may have finished the last commit first, which loses nothing; a damaged journal with no commit waiting mounts read-only. Two or more faults may refuse the mount or leave it read-only with a message, but never write over good data, never drop a commit in silence, never report success. The same wrong content twice from one place, and a flush the device did not do, are outside. Tested over both readers. Reversal: change the text here, in `docs/storage/ixfs-core.md` and the expectations of two kernel and two host tests; no format change.
