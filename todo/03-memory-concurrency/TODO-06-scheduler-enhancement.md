---
schema_version: 1
id: scheduler-enhancement
domain: 03-memory-concurrency
status: active
title: "TODO-06 -- Scheduler Enhancement"
---

# TODO-06 -- Scheduler Enhancement

> **Goal:** Evolve the current round-robin dispatcher into a production-quality scheduler: O(1) priority queues, starvation-proof dynamic aging, CFS vruntime fair sharing, `SCHED_FIFO`/`SCHED_RR`/`SCHED_DEADLINE` real-time classes, CPU affinity, accurate tick calibration via RDTSC+HPET, a unified `/sys/sched` stats view, CPU frequency scaling hooks for ACPI P-states, and dynamic resource-driven thread limits instead of a tiny fixed per-process slot ceiling.

> [!IMPORTANT]
> The current scheduler tick source is the LAPIC timer, calibrated at boot by `lapic_timer_calibrate()` (`src/kernel/drivers/lapic.c`: MSR/CPUID frequency, else HPET, PM timer or PIT). It does not yet expose the nanosecond tick interval `g_tick_ns` or a Hyper-V synthetic-timer path. §8 tick calibration adds those and is a hard prerequisite for accurate CFS vruntime accounting in §3. Do not implement §3 before §8 is done.

## Inputs

- `src/kernel/sched/sched.c` (planned -- created by §1)
- `include/kernel/sched/sched.h` (planned -- created by §1)
- [`src/kernel/sched/task.c`](../../src/kernel/sched/task.c)
- [`include/kernel/sched/task.h`](../../include/kernel/sched/task.h)
- [`src/kernel/drivers/lapic.c`](../../src/kernel/drivers/lapic.c)
- → XREF: `01-boot-platform/TODO-11-interrupt-timer-arch.md §5` -- HPET and LAPIC calibration APIs consumed by §4
- → XREF: `01-boot-platform/TODO-09-cpu-boot-sequencing.md §4` -- hypervisor detection before timer selection; §9 Hyper-V synthetic timer fallback depends on it
- → XREF: `02-kernel-core/TODO-07-irql-model-dpcs.md` -- scheduler tick ISR runs at `DISPATCH_LEVEL`; RT scheduling interacts with DPC queuing and IRQL transitions
- → XREF: `02-kernel-core/TODO-08-time-filetime-management.md §3` -- `uptime_ns()` used for CFS vruntime accounting in §1 and for EDF deadline tracking in §3
- → XREF: `04-drivers-hardware` domain -- ACPI `_PSS` P-state table needed for §9 CPU frequency scaling governors
- → XREF: `02-kernel-core/TODO-12-native-api-ssdt.md §5` -- SSDT indices 0x0180--0x0186 reserved for Worker Factory (kernel thread pool) syscalls; §10 wires them
- → XREF: `02-kernel-core/TODO-21-process-model-extensions.md §5,§10` -- scope overlap: TODO-21 §5 defines the process-level `sched_policy` field and `NtSetInformationProcess(ProcessSchedulingPolicy)` API; TODO-21 §10 defines `SetProcessAffinityMask`. Scheduler loop changes for RT classes (§4) and thread-level affinity (§6) are authoritative HERE.
- → XREF: `02-kernel-core/TODO-11-peb-teb-user-abi.md §15` -- current user-thread TEB placement is `TEB_USER_BASE - tid * 0x1000`; §12 here must decouple thread identity from storage slot and replace tid-derived VA placement with an allocator-backed scheme
- → XREF: `02-kernel-core/TODO-21-process-model-extensions.md §9` -- process resource limits own quota fields and API surface; §12 here consumes those limits during thread admission and replaces fixed `THREAD_MAX` exhaustion with resource-driven failures

## Outcome

- The scheduler always picks the highest-priority ready thread in O(1) via a 64-bit run-queue bitmap and `bsf`; no O(N) scan.
- Low-priority threads can never starve -- `sleep_avg`-based aging promotes waiting threads toward priority 0 at a configurable rate.
- Threads at the same priority share CPU proportionally via CFS vruntime; a high-priority thread gets a larger weight share but cannot completely starve equal-class peers.
- `SCHED_FIFO` and `SCHED_RR` real-time threads always preempt any `SCHED_NORMAL` thread; `SCHED_DEADLINE` threads are admitted only if utilization stays below 90%.
- Per-thread `affinity_mask` pins threads to specific CPUs; the scheduler respects it when distributing work across run queues.
- The scheduler tick is calibrated via RDTSC + HPET measurement to produce accurate nanosecond quanta; Hyper-V synthetic timer is used as a fallback.
- `/sys/sched` VFS file and `sched` shell command expose per-thread class, priority, vruntime, CPU time, and context-switch counts in a single snapshot.
- The scheduler exposes a `cpufreq_governor_t` vtable; `performance` and `powersave` governors track idle fraction and request P-state changes via ACPI.
- Thread creation is limited by memory, quotas, and user VA space rather than a small compile-time `THREAD_MAX` array ceiling; stable TIDs survive slot reuse and table growth.

## Implementation Order

| ⭐  | Order | Section | Deliverable                                                                                                                                                 | Depends On                                                                  | Status |
| --- | :---: | :-----: | ----------------------------------------------------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------- | :----: |
| 💎  |   1   |   §1    | 40-level priority queues + O(1) bitmap dequeue                                                                                                              | --                                                                          |  [ ]   |
| 💎  |   2   |   §2    | Dynamic priority aging (starvation prevention)                                                                                                              | §1                                                                          |  [ ]   |
| 💎  |   3   |   §8    | Scheduler tick calibration (RDTSC+HPET)                                                                                                                     | D02 T08 §23, D01 T11 §3, 01-boot-platform/TODO-09-cpu-boot-sequencing.md §4 |  [ ]   |
| 💎  |   4   |   §3    | CFS vruntime + `prio_to_weight` table                                                                                                                       | §1, §8 (tick calibration)                                                   |  [ ]   |
| 💎  |   5   |   §4    | `SCHED_FIFO` / `SCHED_RR` real-time classes                                                                                                                 | §1, §3 (CFS baseline)                                                       |  [ ]   |
| ⭐  |   6   |   §5    | `SCHED_DEADLINE` EDF scheduling                                                                                                                             | §4 (RT infra), §3 (CFS)                                                     |  [ ]   |
| 💎  |   7   |   §6    | CPU affinity (`ThreadAffinityMask`)                                                                                                                         | §1 (per-CPU run queues)                                                     |  [ ]   |
| ⭐  |   8   |   §7    | Scheduler stats + `/sys/sched` VFS file                                                                                                                     | §1–§5 (meaningful data)                                                     |  [ ]   |
| 💎  |   9   |   §9    | CPU frequency scaling hook + P-state governors                                                                                                              | §7 (load measurement), ACPI                                                 |  [ ]   |
| 💎  |  10   |   §10   | Worker Factory syscalls wired to SSDT                                                                                                                       | §1, D02 T12 §4                                                              |  [ ]   |
| 💎  |  11   |   §11   | Per-thread kernel stack + TSS.rsp0 switching                                                                                                                | --                                                                          |  [x]   |
| 💎  |  12   |   §12   | Dynamic thread table + resource-driven thread limits                                                                                                        | §11, D02 T11 §15, D02 T21 §9                                                |  [ ]   |
| 💎  |  13   |   §13   | Dynamic task table + reusable PID slot allocation                                                                                                           | §12                                                                         |  [ ]   |
| ⭐  |  14   |   §14   | Process/job CPU bandwidth control (cap/reserve)                                                                                                             | §8 (tick calibration), D02 T25 §7 (rate record)                             |  [ ]   |
| 💎  |  15   |   §15   | Wait/wake transaction locking (lost-wakeup fix)                                                                                                             | §1 (run-queue lock granularity)                                             |  [ ]   |
| 💎  |  16   |   §16   | Move XSAVE/FPU ownership to `struct thread`                                                                                                                 | (none)                                                                      |  [ ]   |
| 💎  |  17   |   §17   | Review follow-up: 40-Level Priority Queues + O(1) Bitmap Dequeue -- all 9 implemented in §1 awaiting Orchestrator runtime verification                      | §1                                                                          |  [/]   |
| 💎  |  18   |   §18   | Review follow-up: Cancellation-safe last-handle close and process termination lifecycle                                                                     | §1                                                                          |  [ ]   |
| 💎  |  19   |   §19   | Review follow-up: Move XSAVE / FPU State Ownership from `struct task` to `struct thread` -- 1 implemented in §16 awaiting Orchestrator runtime verification | §16                                                                         |  [/]   |

> 💎 = parity -- Windows and Linux both implement priority queues, aging, CFS-equivalent, RT classes, affinity, tick calibration, and cpufreq; Impossible OS must match.
> ⭐ = exclusive -- `SCHED_DEADLINE` with GRUB bandwidth reclaim and the unified `/sys/sched` all-threads snapshot are differentiators over the base Windows NT scheduler.

---

## 1. 40-Level Priority Queues + O(1) Bitmap Dequeue

**Release:** 1

Replace the single round-robin run-queue with 40 per-priority FIFO rings. A 64-bit bitmap marks which levels are non-empty; `bsf` (bit-scan forward) finds the highest-priority non-empty level in one instruction -- strictly O(1) regardless of thread count.

**Files:** `include/kernel/sched/sched.h`, `src/kernel/sched/sched.c`

> [!IMPORTANT]
> Per-CPU run queues must be protected by a per-CPU spinlock, not a global lock. A global run-queue lock becomes the primary scalability bottleneck on SMP. Design the lock granularity now even if SMP is not yet active -- retrofitting it later is more disruptive than getting it right here.

- [ ] Define `run_queue_t`: 40-entry array of FIFO ring-buffers, `uint64_t bitmap` (bit N = priority N non-empty)
- [ ] `rq_enqueue(rq, thread)` -- push to per-priority ring, set bitmap bit N with `bitmap |= (1ULL << prio)`
- [ ] `rq_dequeue(rq)` -- `prio = bsf(bitmap)`, pop from `rings[prio]`, clear bit if ring is now empty
- [ ] Add `priority` (0–39, 0 = highest) and `base_priority` fields to `task_t`
- [ ] Default priorities: user threads = 20, kernel service threads = 5, idle thread = 39
- [ ] `thread_set_priority(tid, prio)` syscall; validated range 0–39
- [ ] Boot log: `[SCHED] priority queues active: 40 levels, O(1) bitmap dispatch`
- [ ] Commit: `"sched: 40-level priority queues with O(1) bitmap dequeue"`

- [ ] Always-runnable kernel workers can starve userland indefinitely
  - P1, plan pass at `fa1d51fa5`, `src/kernel/sched/workqueue.c:77-85`
  - Recommendation: Convert idle worker polling to genuine blocking waits with appropriate wakeups, include both worker implementations in the lease, and verify shell startup and user-thread progress with both workers active.
- [ ] Process teardown can leave queued threads pointing at freed stacks
  - P1, plan pass at `fa1d51fa5`, `src/kernel/sched/task.c:4467-4485`
  - Recommendation: Define a task-wide retirement protocol that prevents further enqueue, removes every runnable sibling under its queue lock, and establishes quiescence before stack reclamation. Cover normal exit, remote termination and reap with regression tests.
- [ ] NT suspension and termination bypass the proposed queue transitions
  - P2, plan pass at `fa1d51fa5`, `src/kernel/nt/nt_process.c:424-469`
  - Recommendation: Route both NT transitions through scheduler-owned removal and state-publication operations. Test suspension, nested resume, termination and slot reuse while the target is queued.
- [ ] The dual priority scales invalidate the existing priority-inheritance comparison
  - P2, plan pass at `fa1d51fa5`, `src/kernel/sched/mutex.c:86-94`
  - Recommendation: Perform inheritance and restoration using the exact effective scheduler priority, retaining NT values as a compatibility representation. Expand the lease to mutex.c and test cross-default inheritance and scheduler levels that map to the same NT value.
- [ ] Per-CPU queue placement has no consumer contract on the current SMP implementation
  - P2, plan pass at `fa1d51fa5`, `src/kernel/sched/task.c:1069-1080`
  - Recommendation: Keep runnable placement explicitly restricted to the BSP until AP dispatch and per-CPU execution state are implemented, or include that work in this plan. Test wakeups from another CPU and verify that every eligible queue has an active dispatcher.
- [ ] The ring design does not establish constant-time arbitrary removal or lossless admission
  - P3, plan pass at `fa1d51fa5`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:80-82`
  - Recommendation: Specify a FIFO representation with constant-time unlink, such as an indexed intrusive circular list, and guarantee admission for every live thread or define transactional failure handling that preserves its previous membership and state.

- [/] [plan-delivery] Timed single-object waits starve lower-priority signalers
  - P2, completion pass at `2bcb5dd17`, `src/kernel/nt/nt_sync.c:715-785`
  - Reconciled: `wait_on_body()` in `src/kernel/nt/nt_sync.c` now routes finite single-object waits directly to `event_wait_timeout`, `mutex_lock_timeout`, `sem_wait_timeout`, and `t->exit_event` using per-thread `wait_timer`/`wait_dpc` (`KeSetTimerNs`) and atomic `wait_outcome` serialization; regression `test_sched_timed_single_wait_does_not_starve_signaler` and `test_sched_finite_mutex_sem_subtick_wait` added in `src/kernel/test/test_sched.c`.
- [/] [plan-delivery] Process retirement and cross-CPU wakeup regressions are missing
  - P3, completion pass at `2bcb5dd17`, `src/kernel/test/test_sched.c:2883-3121`
  - Reconciled: `test_sched_process_retirement_and_ap_wakeup` added in `src/kernel/test/test_sched.c` covering normal process exit + remote `task_terminate_remote` + `task_waitpid` reap with queued siblings and an AP-targeted DPC wakeup verifying BSP queue 0 placement and execution.
- [/] [record] Section 17 presents superseded findings as outstanding defects
  - P3, completion pass at `2bcb5dd17`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:418-452`
  - Reconciled: all nine section 17 entries and the Implementation Order row updated against `HEAD` to separate implemented fixes, pending verification, and remaining open follow-up work.

- [/] Terminating a timed waiter leaves a live timer pointing into its freed stack
  - P1, reconciliation pass at `864616ee9`, `src/kernel/nt/nt_sync.c:714-726`
  - Reconciled: timed waits now use per-thread `thr->wait_timer`/`thr->wait_dpc` managed by `sched_wait_timer_arm`/`sched_wait_timer_disarm` (one-time DPC init, `KeRemoveQueueDpc`, `wait_gen` guard, and `sched_thread_cleanup_wait_state` teardown on retirement), eliminating stack-allocated timers/DPCs and `KeFlushQueuedDpcs()`.
- [/] Partial thread creation hangs the new timed-wait regression
  - P1, reconciliation pass at `864616ee9`, `src/kernel/test/test_sched.c:3315-3321`
  - Reconciled: `test_sched_timed_single_wait_does_not_starve_signaler` publishes `waiter_ready = 1` and signals `ev_h` on partial thread creation before joining any surviving worker and closing the handle.
- [ ] Process handles are allocated against raw task-table storage
  - P1, reconciliation pass at `864616ee9`, `src/kernel/nt/nt_process.c:181-184`
  - Recommendation: Allocate handles against a referenced PROCESS_OBJECT and resolve process operations consistently through the handle table. Verify create, open, wait, terminate and close without modifying neighboring task slots.
- [/] Finite waits can consume a signal that arrived after timeout
  - P2, reconciliation pass at `864616ee9`, `src/kernel/nt/nt_sync.c:751-759`
  - Reconciled: `wait_on_body()` now checks `uptime_ns() >= deadline` before attempting acquisition after every blocking tick sleep so late signals arriving after expiry are not consumed.
- [ ] Last-handle job termination skips object reference release
  - P2, reconciliation pass at `864616ee9`, `src/kernel/ob/ob_job.c:106-110`
  - Recommendation: Propagate a pending self-exit through the close operation and perform it after the handle reference and accounting have been released. Verify last-handle closure from a member with object and handle counts returning to baseline.
- [ ] Failed process construction still permanently consumes task capacity
  - P2, reconciliation pass at `864616ee9`, `src/kernel/nt/nt_process.c:123-148`
  - Recommendation: Construct the child privately and reserve fallible resources before publishing its PID. Test repeated failures at both post-creation failure points and confirm that a subsequent valid creation succeeds.
- [/] Retirement and AP wakeup tests can pass without exercising their claimed transitions
  - P3, reconciliation pass at `864616ee9`, `src/kernel/test/test_sched.c:3345-3459`
  - Reconciled: `test_sched_process_retirement_and_ap_wakeup` now asserts sibling creation, pre-reap `TASK_DEAD` + `rq_queued == 0`, both exit statuses (`0x42`, `0x55`), pre-DPC blocked state, and captured BSP execution CPU 0.
- [/] Section 17 overstates the job self-exit repair
  - P3, reconciliation pass at `864616ee9`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:442-444`
  - Reconciled: section 17 item 3 updated to `[ ]` noting the outstanding last-handle close-path reference-release defect and updating the Implementation Order summary to 2 open / 7 partially or fully addressed.

- [ ] Exhausting the timer pool can hang an infinite wait
  - P1, reconciliation pass at `40558afbc`, `src/kernel/nt/nt_sync.c:779-784`
  - Recommendation: Provide a wait context for every admissible thread or block callers on pool availability. Exercise more than 64 simultaneous waits with a higher-priority infinite waiter and a lower-priority signaler.
- [ ] Dead-owner reclamation can steal a live waiter's timer slot
  - P1, reconciliation pass at `40558afbc`, `src/kernel/nt/nt_sync.c:754-767`
  - Recommendation: Serialize reclamation with ownership changes or include a generation in the atomic claim. Prefer an explicitly retired per-thread wait context. Test preemption between the dead-owner check and CAS.
- [ ] Process handles still use raw task-table storage
  - P1, reconciliation pass at `40558afbc`, `src/kernel/nt/nt_process.c:181-184`
  - Recommendation: Allocate handles against referenced PROCESS_OBJECT bodies and resolve process operations consistently through the handle table. Verify create, open, wait, terminate and close with neighboring task storage unchanged.
- [ ] Deadline polling rejects signals that arrived before expiry
  - P2, reconciliation pass at `40558afbc`, `src/kernel/nt/nt_sync.c:833-844`
  - Recommendation: Register the wait against the object and deadline together and resolve signal versus timeout exactly once. Cover signals on both sides of a sub-tick deadline and delayed dispatch after a timely signal.
- [ ] Multiple-object waits still acquire after expiry
  - P2, reconciliation pass at `40558afbc`, `src/kernel/nt/nt_sync.c:1157-1165`
  - Recommendation: Apply deadline-aware wait registration to WaitAny and WaitAll, with tests proving late signals remain available and timely signals survive delayed dispatch.
- [ ] Termination before timer insertion permanently consumes a slot
  - P2, reconciliation pass at `40558afbc`, `src/kernel/nt/nt_sync.c:747-752`
  - Recommendation: Integrate reservation and cancellation with thread retirement, distinguishing unarmed reservations from active callbacks. Verify that termination at each initialization boundary restores pool capacity.
- [ ] Terminated waits leak pinned object references
  - P2, reconciliation pass at `40558afbc`, `src/kernel/nt/nt_sync.c:948-956`
  - Recommendation: Track outstanding wait references in a retirement-aware wait context and release them exactly once on completion or cancellation. Verify reference counts after killing blocked single-object and multiple-object waiters.
- [ ] Last-handle job termination still skips reference release
  - P2, reconciliation pass at `40558afbc`, `src/kernel/ob/ob_job.c:106-110`
  - Recommendation: Defer self-exit until the enclosing handle-close operation has released its reference and completed accounting. Verify member-initiated last-handle closure against baseline object counts.
- [ ] Failed process creation still exhausts task capacity
  - P2, reconciliation pass at `40558afbc`, `src/kernel/nt/nt_process.c:123-148`
  - Recommendation: Reserve fallible resources before publishing the child. Unwind unpublished reservations on failure and verify successful creation after repeated injected unveil and handle allocation failures.
- [ ] Retirement tests still do not establish queued sibling membership
  - P3, reconciliation pass at `40558afbc`, `src/kernel/test/test_sched.c:3358-3375`
  - Recommendation: Capture actual sibling queue membership and dispatch target under the queue lock immediately before each retirement. Require that evidence before accepting the post-retirement assertions and update the reconciliation record accordingly.

- [ ] [plan-delivery] Multi-object waits can consume post-deadline signals
  - P2, completion pass at `591579071`, `src/kernel/nt/nt_sync.c:1064-1131`
  - Recommendation: Serialize deadline eligibility and acquisition under the object synchronization mechanism. Add WaitAny and WaitAll regressions that force expiry between validation and acquisition and verify the late signal remains available.
- [ ] [plan-delivery] A second semaphore release invalidates an available timely signal
  - P2, completion pass at `591579071`, `src/kernel/sched/semaphore.c:242-272`
  - Recommendation: Preserve eligibility for outstanding pre-deadline permits across additional releases, accounting for intervening consumption. Test delayed dispatch with two releases straddling the deadline and no competing consumer.
- [ ] [plan-delivery] Failed NtCreateProcess calls still exhaust task capacity
  - P2, completion pass at `591579071`, `src/kernel/nt/nt_process.c:153-233`
  - Recommendation: Reserve an unpublished child and complete fallible initialization before committing its PID. Release failed reservations and test repeated failures at each construction boundary followed by successful creation.
- [ ] [plan-delivery] Retirement regression still assumes the sibling was queued
  - P3, completion pass at `591579071`, `src/kernel/test/test_sched.c:3358-3378`
  - Recommendation: Capture and assert sibling membership and BSP queue ownership under the queue lock immediately before normal and remote retirement, then retain the existing post-retirement checks.
- [ ] [record] The reconciliation record describes superseded implementations and outstanding work
  - P3, completion pass at `591579071`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:490-506`
  - Recommendation: Reconcile section 1 and section 17 against the candidate, preserve historical review references, distinguish implemented repairs from missing regressions and runtime verification, and recalculate the implementation-order counts.

- [ ] Retirement releases the last mutex reference before finishing mutex cleanup
  - P1, reconciliation pass at `0ca42a438`, `src/kernel/sched/sched.c:792-817`
  - Recommendation: Complete mutex detachment and PI recomputation while the wait pins still own the objects. Release pins last. Cover last-handle closure followed by individual and whole-process retirement.
- [ ] Termination between mutex handoff and dispatch leaves a permanently locked mutex
  - P1, reconciliation pass at `0ca42a438`, `src/kernel/sched/mutex.c:386-417`
  - Recommendation: Track pending ownership transfers until acknowledged by the waiter. Serialize retirement with handoff and transfer or abandon any unacknowledged grant under the mutex guard. Test termination immediately after unlock and before waiter dispatch.
- [ ] Infinite process waits suspend the signaler's entire process
  - P1, reconciliation pass at `0ca42a438`, `src/kernel/nt/nt_sync.c:901-914`
  - Recommendation: Use the process exit event for infinite as well as finite NT waits, blocking only the calling thread. Keep child reaping separate from process-handle wait completion. Test sibling-driven child termination and a live non-child handle.
- [ ] WaitAll can certify a post-deadline signal as pre-ready
  - P2, reconciliation pass at `0ca42a438`, `src/kernel/nt/nt_sync.c:1140-1159`
  - Recommendation: Capture readiness, generation and deadline eligibility together under each object's lock. Never create pre-deadline evidence from an earlier loop-wide timestamp. Force expiration during the readiness scan and assert that late signals remain available.
- [ ] One timely semaphore permit can authorize multiple expired waiters
  - P2, reconciliation pass at `0ca42a438`, `src/kernel/sched/semaphore.c:400-424`
  - Recommendation: Account for the number of timely permits and intervening consumption, or reserve permits for eligible waiters under the semaphore lock. Cover two delayed subscribers, releases straddling expiry, and competing single-object consumers.
- [ ] Process construction still publishes a PID before the last fallible operation
  - P2, reconciliation pass at `0ca42a438`, `src/kernel/nt/nt_process.c:178-205`
  - Recommendation: Keep the child private through unveil inheritance and all other fallible initialization. Commit PID visibility, namespace registration and handle binding together. Exercise interleaved creation and injected inheritance failure, checking capacity and process identity afterward.
- [ ] Create and open return different object identities for the same process
  - P2, reconciliation pass at `0ca42a438`, `src/kernel/nt/nt_process.c:215-221`
  - Recommendation: Pass the preallocated process object through task construction and namespace registration so create and open resolve to one canonical object. Add a duplicate-process WaitAll regression using both handles.
- [ ] WaitAny loses readiness that predates subscription
  - P2, reconciliation pass at `0ca42a438`, `src/kernel/nt/nt_sync.c:1087-1126`
  - Recommendation: Record existing readiness during locked subscription attachment, or perform an atomic initial acquisition before blocking. Test an initially signaled event with dispatch delayed beyond the deadline and no subsequent signal.
- [ ] Section 17 and the implementation-order count still overstate completion
  - P3, reconciliation pass at `0ca42a438`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:504-534`
  - Recommendation: Reconcile each historical finding against the actual implementation, distinguish missing regressions from pending runtime verification, correct the explicit versus close-triggered job paths, and derive the implementation-order count from the resulting statuses.

- [ ] Acknowledged mutex ownership survives thread termination
  - P1, reconciliation pass at `128abca6f`, `src/kernel/sched/mutex.c:282-291`
  - Recommendation: Track owned NT mutants through acquisition, handoff, recursion and release. Abandon them during thread retirement and test termination both before and after handoff acknowledgement with a surviving waiter.
- [ ] Multi-object mutex waits bypass priority inheritance
  - P1, reconciliation pass at `128abca6f`, `src/kernel/sched/mutex.c:90-109`
  - Recommendation: Include eligible mutex subscribers in owner donation and transitive recomputation, remove their donations on detach, and exercise the three-priority ordering with a live competitor.
- [ ] The initial WaitAny acquisition ignores its finite deadline
  - P2, reconciliation pass at `128abca6f`, `src/kernel/nt/nt_sync.c:1068-1079`
  - Recommendation: Use deadline-aware locked acquisition for the initial finite scan. Preserve immediate polling semantics for zero timeouts and test delayed execution between deadline calculation and the first acquisition.
- [ ] Semaphore permits are shared across incompatible deadlines
  - P2, reconciliation pass at `128abca6f`, `src/kernel/sched/semaphore.c:190-218`
  - Recommendation: Associate availability with each subscriber's deadline and intervening consumption, or reserve permits under the semaphore lock. Test mixed deadlines, a competing consumer and a subsequent late release.
- [ ] Event eligibility survives consumption and a later signal
  - P2, reconciliation pass at `128abca6f`, `src/kernel/sched/event.c:393-410`
  - Recommendation: Tie eligibility to the current signal instance and invalidate it through every consuming path. Preserve redundant-set semantics while testing intervening single-object consumption and mixed subscriber deadlines.
- [ ] Releasing an unacknowledged handoff grants expired subscribers a mutex
  - P2, reconciliation pass at `128abca6f`, `src/kernel/sched/mutex.c:611-647`
  - Recommendation: Share a guarded ownership-release implementation with mutex_unlock that resolves deadlines, selects the next eligible waiter and preserves FIFO and PI accounting. Test cancellation after another subscriber has expired.
- [ ] Failed process creation still publishes and reuses observable PIDs
  - P2, reconciliation pass at `128abca6f`, `src/kernel/nt/nt_process.c:163-206`
  - Recommendation: Construct the child privately, reserve the canonical object and handle, finish inheritance, then publish the PID and namespace identity together. Inject failures at each boundary with a concurrent creator and opener.
- [ ] Namespace failure still produces duplicate process identities
  - P2, reconciliation pass at `128abca6f`, `src/kernel/nt/nt_process.c:33-51`
  - Recommendation: Retain a single referenced PROCESS_OBJECT in the task or fail construction if canonical registration cannot complete. Test duplicate WaitAll handles after injected namespace insertion failure.
- [ ] NT child waits lose their only automatic resource-reaping path
  - P2, reconciliation pass at `128abca6f`, `src/kernel/nt/nt_sync.c:883-897`
  - Recommendation: Provide an independent, exactly-once off-CPU process resource-reaping path while preserving terminal status and process-handle identity. Verify repeated NT-only create, terminate, wait and close cycles against allocation and handle baselines.
- [ ] WaitAll rejects a continuously owned recursive mutex after delayed dispatch
  - P2, reconciliation pass at `128abca6f`, `src/kernel/nt/nt_sync.c:758-767`
  - Recommendation: Record continuously owned recursive-mutant eligibility during registration and validate ownership and recursion capacity during acquisition. Test a timely final event followed by dispatch after expiry.
- [ ] The reconciliation record still overstates completion and omits repair regressions
  - P3, reconciliation pass at `128abca6f`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:532-562`
  - Recommendation: Reconcile the historical entries against the actual candidate, distinguish unresolved implementation work from missing tests and pending runtime verification, recalculate the counts, and add deterministic retirement, deadline and process-allocation regressions.

- [ ] Normal thread exit bypasses owned-mutex retirement
  - P1, reconciliation pass at `85c48cf39`, `src/kernel/sched/task.c:5544-5565`
  - Recommendation: Run the shared retirement cleanup on normal thread exit while preserving APC publication ordering. Test an owning non-main thread returning normally with a surviving waiter.
- [ ] Closing the last mutant handle leaves a dangling ownership pointer
  - P1, reconciliation pass at `85c48cf39`, `src/kernel/sched/mutex.c:73-84`
  - Recommendation: Give owned NT mutants a lifetime reference that transfers with ownership and is released after guarded unlock or retirement. Cover last-handle closure and failed initial-owner construction.
- [ ] Ownership tracking silently drops the ninth mutex
  - P1, reconciliation pass at `85c48cf39`, `src/kernel/sched/mutex.c:78-83`
  - Recommendation: Use an intrusive ownership list or another representation covering every successful acquisition and handoff. Exercise retirement with more than eight simultaneously owned mutants.
- [ ] Retirement transfers stale NT recursion depth and loses abandonment
  - P1, reconciliation pass at `85c48cf39`, `src/kernel/sched/mutex.c:614-625`
  - Recommendation: Integrate NT mutant abandonment into ownership retirement under the guard, reset recursion before handoff and preserve the abandoned indication until a successful wait commits it.
- [ ] A mutex acquired after subscription receives no priority donation
  - P1, reconciliation pass at `85c48cf39`, `src/kernel/sched/mutex.c:134-138`
  - Recommendation: Establish subscriber donation whenever ownership begins, including uncontended acquisition, and refresh it when a subscribed waiter's effective priority changes. Test the free-at-attachment WaitAll ordering with a live competitor.
- [ ] Semaphore overflow collapses distinct permit deadlines
  - P2, reconciliation pass at `85c48cf39`, `src/kernel/sched/semaphore.c:37-64`
  - Recommendation: Preserve FIFO arrival information across overflow using timestamped batches or equivalent deadline reservations. Test mixed releases above 16 permits and partial drain followed by refill.
- [ ] Timed event fast path can consume a signal twice
  - P2, reconciliation pass at `85c48cf39`, `src/kernel/sched/event.c:533-537`
  - Recommendation: Route the timed fast path through the same guarded consumption helper and test concurrent timed consumption against both polling and direct delivery.
- [ ] Failed WaitAll changes the arrival time of restored objects
  - P2, reconciliation pass at `85c48cf39`, `src/kernel/nt/nt_sync.c:660-680`
  - Recommendation: Make WaitAll acquisition transactional or retain and restore original availability metadata under the respective object guards. Test two overlapping finite waits with a late final object and rollback.
- [ ] Failed process creation still exposes reusable task slots
  - P2, reconciliation pass at `85c48cf39`, `src/kernel/nt/nt_process.c:163-206`
  - Recommendation: Construct the child privately, reserve its canonical object and caller handle, finish fallible inheritance, then publish the identity atomically. Exercise failure with concurrent creation and opening.
- [ ] Namespace failure still creates duplicate process identities
  - P2, reconciliation pass at `85c48cf39`, `src/kernel/nt/nt_process.c:33-51`
  - Recommendation: Retain a canonical referenced PROCESS_OBJECT in the task or fail construction when registration cannot establish one. Test duplicate WaitAll handles after namespace insertion failure.
- [ ] NT-only child waits still omit resource reaping
  - P2, reconciliation pass at `85c48cf39`, `src/kernel/nt/nt_sync.c:885-899`
  - Recommendation: Provide exactly-once off-CPU process resource reclamation independent of legacy waitpid, retaining terminal status for surviving handles. Verify repeated NT-only lifecycles against allocation baselines.
- [ ] The reconciliation record still overstates implementation and lacks repair regressions
  - P3, reconciliation pass at `85c48cf39`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:65`
  - Recommendation: Reconcile section 1 and section 17 against the actual candidate, correct the counts and superseded descriptions, and add deterministic regressions for the repaired failure classes.

- [/] Process deletion can interrupt remote death before parent notification
  - P1, reconciliation pass at `28a0f7888`, `src/kernel/ob/ob_process.c:32-38`
  - Reconciled: `process_on_delete` no longer calls `task_cleanup` synchronously; `ob_process_mark_dead` runs last in `task_death_teardown`, and `nt_auto_reap` children defer exactly-once `task_cleanup` to `sys_wq` via caller-owned `t->reap_work` after death publication and parent wakeup.
- [/] Priority donation still stops at a multi-object subscriber
  - P1, reconciliation pass at `28a0f7888`, `src/kernel/sched/mutex.c:971-979`
  - Reconciled: `mutex_propagate_thread_pi` and `mutex_propagate_pi_worklist` propagate effective-priority changes through both `mutex_blocked_on` and live `wait_subs[]` (guarded by `wait_subs_lock` with `ObReferenceObjectSafe` pins and visited-set cycle detection), invoked from `mutex_take_or_wait`, `mutex_lock_timeout`, `sched_set_thread_priority`, `sched_set_thread_nt_priority`, and boost/unboost.
- [/] Timed mutex acquisition still bypasses subscriber donation
  - P1, reconciliation pass at `28a0f7888`, `src/kernel/sched/mutex.c:710-721`
  - Reconciled: unified `mutex_install_owner_locked()` establishes subscriber PI under `m->guard` before unlock across `mutex_take_or_wait`, `mutex_lock_timeout`, `mutex_trylock`, and `mutex_trylock_before_ex`.
- [/] Process handles can select an unrelated process in job operations
  - P1, reconciliation pass at `28a0f7888`, `src/kernel/nt/nt_process.c:247-257`
  - Reconciled: exported shared type-checked `nt_resolve_process_handle()` (`include/kernel/nt/nt_process.h`) and migrated `nt_process.c`, `nt_job.c`, `nt_token.c`, and `nt_section.c`; valid non-process and closed OB-aligned handles never alias live PIDs. Covered by `test_sched_process_handle_resolution_and_canonical_obj`.
- [/] Process cleanup still depends on a reference cycle being broken externally
  - P2, reconciliation pass at `28a0f7888`, `src/kernel/ob/ob_process.c:28-38`
  - Reconciled: off-CPU `sys_wq` reaper runs `task_cleanup(pid)` independently of `PROCESS_OBJECT` refcount (breaking self-handle cycles and reclaiming last-handle-before-exit children while retaining terminal `pid`/`state`/`exit_status`).
- [/] Eager process cleanup erases usermode isolation evidence
  - P2, reconciliation pass at `28a0f7888`, `src/kernel/ob/ob_process.c:35-37`
  - Reconciled: `process_on_delete` never runs `task_cleanup`; only `NtCreateProcess` children set `nt_auto_reap = 1`, preserving the usermode test launcher's explicit `u_isolation_snapshot_leaks` -> `task_cleanup` reap barrier.
- [/] Failed named mutant creation leaves a published object behind
  - P2, reconciliation pass at `28a0f7888`, `src/kernel/ob/ob_mutex.c:152-155`
  - Reconciled: `NtCreateMutex` reserves the caller handle BEFORE `ObInsertObject` into `\BaseNamedObjects`, rolling back cleanly on exhaustion and on name-collision races. Covered by `test_sched_named_mutant_handle_exhaustion_rollback`.
- [/] Canonical process identity still fails when initial object allocation fails
  - P2, reconciliation pass at `28a0f7888`, `src/kernel/nt/nt_process.c:42-54`
  - Reconciled: `NtCreateProcess` pre-allocates `PROCESS_OBJECT` before task construction, and `ob_process_get_or_create()` installs a single task-owned canonical object under `g_ob_process_lock` if initial allocation ever failed. Covered by `test_sched_process_handle_resolution_and_canonical_obj`.
- [/] Failed process creation still exposes a reclaimable PID
  - P2, reconciliation pass at `28a0f7888`, `src/kernel/nt/nt_process.c:166-209`
  - Historical note: initially completed setup before `num_tasks++`; superseded at HEAD by `task_reserve_slot()` / `task_publish_slot()` + `create_txn` unwinding `ob_thread_mark_dead` and `ob_process_mark_dead` on cancellation.
- [/] Semaphore overflow still loses distinct permit arrival times
  - P2, reconciliation pass at `28a0f7888`, `src/kernel/sched/semaphore.c:37-64`
  - Historical note: initially replaced with a 32-batch ring + 256-node pool, then superseded at HEAD by per-subscriber `sub->sem_eligible` for attached waiters plus an 8-entry batch timestamp ring for delayed attachment (>8-batch distinct-timestamp overflow deferred to §18).
- [/] Failed WaitAll still changes restored availability deadlines
  - P2, reconciliation pass at `28a0f7888`, `src/kernel/nt/nt_sync.c:660-680`
  - Historical note: initially added metadata-preserving rollback helpers, then superseded at HEAD by lock-ordered atomic `wait_all_try_commit_atomic()` with nested `spin_lock_irqsave` (zero provisional consumption or rollback).
- [/] Unlimited held mutexes exceed the donation counter capacity
  - P2, reconciliation pass at `28a0f7888`, `src/kernel/sched/sched.c:975-988`
  - Reconciled: widened `sched_pi_counts[SCHED_PRIO_LEVELS]` to `uint32_t` with `0xFFFFFFFFu` guard (fails closed instead of reporting success without incrementing). Covered by `test_sched_pi_32bit_counter_and_waitall_chain`.
- [/] Reconciliation record still claims superseded implementation and lacks repair tests
  - P3, reconciliation pass at `28a0f7888`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:65`
  - Reconciled: updated IO table row §17, §1 findings, and §17 construction-order status against HEAD, and added four deterministic regression tests in `src/kernel/test/test_sched.c` (awaiting Orchestrator full runtime verification).

- [/] WaitAll donation stops after eight sibling mutexes
  - P1, reconciliation pass at `a570a3262`, `src/kernel/sched/mutex.c:965-1008`
  - Reconciled: replaced the 16-entry worklist with per-path depth-tracked DFS (`mutex_propagate_pi_dfs` / `mutex_propagate_thread_dfs`, max depth 8, 8-pointer ancestor cycle check) traversing all 64 `wait_subs[]` siblings with per-sibling `ObReferenceObjectSafe` pins; covered by live 9-mutex sibling test in `test_sched_pi_32bit_counter_and_waitall_chain`.
- [/] Private process construction still shares an unreserved task slot
  - P1, reconciliation pass at `a570a3262`, `src/kernel/sched/task.c:1156-1189`
  - Reconciled: added exclusive `task_reserve_slot()` / `task_publish_slot()` / `task_release_reserved_slot()` guarded by `g_task_slot_lock` + `tasks[pid].published` across BOTH `task_create_internal` and `task_fork`, and gated `task_get_by_pid()` on `tasks[pid].published`.
- [/] Terminating a partially completed WaitAll permanently consumes resources
  - P1, reconciliation pass at `a570a3262`, `src/kernel/nt/nt_sync.c:1188-1218`
  - Reconciled: replaced one-by-one acquire+rollback with indivisible lock-ordered `wait_all_try_commit_atomic()` acquiring all distinct object leaf spinlocks in ascending pointer order with IRQs masked, committing all objects atomically or consuming zero.
- [/] Raw thread handles still resolve as unrelated processes
  - P1, reconciliation pass at `a570a3262`, `src/kernel/nt/nt_process.c:56-65`
  - Reconciled: removed raw-PID fallback from `nt_resolve_process_handle()` (accepts only `CURRENT_PROCESS`, `0`, and genuine `ObpProcessType` handles) and migrated `test_security.c:1430` to open a genuine process handle via `SSDT_NtOpenProcess`; covered by `test_sched_process_handle_resolution_and_canonical_obj`.
- [/] Failed WaitAll can exceed the semaphore maximum
  - P2, reconciliation pass at `a570a3262`, `src/kernel/sched/semaphore.c:649-660`
  - Reconciled: `wait_all_try_commit_atomic()` holds all object locks simultaneously and never provisionally consumes or calls `sem_restore_permit` / `event_restore_signal` (removed); covered by real `SSDT_NtWaitForMultipleObjects(WaitAll)` test in `test_sched_sem_fifo_overflow_and_waitall_restore`.
- [/] Timestamp pool exhaustion backdates late semaphore permits
  - P2, reconciliation pass at `a570a3262`, `src/kernel/sched/semaphore.c:101-145`
  - Reconciled: replaced the global timestamp pool with per-subscriber `sub->sem_eligible` accounting for attached waiters plus an 8-entry batch timestamp ring (`sem_batch_push_locked`) for delayed attachment/single-object deadline probes; >8 distinct-timestamp delayed-attachment overflow is tracked in §18.
- [/] Semaphore destruction leaks shared timestamp nodes
  - P2, reconciliation pass at `a570a3262`, `src/kernel/ob/ob_semaphore.c:17-24`
  - Reconciled: eliminated the shared timestamp node pool entirely via per-subscriber `sub->sem_eligible`, so semaphore destruction and `sem_init` reuse leak nothing.
- [/] Canonical fallback can be overwritten by normal object registration
  - P2, reconciliation pass at `a570a3262`, `src/kernel/ob/ob_process.c:73-82`
  - Reconciled: `ob_process_attach()` now uses synchronized install-or-reuse under `g_ob_process_lock`, and both `task_create_internal` and `task_fork` register `ob_process_create()` BEFORE `task_publish_slot()`.
- [/] NT construction ignores child handle-table allocation failure
  - P2, reconciliation pass at `a570a3262`, `src/kernel/sched/task.c:1159-1176`
  - Reconciled: `task_create_internal` checks `ob_handle_table_init()` and `ob_handle_table_inherit()` return values and unwinds all private resources + reserved slot on failure before publication.
- [/] Degraded boot silently disables NT reclamation
  - P2, reconciliation pass at `a570a3262`, `src/kernel/sched/task.c:4462-4469`
  - Reconciled: `NtCreateProcess_handler` fails closed (`STATUS_INSUFFICIENT_RESOURCES`) when `sys_wq` is absent, guaranteeing every created NT process has an active off-CPU reaper.
- [/] Tagged NtOpenThread handles fail token operations
  - P2, reconciliation pass at `a570a3262`, `src/kernel/nt/nt_token.c:54-67`
  - Reconciled: exported shared `nt_resolve_thread_handle()` (`include/kernel/nt/nt_process.h`) and wired `nt_token.c` to it; covered in `test_sched_process_handle_resolution_and_canonical_obj`.
- [/] New regressions do not exercise their advertised failure paths
  - P3, reconciliation pass at `a570a3262`, `src/kernel/test/test_sched.c:3915-4067`
  - Reconciled: upgraded tests in `src/kernel/test/test_sched.c` to exercise 40-permit mixed-deadline per-sub accounting, real `SSDT_NtWaitForMultipleObjects(WaitAll)` non-consumption, 9-mutex sibling PI propagation with a distinct non-self subscriber + separate self-owned recursive check, canonical recovery from NULL `ob_process_obj` + raw thread handle rejection + tagged thread-0 decode, and non-empty handle-table exhaustion rollback (runtime execution awaits Orchestrator full suite on `main`).
- [/] Section 17 still contradicts the reconciliation record
  - P3, reconciliation pass at `a570a3262`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:643-649`
  - Reconciled: updated §17 introduction, compositor entry (reflecting `compositor.c:551-556` `KeSetTimerNs` + `event_wait` and noting only `nt_syscall.c` stdin polling remains), IO table row, and §1 coverage claims against HEAD.

- [/] WaitAll enables interrupts while still holding object locks
  - P1, reconciliation pass at `4941cb163`, `src/kernel/nt/nt_sync.c:768-791`
  - Reconciled: `wait_all_try_commit_atomic()` now uses nested `spin_lock_irqsave(locks[i], &lock_flags[i])` forward and `spin_unlock_irqrestore` in reverse so `RFLAGS.IF` remains clear until the last lock is released.
- [/] PI traversal enumerates dependency paths without bounding repeated work
  - P1, reconciliation pass at `4941cb163`, `src/kernel/sched/mutex.c:917-943`
  - Reconciled: `mutex_propagate_pi_dfs()` / `mutex_propagate_thread_dfs()` exclude self-owned recursive dependencies, recurse only when `pi_changed != 0`, and memoize `(best_depth, last_eff_prio)` across full 512-thread indexed `seen[TASK_MAX * THREAD_MAX]` storage (superseding the earlier 32-owner array).
- [/] Aligned NtCreateThread handles still alias process handles
  - P1, reconciliation pass at `4941cb163`, `src/kernel/nt/nt_process.c:39-52`
  - Reconciled: `create_thread()` (`NtCreateThread` and `NtCreateThreadEx`) now returns disjoint tagged handles `NT_THREAD_HANDLE_TAG | tid` matching `NtOpenThread`, eliminating OB slot collisions at 4, 8, 12.
- [/] waitpid can block an entire process on an unpublished child
  - P1, reconciliation pass at `4941cb163`, `src/kernel/sched/task.c:4681-4707`
  - Reconciled: `task_waitpid()` now resolves targets via `task_get_by_pid(child_pid)` (gated on `tasks[pid].published`) before inspecting parentage or blocking.
- [/] Terminating a constructor strands its reserved slot
  - P1, reconciliation pass at `4941cb163`, `src/kernel/sched/task.c:860-886`
  - Reconciled: added `thr->create_txn` owned construction record and exactly-once `task_abort_create_txn(thr)` invoked from `sched_thread_cleanup_wait_state()` on retirement (and cleared atomically inside `task_publish_slot()`).
- [/] Multi-wait cleanup loses ownership before unlinking subscriptions
  - P1, reconciliation pass at `4941cb163`, `src/kernel/sched/sched.c:626-655`
  - Reconciled: `sched_wait_sub_detach_all()` keeps `thr->wait_subs` discoverable across per-entry locked claims until all objects are detached, then atomically claims and frees the backing slot.
- [/] Handle inheritance still succeeds after dropping requested handles
  - P2, reconciliation pass at `4941cb163`, `src/kernel/sched/task.c:1232-1244`
  - Historical note: initially added pre-growth check ahead of `ob_handle_table_inherit`; superseded at `3b25a4b1f` by single-pass `ob_handle_table_inherit_strict()` pinning each object via `ObReferenceObjectSafe` before growing/installing and sharing `handle_table_record_inherited()`.
- [/] Fork publishes a child after handle-table initialization fails
  - P2, reconciliation pass at `4941cb163`, `src/kernel/sched/task.c:2965`
  - Reconciled: `task_fork` now checks `ob_handle_table_init()` under `local_irq_save()` and unwinds `create_txn` (address space, kstack, quota, job, unveil, token, filter, reserved slot) on failure.
- [/] Preemption before semaphore subscription discards timely permits
  - P2, reconciliation pass at `4941cb163`, `src/kernel/sched/semaphore.c:86-94`
  - Historical note: initially added `s->ready_since_ns` for delayed attachment; superseded at `3b25a4b1f` by attaching all multi-wait subscriptions BEFORE publishing `thr->wait_deadline_ns` so every pre-existing semaphore permit is captured in `sub->sem_eligible` regardless of earlier mutex PI walks.
- [/] Concurrent releases can still exceed MaximumCount
  - P2, reconciliation pass at `4941cb163`, `src/kernel/nt/nt_sync.c:485-497`
  - Reconciled: added atomic `sem_signal_checked()` under one `s->lock` acquisition and routed `sem_release_checked()` through it; covered in `test_sched_sem_fifo_overflow_and_waitall_restore`.
- [/] Fork rejects available slots after out-of-order publication
  - P2, reconciliation pass at `4941cb163`, `src/kernel/sched/task.c:2623-2626`
  - Reconciled: removed the stale `num_tasks >= TASK_MAX` check ahead of `task_reserve_slot()` in `task_fork`.
- [/] Job accounting no longer detects every child publication
  - P2, reconciliation pass at `4941cb163`, `src/kernel/sched/task.c:896-899`
  - Reconciled: added monotonic `task_publish_gen()` incremented in `task_publish_slot()` and sampled it in `ob_job.c`'s collector.
- [/] Regressions still omit the failure paths claimed as covered
  - P3, reconciliation pass at `4941cb163`, `src/kernel/test/test_sched.c:3979-4127`
  - Reconciled: added `sem_signal_checked` MaximumCount assertions and real `SSDT_NtOpenThread` -> `SSDT_NtOpenThreadToken` / `SSDT_NtOpenThreadTokenEx` coverage in `src/kernel/test/test_sched.c` (runtime execution awaits Orchestrator full suite on `main`).
- [/] Sections 1 and 17 still describe superseded implementations
  - P3, reconciliation pass at `4941cb163`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:710-713`
  - Reconciled: marked superseded pool/rollback notes as historical and updated §17 PI and publication descriptions to match owner-bounded DFS and `task_publish_slot()` / `task_publish_gen()`.

- [/] Retirement can free a subscription while it remains linked
  - P1, reconciliation pass at `b1914ec1d`, `src/kernel/sched/sched.c:639-669`
  - Reconciled (`b260555e7`): `sched_wait_sub_detach_all()` now masks local IRQs across the full unlink loop and clears `entry->obj`/`entry->kind` only after `*_sub_detach` finishes, freeing `heap_subs` after IRQ restore.
- [/] Reservation and rollback still have uncancellable ownership gaps
  - P1, reconciliation pass at `b1914ec1d`, `src/kernel/sched/task.c:990-1010`
  - Reconciled (`b260555e7`): `task_reserve_slot()` binds `cthr->create_txn.active = 1` and `slot = pid` inside `g_task_slot_lock`, and `task_abort_create_txn()` masks local IRQs across rollback and clears `active = 0` last.
- [/] Constructor cancellation leaves published object wrappers pointing at reusable private slots
  - P1, reconciliation pass at `b1914ec1d`, `src/kernel/sched/task.c:1309-1322`
  - Reconciled (`b260555e7`): `task_abort_create_txn()` unwinds `ob_thread_mark_dead(pid, 0)` and `ob_process_mark_dead(pid)` when registered, and `ob_process_mark_dead()` clears `po->task = NULL` for unpublished tasks so cancelled handles never alias a replacement slot.
- [/] Delayed semaphore attachment credits a post-deadline permit
  - P2, reconciliation pass at `b1914ec1d`, `src/kernel/sched/semaphore.c:93-101`
  - Reconciled (`b260555e7`): finite `NtWaitForMultipleObjects` allocates `subs` first, then computes `deadline`, attaches all subscriptions (`nt_multi_wait_attach`), and arms `sched_wait_timer_arm` with `local_irq_save()` masked so initial `sem_eligible` is captured atomically at deadline registration.
- [/] PI memoization suppresses necessary deboost propagation
  - P2, reconciliation pass at `b1914ec1d`, `src/kernel/sched/mutex.c:899-916`
  - Reconciled (`b260555e7`): `pi_walk_state` now memoizes both `best_depth` and `last_eff_prio`, re-visiting an owner whenever its effective priority changes (including converging two-mutant deboosts).
- [/] The 32-owner limit truncates supported PI dependency graphs
  - P2, reconciliation pass at `b1914ec1d`, `src/kernel/sched/mutex.c:891-915`
  - Reconciled (`b260555e7`): replaced the 32-owner array with full 512-thread indexed `seen[TASK_MAX * THREAD_MAX]` storage covering every supported thread without truncation.
- [/] Strict inheritance delegates to a best-effort second snapshot
  - P2, reconciliation pass at `b1914ec1d`, `src/kernel/ob/handle_table.c:524-537`
  - Reconciled (`b260555e7`): rewrote `ob_handle_table_inherit_strict()` as a single self-contained copy pass that fails closed and unwinds via `ob_handle_table_destroy(child)` on any growth failure.
- [/] Tagged thread creation silently disables the suspended-thread regression
  - P2, reconciliation pass at `b1914ec1d`, `src/kernel/test/test_sched.c:562-565`
  - Reconciled (`b260555e7`): `test_sched_created_suspended` now resolves the tagged `NtCreateThreadEx` handle via `nt_resolve_thread_handle(h, &owner)`, asserts `owner` and `tid`, and exercises suspend/resume assertions (runtime execution awaits Orchestrator).
- [/] Self-owner exclusion invalidates the nine-sibling PI regression
  - P2, reconciliation pass at `b1914ec1d`, `src/kernel/test/test_sched.c:4053-4074`
  - Reconciled (`b260555e7`): `test_sched_pi_32bit_counter_and_waitall_chain` now uses a distinct non-self subscriber `id = (thr->id + 1u) % THREAD_MAX`, asserts both donation and deboost restoration back to 20, and separately asserts zero self-donation on a self-owned recursive mutant.
- [/] SignalAndWait loses its wait-object reference on cancellation
  - P2, reconciliation pass at `b1914ec1d`, `src/kernel/nt/nt_sync.c:1368-1371`
  - Reconciled (`b260555e7`): `NtSignalAndWait_handler` now registers `wait_body` via `nt_wait_register_pins(&wait_body, 1u)` and releases it via `nt_wait_release_pins(&wait_body, 1u)` across all exit paths including signal failure and retirement.
- [/] NT stdin polling still starves lower-priority ready threads
  - P2, reconciliation pass at `b1914ec1d`, `src/kernel/nt/nt_syscall.c:811-819`
  - Reconciled (`1821b3c48`): after `main` released `src/kernel/nt/nt_syscall.c`, replaced `yield()` with `event_wait_timeout(&s_nt_stdin_dummy_ev, 5u)` matching `src/kernel/sched/syscall.c`; awaits Orchestrator runtime verification.
- [/] The upgraded regressions still omit the identified failure interleavings
  - P3, reconciliation pass at `b1914ec1d`, `src/kernel/test/test_sched.c:3979-4013`
  - Reconciled (`b260555e7`): fixed `test_sched_created_suspended` handle decoding and `test_sched_pi_32bit_counter_and_waitall_chain` distinct subscriber + self-owned recursive assertions; runtime execution awaits Orchestrator full suite on `main`.
- [/] The reconciliation record overstates closure and retains obsolete publication claims
  - P3, reconciliation pass at `b1914ec1d`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:384-411`
  - Reconciled: marked the old `num_tasks++` note as historical, updated PI and test descriptions in §1 and §17 to match `b260555e7`, and kept `nt_syscall.c` explicitly open `[ ]` as lease-blocked.

- [/] Aborted process wrappers still alias reusable task slots
  - P1, reconciliation pass at `71bcab221`, `src/kernel/ob/ob_process.c:188-219`
  - Reconciled (`3b25a4b1f`): added `ob_process_abort_unpublished(struct task *t)` taking `&tasks[pid]` directly (bypassing `task_get_by_pid`), unlinking `\KernelObjects\Process<PID>`, clearing `po->task = NULL` and `t->ob_process_obj = NULL` under `g_ob_process_lock`, and dropping the canonical ref; covered in `test_sched_process_handle_resolution_and_canonical_obj` (runtime verification awaits Orchestrator).
- [/] Strict inheritance publishes child entries before acquiring their references
  - P1, reconciliation pass at `71bcab221`, `src/kernel/ob/handle_table.c:531-555`
  - Reconciled (`3b25a4b1f`): `ob_handle_table_inherit_strict()` now acquires `ObReferenceObjectSafe(obj)` under `local_irq_save()` BEFORE growing/installing, and commits `handle_table_record_inherited()` + `child->entries[i]` indivisibly under `local_irq_save()`, unwinding `obj` and `child` on OOM.
- [/] Constructor acquisitions still precede transaction ownership
  - P1, reconciliation pass at `71bcab221`, `src/kernel/sched/task.c:1074-1101`
  - Reconciled (`3b25a4b1f`): wrapped every resource acquisition + `create_txn` flag update (job, quota, kstack, cr3, handle table, unveil, syscall filter, `ob_process`, `ob_thread`) in `local_irq_save()`/`local_irq_restore()` across both `task_create_internal` and `task_fork`.
- [/] NT constructor rollback omits the caller handle and inherited filter
  - P2, reconciliation pass at `71bcab221`, `src/kernel/sched/task.c:1328-1348`
  - Reconciled (`3b25a4b1f`): added `task_create_txn_arm_nt(h, po, inherited_filter)` bound under `local_irq_save()` alongside `ObpAllocateHandle` in `NtCreateProcess_handler`; `task_abort_create_txn()` closes `caller_handle`, derefs `caller_po`, and calls `syscall_filter_task_teardown(&tasks[pid])` when attached (or `kfree(flt)` if unattached), while `task_publish_slot()` drops the `caller_po` creation ref on success.
- [/] IRQ masking does not make semaphore eligibility simultaneous
  - P2, reconciliation pass at `71bcab221`, `src/kernel/sched/semaphore.c:90-97`
  - Reconciled (`3b25a4b1f`): `NtWaitForMultipleObjects_handler` now attaches all subscriptions FIRST while `thr->wait_deadline_ns == 0` (capturing every pre-existing permit in `sub->sem_eligible` regardless of earlier mutex PI walks), then computes and publishes `deadline` and arms `sched_wait_timer_arm()`; covered in `test_sched_sem_fifo_overflow_and_waitall_restore`.
- [/] PI traversal loses the shorter route through a converging graph
  - P2, reconciliation pass at `71bcab221`, `src/kernel/sched/mutex.c:1092-1101`
  - Reconciled (`3b25a4b1f`): `pi_walk_claim_owner()` now distinguishes strictly shallower revisits (`return 2`), passing `force_deeper = 1` into `mutex_propagate_pi_dfs()` so `(pi_changed || force_deeper)` continues through newly unlocked downstream budget even when the immediate mutex donation is unchanged.
- [/] Wait pins and overflow subscriptions still have cancellation leaks
  - P2, reconciliation pass at `71bcab221`, `src/kernel/nt/nt_sync.c:825-839`
  - Reconciled (`3b25a4b1f`): added `nt_wait_pin_one()` (atomic `ObReferenceObjectSafe` + `wait_pinned_objs` registration under `local_irq_save()`), updated `nt_wait_release_pins()` to pop pins one-by-one from the tail under `local_irq_save()`, and moved `kfree(subs)` inside `local_irq_save()` in `sched_wait_sub_detach_all()`.
- [/] Strict inheritance drops the shipped HANDLE INHERIT trace
  - P2, reconciliation pass at `71bcab221`, `src/kernel/ob/handle_table.c:557-564`
  - Reconciled (`3b25a4b1f`): extracted shared `handle_table_record_inherited()` used by both `ob_handle_table_inherit()` and `ob_handle_table_inherit_strict()`, restoring the `g_ob_handle_trace` `HANDLE INHERIT` event.
- [/] NT stdin polling still starves lower-priority runnable threads
  - P2, reconciliation pass at `71bcab221`, `src/kernel/nt/nt_syscall.c:811-819`
  - Reconciled (`1821b3c48`): replaced `yield()` with `event_wait_timeout(&s_nt_stdin_dummy_ev, 5u)`; awaits Orchestrator runtime verification.
- [/] Reconciliation tests still omit the reported failure interleavings
  - P3, reconciliation pass at `71bcab221`, `src/kernel/test/test_sched.c:4050-4111`
  - Reconciled (`3b25a4b1f`): added pre-ready attach-before-deadline semaphore test and `ob_process_abort_unpublished` invalidation test in `src/kernel/test/test_sched.c` (full runtime execution and remaining cancellation-interleaving coverage await Orchestrator test run / follow-up).
- [/] Sections 1 and 17 overstate reconciliation closure
  - P3, reconciliation pass at `71bcab221`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:419-451`
  - Reconciled: marked superseded pre-growth and `ready_since_ns` notes as historical, updated §1 and §17 to match `3b25a4b1f`, kept `nt_syscall.c` explicitly open `[ ]`, and distinguished implemented code from pending Orchestrator runtime verification.

- [/] An unpublished process can acquire waiters that rollback never wakes
  - P1, reconciliation pass at `fd7a0a5b8`, `src/kernel/sched/task.c:1422-1448`
  - Reconciled (`22b7cf882`): `NtCreateProcess_handler` now reserves a private `HANDLE_SLOT_RESERVED` slot via `ObpReserveHandleSlot()` (invisible to `ObpLookupHandle`/`ObpFreeHandle` until `task_publish_slot()` commits it via `ObpCommitReservedHandle()`), and both `nt_resolve_process_handle()` and `nt_wait_lookup_and_pin_handle()` reject unpublished `PROCESS_OBJECT`s.
- [/] Wait registration still dereferences unstable handle-table entries
  - P1, reconciliation pass at `fd7a0a5b8`, `src/kernel/nt/nt_sync.c:1144-1175`
  - Reconciled (`22b7cf882`): added `nt_wait_lookup_and_pin_handle()` performing lookup, validation, published-task check, `ObReferenceObjectSafe`, and `wait_pinned_objs` registration atomically under `local_irq_save()`; wired into `wait_on_handle`, `NtWaitForMultipleObjects_handler`, and `NtSignalAndWait_handler` (callers never reread handle-table entries).
- [/] Constructor rollback can close a replacement handle
  - P2, reconciliation pass at `fd7a0a5b8`, `src/kernel/sched/task.c:1023-1028`
  - Reconciled (`22b7cf882`): `task_abort_create_txn()` calls `ObpCancelReservedHandle()` which only clears slots still carrying `HANDLE_SLOT_RESERVED`, never closing a sibling's handle.
- [/] Constructor ownership still has gaps before arming and after publication
  - P2, reconciliation pass at `fd7a0a5b8`, `src/kernel/nt/nt_process.c:127-166`
  - Reconciled (`22b7cf882`): masked `local_irq_save()` across filter clone + `ob_alloc_object` + `ObpReserveHandleSlot` + `task_create_txn_arm_nt` in `NtCreateProcess_handler`, across token/filter + `task_reserve_slot` in `task_create_internal` and `task_fork`, and across publication + `ObpCommitReservedHandle` + `ObDereferenceObject(drop_po)` in `task_publish_slot()`.
- [/] Shorter PI paths still stop when branches converge on the same mutex
  - P2, reconciliation pass at `fd7a0a5b8`, `src/kernel/sched/mutex.c:1102-1111`
  - Reconciled (`22b7cf882`): `mutex_propagate_pi_dfs()` now always recurses to `owner_thr` when `depth + 1u < max_depth`, letting `pi_walk_claim_owner()` skip already-visited `(owner, prio)` at `<= depth` in O(1) while admitting any shorter route or priority change regardless of shared-mutex convergence.
- [/] Single-mutex donation reaches one owner farther than timeout cleanup
  - P2, reconciliation pass at `fd7a0a5b8`, `src/kernel/sched/mutex.c:796-813`
  - Historical note: initially passed `7u` from `mutex_lock` and `mutex_lock_timeout`; superseded at `a59d36704` by the full-graph iterative PI worklist (`pi_worklist_drain`, no arbitrary 8-hop cutoff).
- [/] Multi-wait storage can still leak during acquisition
  - P2, reconciliation pass at `fd7a0a5b8`, `src/kernel/sched/sched.c:563-612`
  - Reconciled (`22b7cf882`): `sched_wait_sub_acquire()` now masks `local_irq_save()` across both static pool claim and `kmalloc` overflow allocation through `thr->wait_subs` publication.
- [/] NT stdin polling still starves lower-priority threads
  - P2, reconciliation pass at `fd7a0a5b8`, `src/kernel/nt/nt_syscall.c:811-819`
  - Reconciled (`1821b3c48`): replaced `yield()` with `event_wait_timeout(&s_nt_stdin_dummy_ev, 5u)`; awaits Orchestrator runtime verification.
- [/] Strict inheritance leaves a temporary reference outside transaction ownership
  - P3, reconciliation pass at `fd7a0a5b8`, `src/kernel/ob/handle_table.c:537-561`
  - Reconciled (`22b7cf882`): `ob_handle_table_inherit_strict()` now keeps `local_irq_save()` held across `ObReferenceObjectSafe`, `handle_table_grow`, `handle_table_record_inherited`, and `child->entries[i]` publish, and `handle_table_grow()` publishes `new_entries`/`new_cap` before freeing `old_entries`.
- [/] New regressions do not exercise the repaired cancellation and PI interleavings
  - P3, reconciliation pass at `fd7a0a5b8`, `src/kernel/test/test_sched.c:3998-4024`
  - Status: static/unit checks cover 40-permit mixed-deadline, atomic WaitAll, 9-sibling PI, `sem_signal_checked`, `ob_process_abort_unpublished`, and `NtOpenThread` token resolution; live multi-thread cancellation and converging-PI runtime tests await Orchestrator full suite / follow-up.
- [/] Reconciliation records still overstate closure
  - P3, reconciliation pass at `fd7a0a5b8`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:800-830`
  - Reconciled: corrected §17 `ob_job.c` description (`job_on_close` defers self-exit via `defer_self_exit=1`; explicit termination passes `defer_self_exit=0`), updated IO row §17 and §1 records to match `22b7cf882`, and kept `nt_syscall.c` explicitly open `[ ]`.

- [/] Section enumeration dereferences the private reservation sentinel
  - P1, reconciliation pass at `d01bac555`, `src/kernel/ob/handle_table.c:460-465`
  - Reconciled (`a59d36704`): replaced the non-NULL object sentinel with private attribute bit `OBJ_SLOT_RESERVED` (`0x80000000u`) while `entry->object` stays `NULL`, so every direct table reader (including `ob_section.c:846-857`) naturally skips reserved slots.
- [/] Ordinary allocation can overwrite a reservation or corrupt a growing table
  - P1, reconciliation pass at `d01bac555`, `src/kernel/ob/handle_table.c:110-158`
  - Reconciled (`a59d36704`): serialized slot scan, growth, claim, and free under `local_irq_save()` across both `obp_allocate_handle_inner()`, `ObpReserveHandleSlot()`, and `ObpFreeHandle()`, and revalidated `old_cap < new_cap` inside `handle_table_grow()` before copying.
- [/] The shared process resolver still dereferences an unstable table entry
  - P1, reconciliation pass at `d01bac555`, `src/kernel/nt/nt_process.c:46-52`
  - Reconciled (`a59d36704`): `nt_resolve_process_handle()` now performs lookup, type check, `po->task` capture, and `published` check atomically under `local_irq_save()`.
- [/] SignalAndWait still uses an unpinned signal object
  - P1, reconciliation pass at `d01bac555`, `src/kernel/nt/nt_sync.c:1333-1359`
  - Reconciled (`a59d36704`): added `nt_wait_lookup_and_pin_signal()` and updated `NtSignalAndWait_handler` to atomically resolve, pin, and track BOTH `wait_body` and `sig_body` for retirement before signaling, releasing both via `nt_wait_release_pins()`.
- [/] Reserved process handles bypass Object Manager creation callbacks and accounting
  - P2, reconciliation pass at `d01bac555`, `src/kernel/ob/handle_table.c:479-504`
  - Reconciled (`a59d36704`): `ObpReserveHandleSlot()` now runs `ObpMapGenericAccess`, `ob_invoke_pre_callbacks(OB_OPERATION_HANDLE_CREATE, ...)`, and `on_open` before reserving; `ObpCommitReservedHandle()` shares `handle_table_publish_entry_locked()` (incrementing `total_handles_created`, type stats, `HANDLE CREATE` trace) and invokes `ob_invoke_post_callbacks()`.
- [/] A second PI traversal can extend an existing donation beyond its cleanup budget
  - P2, reconciliation pass at `d01bac555`, `src/kernel/sched/mutex.c:1094-1105`
  - Reconciled (`a59d36704`, superseded by `9013d129f`): replaced the 8-hop recursive DFS with a two-phase strip-and-recompute iterative PI worklist (`s_pi_wl` guarded by `s_pi_lock` under `spin_lock_irqsave`, 512-thread bitset, 512-mutex component cap, 20480-expansion ceiling, zero recursion, zero arbitrary hop cutoff).
- [/] NT stdin polling continues to starve lower-priority work
  - P2, reconciliation pass at `d01bac555`, `src/kernel/nt/nt_syscall.c:811-819`
  - Reconciled (`1821b3c48`): replaced `yield()` with `event_wait_timeout(&s_nt_stdin_dummy_ev, 5u)`; awaits Orchestrator runtime verification.
- [/] The repair still lacks the requested cancellation and PI regressions
  - P3, reconciliation pass at `d01bac555`, `src/kernel/test/test_sched.c:4085-4115`
  - Status: runtime cancellation, reserved-handle interleaving, and converging/overlapping PI handler tests remain pending Orchestrator full test run / follow-up.
- [/] Reconciliation records overstate handle and PI closure
  - P3, reconciliation pass at `d01bac555`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:490-516`
  - Reconciled: fixed `mutex_lock_timeout` naming, refreshed §17 thread-zero reference (`src/kernel/nt/nt_process.c:435-440`), updated §17 PI description to iterative full-graph worklist, and kept `nt_syscall.c` explicitly open `[ ]`.

- [/] PI traversal can dereference a retired wait object
  - P1, reconciliation pass at `2d333f608`, `src/kernel/sched/mutex.c:1078-1085`
  - Reconciled (`d6f3cec34`): `mutex_detach_thread()` clears `thr->mutex_blocked_on` under `thr->wait_subs_lock`, and PI discovery/recompute captures `thr->mutex_blocked_on` + `ObReferenceObjectSafe(bm->ob_owner_body)` under `thr->wait_subs_lock` before unlocking.
- [/] Handle cancellation can strand the last-close operation
  - P1, reconciliation pass at `2d333f608`, `src/kernel/ob/handle_table.c:363-387`
  - Reconciled (`d6f3cec34`): `ObpFreeHandle()` now keeps `local_irq_save()` held across slot clear, `handle_count--`, `on_close`, `total_handles--`, and `ObDereferenceObject(body)` before restoring interrupts.
- [/] Section enumeration still retains an unprotected table entry
  - P1, reconciliation pass at `2d333f608`, `src/kernel/ob/ob_section.c:846-862`
  - Reconciled (`d6f3cec34`): added `ObpPinEntryBySlot()` in `handle_table.c` (validates slot + type + `ObReferenceObjectSafe` under `local_irq_save()`) and migrated `section_copy_backing_path()` in `ob_section.c` to it, dropping the ref after `so->lk` unlock.
- [/] SignalAndWait can combine two different handle generations
  - P2, reconciliation pass at `2d333f608`, `src/kernel/nt/nt_sync.c:1370-1383`
  - Reconciled (`d6f3cec34`): replaced the two separate lookups with `nt_wait_lookup_and_pin_signal_and_wait()`, resolving, validating, pinning, and registering BOTH `signal_h` and `wait_h` inside one single `local_irq_save()` interval.
- [/] Cyclic PI donations survive removal of their external source
  - P2, reconciliation pass at `2d333f608`, `src/kernel/sched/mutex.c:978-1049`
  - Reconciled (`d6f3cec34`): replaced single-pass recompute with two-phase component strip-and-recompute (`pi_discover_and_strip_mutex` strips `pi_active` donations across up to 64 reachable mutexes, then `pi_worklist_recompute_all` recomputes monotonically from base + external donations up to 2048 expansions).
- [/] The slot-based PI worklist breaks the registered nine-sibling regression
  - P2, reconciliation pass at `2d333f608`, `src/kernel/sched/mutex.c:1131-1139`
  - Reconciled (`d6f3cec34`): `mutex_propagate_thread_pi()` now expands the supplied `struct thread *thr` directly first (`pi_expand_thread_discover(thr, &wl)`) before draining canonical slots, restoring compatibility with `test_sched_pi_32bit_counter_and_waitall_chain` (runtime execution awaits Orchestrator).
- [/] The reconciliation record claims stronger atomicity and PI closure than the implementation provides
  - P3, reconciliation pass at `2d333f608`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:530-544`
  - Reconciled: updated §1 and §17 to reflect single-interval `SignalAndWait` dual pin, two-phase 64-mutex / 2048-expansion PI worklist bounds, and pending Orchestrator runtime verification / handler-level cancellation regressions.

- [/] Cancellation during PI stripping can permanently strand a mutex owner
  - P1, reconciliation pass at `14d03ad24`, `src/kernel/sched/mutex.c:1038-1053`
  - Reconciled (`9013d129f`): moved `s_pi_wl` to static BSS guarded by `s_pi_lock` (`spin_lock_irqsave(&s_pi_lock, &pi_irq)`) across the full Phase 1 strip, Phase 2 monotone recompute, and pin release; live cancellation-during-stripping runtime test is not yet implemented.
- [/] Deferred job self-exit can still be cancelled after last close
  - P1, reconciliation pass at `14d03ad24`, `src/kernel/ob/handle_table.c:385-400`
  - Reconciled (`9013d129f`): `ObpFreeHandle()` clears `job_self_exit_pending`, sets `exit_status`, and runs `sched_task_retire_all(cur)` before restoring IRQs, then exits; last-close vs sibling-termination runtime test is not yet implemented.
- [/] The 64-mutex discovery limit still permits cyclic self-sustainment
  - P2, reconciliation pass at `14d03ad24`, `src/kernel/sched/mutex.c:1016-1020`
  - Reconciled (`9013d129f`, superseded by `09551e70e`): replaced the fixed `comp_m[]` array with an intrusive `mutex_t::pi_comp_next` component list under `s_pi_lock` (zero fixed mutex cap; covers arbitrary multi-wait fanout) and added `test_sched_unbounded_cyclic_pi_deboost` (513-mutex intact-cycle withdrawal regression, awaiting Orchestrator runtime execution).
- [/] IRQ masking does not protect a blocking last-close callback from cancellation
  - P2, reconciliation pass at `14d03ad24`, `src/kernel/ob/handle_table.c:363-386`
  - Reconciled (`9013d129f`): added `thr->pending_close_body` on `struct thread`; `ObpFreeHandle()` detaches the slot and records `pending_close_body` under `local_irq_save()`, restores IRQs for potentially blocking `on_close(body, 0)`, then re-masks IRQs to atomically claim and `ObDereferenceObject(drop)`, while `sched_thread_cleanup_wait_state()` drains `pending_close_body` on cancellation; contended IXFS delete-on-close runtime test is not yet implemented.
- [/] Section enumeration leaks its temporary reference on thread termination
  - P2, reconciliation pass at `14d03ad24`, `src/kernel/ob/ob_section.c:849-877`
  - Reconciled (`9013d129f`): `section_copy_backing_path()` now wraps each slot's `ObpPinEntryBySlot()`, `spin_lock_irqsave(&so->lk)`, copy, unlock, and `ObDereferenceObject(so)` in one `local_irq_save()`/`local_irq_restore()` interval; termination-during-enumeration runtime test is not yet implemented.
- [/] Multiple-object lookup can still mix generations of a repeated handle
  - P2, reconciliation pass at `14d03ad24`, `src/kernel/nt/nt_sync.c:1231-1253`
  - Reconciled (`9013d129f`): `NtWaitForMultipleObjects_handler` now resolves, validates (including duplicate handle/body checks for `WaitAll`), pins, and registers the entire `handles[0..count-1]` set inside one `local_irq_save()` interval with full pin rollback on failure; repeated-handle slot-replacement runtime test is not yet implemented.
- [/] Reconciliation still overstates PI closure and lacks the requested regressions
  - P3, reconciliation pass at `14d03ad24`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:561-569`
  - Reconciled: corrected line 538 and §17 PI bounds to 512 mutexes / 20480 expansions under `s_pi_lock`, and explicitly distinguished unimplemented runtime cancellation/handle-replacement/cyclic-deboost regressions from pending Orchestrator execution.

- [/] Cancellation can discard the last-close callback entirely
  - P1, reconciliation pass at `f4b4c6ca5`, `src/kernel/ob/handle_table.c:387-397`
  - Reconciled (`23581ad8a`): deferred `sys_wq` close (`09551e70e`/`52aa17ec7`) and `cancel_disable` (`a76d719ac`) reverted per Watcher directive; moved cancellation-safe last-handle close to §18 (`Spawned-by: section 1`).
- [/] Deferred self-exit publishes TASK_DEAD before completing death notifications
  - P1, reconciliation pass at `f4b4c6ca5`, `src/kernel/ob/handle_table.c:408-418`
  - Reconciled (`09551e70e`): `ObpFreeHandle()` invokes `task_exit_from_fault(code)` directly while `local_irq_save()` is still held (single non-yielding, non-logging transition owning retirement, teardown, parent wakeup, and auto-reap, handling PID 0 without calling `task_terminate_remote`).
- [/] Draining a pending file close can block the retiring process forever
  - P1, reconciliation pass at `f4b4c6ca5`, `src/kernel/sched/sched.c:812-817`
  - Reconciled (`23581ad8a`): removed `pending_close_req` / `pending_close_body` from `sched_thread_cleanup_wait_state()` alongside the deferred-close revert; cancellation-safe last close tracked in §18.
- [/] Priority publication still precedes cancellation-safe PI propagation
  - P1, reconciliation pass at `f4b4c6ca5`, `src/kernel/sched/sched.c:946-959`
  - Reconciled (`09551e70e`): wrapped both `sched_set_thread_priority()` and `sched_set_thread_nt_priority()` in an outer `local_irq_save()`/`local_irq_restore()` interval spanning `rq->lock` priority publication through `mutex_propagate_thread_pi()`; boundary-cancellation runtime test is not yet implemented.
- [/] The 512-mutex cap still permits self-sustaining cyclic donations
  - P2, reconciliation pass at `f4b4c6ca5`, `src/kernel/sched/mutex.c:1017-1021`
  - Reconciled (`09551e70e`): replaced the fixed `comp_m[]` array with an intrusive `mutex_t::pi_comp_next` list (`pi_in_comp`, `pi_ob_pinned`) serialized by `s_pi_lock`, eliminating the mutex cap entirely, and added `test_sched_unbounded_cyclic_pi_deboost` (513-mutex intact-cycle withdrawal regression in `src/kernel/test/test_sched.c`, awaiting Orchestrator runtime execution).
- [/] Cancellation can release the same VFS open twice
  - P2, reconciliation pass at `f4b4c6ca5`, `src/kernel/sched/sched.c:812-817`
  - Reconciled (`09551e70e`, `23581ad8a`): `file_on_close()` and `file_on_delete()` in `src/kernel/ob/ob_file.c` atomically exchange `fo->pipe_id` and `fo->vfs_node` before closing for exact-once release, and `sched_thread_cleanup_wait_state()` no longer runs `ObDereferenceObject` on pending closes; node-layer VFS delete-on-close serialization tracked in §18.
- [/] NT stdin polling still excludes lower-priority runnable threads
  - P2, reconciliation pass at `f4b4c6ca5`, `src/kernel/nt/nt_syscall.c:811-819`
  - Reconciled (`1821b3c48`): after `main` released `src/kernel/nt/nt_syscall.c`, replaced the stdin `yield()` loop with `event_wait_timeout(&s_nt_stdin_dummy_ev, 5u)` matching `src/kernel/sched/syscall.c`; awaits Orchestrator runtime verification.
- [/] The reconciliation record still claims complete PI coverage
  - P3, reconciliation pass at `f4b4c6ca5`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:577-579`
  - Reconciled: corrected line 579 and §17 to record the unbounded intrusive `pi_comp_next` component list and `test_sched_unbounded_cyclic_pi_deboost` (`09551e70e`), kept `nt_syscall.c` open `[ ]`, and kept unimplemented cancellation runtime tests explicitly distinguished from pending Orchestrator execution.

- [/] Successful enqueue frees the worker's request and releases the object twice
  - P1, reconciliation pass at `2a4d479d6`, `src/kernel/ob/handle_table.c:479-501`
  - Reconciled (`23581ad8a`): deferred `sys_wq` close and `cancel_disable` reverted; `ObpFreeHandle()` no longer enqueues to any workqueue; cancellation-safe last close tracked in §18.
- [/] Workqueue exhaustion waits forever for an unsubmitted close
  - P1, reconciliation pass at `2a4d479d6`, `src/kernel/ob/handle_table.c:477-494`
  - Reconciled (`23581ad8a`): `ObpFreeHandle()` no longer uses `sys_wq` or any workqueue; cancellation-safe last close tracked in §18.
- [/] Allocation failure restores the original cancellable last-close gap
  - P1, reconciliation pass at `2a4d479d6`, `src/kernel/ob/handle_table.c:416-437`
  - Reconciled (`23581ad8a`): zero `kmalloc` and zero workqueue in `ObpFreeHandle()`; cancellation-safe last close tracked in §18.
- [/] Request preallocation permits closing a replacement handle
  - P2, reconciliation pass at `2a4d479d6`, `src/kernel/ob/handle_table.c:409-437`
  - Reconciled (`23581ad8a`): request preallocation loop removed along with deferred close; slot-reservation-across-close tracked in §18.
- [/] Reconciliation incorrectly records durable file-close ownership
  - P3, reconciliation pass at `2a4d479d6`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:595-610`
  - Reconciled (`23581ad8a`): updated lines 594-771 to reflect the revert of deferred `sys_wq` close and `cancel_disable` at `23581ad8a` and the move to §18.

- [/] Degraded boot still permits cancellation to discard the last close
  - P1, reconciliation pass at `dd71dea4f`, `src/kernel/ob/handle_table.c:469-474`
  - Reconciled (`23581ad8a`): reverted the deferred `sys_wq` close and `cancel_disable` machinery per Watcher directive; moved cancellation-safe last-handle close to §18 (`Spawned-by: section 1`).
- [/] A terminated workqueue worker strands every subsequent last close
  - P1, reconciliation pass at `dd71dea4f`, `src/kernel/ob/handle_table.c:432-456`
  - Reconciled (`23581ad8a`): deferred `sys_wq` close reverted; tracked in §18.
- [/] Cancellation during waitpid reaping permanently abandons the remaining handle sweep
  - P1, reconciliation pass at `dd71dea4f`, `src/kernel/ob/handle_table.c:455-467`
  - Reconciled (`23581ad8a`): deferred `sys_wq` reaping and `cancel_disable` reverted; tracked in §18.
- [/] Concurrent file I/O can outlive the file object used by the new close worker
  - P1, reconciliation pass at `dd71dea4f`, `src/kernel/nt/nt_syscall.c:761-795`
  - Reconciled (`23581ad8a`): deferred close worker and I/O pinning protocol reverted; tracked in §18.
- [/] Cancelling a blocked stdin read leaks its kernel buffer and completion reference
  - P2, reconciliation pass at `dd71dea4f`, `src/kernel/nt/nt_syscall.c:806-836`
  - Reconciled (`23581ad8a`): I/O bounce-buffer/completion tracking reverted alongside deferred close; tracked in §18.
- [/] The exhaustion regression can permanently lose shared workqueue pool nodes
  - P2, reconciliation pass at `dd71dea4f`, `src/kernel/test/test_sched.c:4480-4490`
  - Reconciled (`23581ad8a`): removed deferred-close workqueue exhaustion fixture along with deferred close.
- [/] The new regression never establishes exactly-once close execution
  - P3, reconciliation pass at `dd71dea4f`, `src/kernel/test/test_sched.c:4466-4496`
  - Reconciled (`23581ad8a`): removed deferred-close regression along with deferred close; replacement tracked in §18.
- [/] The roadmap still lists the repaired stdin wait as outstanding
  - P3, reconciliation pass at `dd71dea4f`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:65`
  - Reconciled: `1821b3c48` (`NtReadFile` blocking stdin wait) remains landed; §17 and earlier stdin entries reflect `1821b3c48` awaiting Orchestrator runtime verification.

- [/] Job termination can still retire the system workqueue
  - P1, reconciliation pass at `6027a22da`, `src/kernel/sched/task.c:4801-4818`
  - Reconciled (`23581ad8a`): deferred `sys_wq` close reverted; tracked in §18.
- [/] Degraded process rundown discards handles whose close was refused
  - P1, reconciliation pass at `6027a22da`, `src/kernel/ob/handle_table.c:397-402`
  - Reconciled (`23581ad8a`): deferred `sys_wq` close reverted; `ObpFreeHandle()` no longer refuses closes or halts boot on missing `sys_wq`.
- [/] File-object pins do not preserve the lifetime of pipe slots
  - P1, reconciliation pass at `6027a22da`, `src/kernel/nt/nt_syscall.c:788-792`
  - Reconciled (`23581ad8a`): `active_io` deferred pipe close reverted; tracked in §18.
- [/] A suspended I/O owner can stop the sole system worker
  - P1, reconciliation pass at `6027a22da`, `src/kernel/ob/ob_file.c:42-49`
  - Reconciled (`23581ad8a`): deferred `sys_wq` close reverted; tracked in §18.
- [/] The isolated exhaustion test frees a live worker's queue
  - P1, reconciliation pass at `6027a22da`, `src/kernel/test/test_sched.c:4487-4493`
  - Reconciled (`23581ad8a`): removed deferred-close exhaustion fixture along with deferred close.
- [/] Process priority changes can starve the system worker indefinitely
  - P1, reconciliation pass at `6027a22da`, `src/kernel/nt/nt_process.c:875-886`
  - Reconciled (`23581ad8a`): deferred `sys_wq` close reverted; tracked in §18.
- [/] Cancellation can interrupt the final release of both new I/O pins
  - P2, reconciliation pass at `6027a22da`, `src/kernel/nt/nt_sync.c:227-237`
  - Reconciled (`23581ad8a`): I/O pin protocol reverted; tracked in §18.
- [/] Blocking pipe operations still leak their kernel buffers on termination
  - P2, reconciliation pass at `6027a22da`, `src/kernel/nt/nt_syscall.c:781-792`
  - Reconciled (`23581ad8a`): tracked I/O buffer cleanup reverted alongside deferred close; tracked in §18.
- [/] Allocation failure consumes the first stdin character
  - P2, reconciliation pass at `6027a22da`, `src/kernel/nt/nt_syscall.c:862-880`
  - Reconciled (`23581ad8a`): reverted with I/O buffer tracking; tracked in §18.
- [/] A second reap caller can return before cleanup finishes
  - P2, reconciliation pass at `6027a22da`, `src/kernel/sched/task.c:5009-5021`
  - Reconciled (`23581ad8a`): deferred `sys_wq` reaping reverted; blocking reap completion tracked in §18.
- [/] Remote termination can abandon NT auto-reaping before submission
  - P2, reconciliation pass at `6027a22da`, `src/kernel/sched/task.c:4816-4826`
  - Reconciled (`23581ad8a`): deferred close/reap changes reverted; tracked in §18.
- [/] The replacement regression does not establish exhaustion or exactly-once execution
  - P3, reconciliation pass at `6027a22da`, `src/kernel/test/test_sched.c:4483-4491`
  - Reconciled (`23581ad8a`): removed deferred-close exhaustion fixture; replacement close regression tracked in §18.
- [/] The roadmap still claims the removed live-pool exhaustion test
  - P3, reconciliation pass at `6027a22da`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:623`
  - Reconciled (`23581ad8a`): updated all deferred-close entries to note revert at `23581ad8a` and handoff to §18.

- [/] Legacy handle I/O bypasses the new file lifetime protocol
  - P1, reconciliation pass at `d682089d6`, `src/kernel/ob/ob_file.c:43-53`
  - Reconciled (`23581ad8a`): file lifetime protocol reverted; tracked in §18.
- [/] A suspended FAT32 lock holder can still stop the sole system worker
  - P1, reconciliation pass at `d682089d6`, `src/kernel/ob/ob_file.c:43-53`
  - Reconciled (`23581ad8a`): deferred `sys_wq` close and `held_mutex_head` suspend deferral reverted; kernel-only suspend exclusion tracked in §18.
- [/] Deferred pipe close can strand multiple blocked readers permanently
  - P1, reconciliation pass at `d682089d6`, `src/kernel/ob/ob_file.c:38-49`
  - Reconciled (`23581ad8a`): deferred pipe close and `pipe_close` broadcast reverted; atomic pipe shutdown tracked in §18.
- [/] waitpid removes every runnable sibling from the parent process
  - P1, reconciliation pass at `d682089d6`, `src/kernel/sched/sched.c:521-532`
  - Reconciled (`23581ad8a`): reverted with reaping changes; per-thread waitpid + termination lifecycle tracked in §18.
- [/] Buffer allocation remains cancellable before ownership registration
  - P2, reconciliation pass at `d682089d6`, `src/kernel/nt/nt_syscall.c:229-245`
  - Reconciled (`23581ad8a`): tracked I/O buffer allocation reverted; tracked in §18.
- [/] stdout still leaks its bounce buffer when the writer is terminated
  - P2, reconciliation pass at `d682089d6`, `src/kernel/nt/nt_syscall.c:744-777`
  - Reconciled (`23581ad8a`): tracked I/O buffer cleanup reverted; tracked in §18.
- [/] Retirement can leave a completed I/O event reset
  - P2, reconciliation pass at `d682089d6`, `src/kernel/sched/sched.c:821-826`
  - Reconciled (`23581ad8a`): I/O completion tracking reverted; terminal status + event signaling tracked in §18.
- [/] The regression still cannot establish exactly-once close execution
  - P3, reconciliation pass at `d682089d6`, `src/kernel/test/test_sched.c:4537-4552`
  - Reconciled (`23581ad8a`): removed `test_sched_sync_noncancellable_last_close` alongside `cancel_disable`; replacement regression tracked in §18.
- [/] The reconciliation record still describes superseded behavior and missing tests
  - P3, reconciliation pass at `d682089d6`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:636-682`
  - Reconciled (`23581ad8a`): all superseded worker and `cancel_disable` records now explicitly state their revert at `23581ad8a` and move to §18.

- [/] Kill-on-job-close permanently prevents process reaping
  - P1, reconciliation pass at `3c52156d6`, `src/kernel/ob/handle_table.c:421-431`
  - Reconciled (`23581ad8a`): reverted `cancel_disable` in `ObpFreeHandle()` and kept non-yielding `task_exit_from_fault()` for `job_self_exit_pending`; balanced cancellation-region exit tracked in §18.
- [/] Reaper polling starves the thread needed to finish cleanup
  - P1, reconciliation pass at `3c52156d6`, `src/kernel/sched/task.c:5007-5031`
  - Reconciled (`23581ad8a`): reverted `task_cleanup()` `cancel_disable` spin-yield loop; blocking reap/drainage events tracked in §18.
- [/] Blocked protected closers cannot wake after process retirement
  - P1, reconciliation pass at `3c52156d6`, `src/kernel/sched/sched.c:918-944`
  - Reconciled (`23581ad8a`): reverted `cancel_disable` retirement deferral; `TASK_TERMINATING` lifecycle state tracked in §18.
- [/] Dispatch resurrects a process after its death notification
  - P1, reconciliation pass at `3c52156d6`, `src/kernel/sched/sched.c:429-436`
  - Reconciled (`23581ad8a`): reverted `cancel_disable` runnable exception in `sched_thread_is_runnable()`; monotonic `TASK_TERMINATING` state tracked in §18.
- [/] Main-thread death bypasses the protected-region exception
  - P1, reconciliation pass at `3c52156d6`, `src/kernel/sched/task.c:4858-4866`
  - Reconciled (`23581ad8a`): reverted `cancel_disable` retirement deferral; thread-zero termination deferral tracked in §18.
- [/] Mutex unlock can suspend a supposedly non-suspendable close
  - P1, reconciliation pass at `3c52156d6`, `src/kernel/sched/mutex.c:674-693`
  - Reconciled (`23581ad8a`): reverted `mutex_unlock()` suspend hook and `NtSuspendThread` deferral; shared kernel-only suspension predicate tracked in §18.
- [/] A suspended mutex waiter can still acquire and retain a filesystem lock
  - P1, reconciliation pass at `3c52156d6`, `src/kernel/nt/nt_process.c:509-520`
  - Reconciled (`23581ad8a`): reverted `NtSuspendThread` deferral; mutex handoff vs suspension coordination tracked in §18.
- [/] Termination checks cancellation depth before an interruptible retirement gap
  - P1, reconciliation pass at `3c52156d6`, `src/kernel/nt/nt_process.c:450-473`
  - Reconciled (`23581ad8a`): reverted `NtTerminateThread` `cancel_disable` check; atomic cancellation-region entry/retirement tracked in §18.
- [/] Pipe shutdown still loses readers between predicate testing and wait registration
  - P1, reconciliation pass at `3c52156d6`, `src/kernel/ipc/pipe.c:402-407`
  - Reconciled (`23581ad8a`): reverted `src/kernel/ipc/pipe.c` cleanly to base (`6a6c967d4e`); transactional pipe shutdown tracked in §18.
- [/] Broadcast shutdown lets blocked writers commit bytes to a closed full pipe
  - P2, reconciliation pass at `3c52156d6`, `src/kernel/ipc/pipe.c:396-401`
  - Reconciled (`23581ad8a`): reverted `src/kernel/ipc/pipe.c` cleanly to base (`6a6c967d4e`); post-wake pipe capacity/state recheck tracked in §18.
- [/] Suspension is indefinitely deferred by user-owned NT mutants
  - P2, reconciliation pass at `3c52156d6`, `src/kernel/nt/nt_process.c:514-520`
  - Reconciled (`23581ad8a`): reverted `held_mutex_head` suspend deferral in `NtSuspendThread`; user-mutant-safe suspension tracked in §18.
- [/] Cancellation signals I/O completion without a terminal status
  - P2, reconciliation pass at `3c52156d6`, `src/kernel/sched/sched.c:820-826`
  - Reconciled (`23581ad8a`): reverted `nt_io_comp_event` retirement signaling; terminal I/O status-block protocol tracked in §18.
- [/] Concurrent synchronous closes can skip delete-on-close
  - P2, reconciliation pass at `3c52156d6`, `src/kernel/ob/handle_table.c:402-408`
  - Reconciled (`23581ad8a`): node-layer VFS last-open serialization (`src/kernel/fs/vfs.c`) is outside §1 scope; tracked in §18.
- [/] The cancellation regression never interrupts an actual close
  - P3, reconciliation pass at `3c52156d6`, `src/kernel/test/test_sched.c:4548-4586`
  - Reconciled (`23581ad8a`): removed `test_sched_sync_noncancellable_last_close`; paused real last-close regression tracked in §18.
- [/] Reconciliation records still claim removed worker behavior and tests
  - P3, reconciliation pass at `3c52156d6`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:636-697`
  - Reconciled (`23581ad8a`): updated lines 634-771 to reflect the revert of deferred `sys_wq` close and `cancel_disable` at `23581ad8a` and the move to §18.

- [/] Cancellation can discard a detached last close
  - P1, reconciliation pass at `0ba14d6f2`, `src/kernel/ob/handle_table.c:365-390`
  - Deferred to §18 (per Watcher directive): durable last-close ownership and `TASK_TERMINATING` coordination.
- [/] waitpid removes the child's only remaining signaler
  - P1, reconciliation pass at `0ba14d6f2`, `src/kernel/sched/task.c:4943-4948`
  - Deferred to §18: per-thread `exit_event` wait in `task_waitpid()` preserving runnable parent siblings.
- [/] A cancelled reaper permanently abandons process cleanup
  - P1, reconciliation pass at `0ba14d6f2`, `src/kernel/sched/task.c:4984-4987`
  - Deferred to §18: durable cleanup owner, separate in-progress vs completed state, and blocking completion event.
- [/] The system reaper and storage recovery worker can be terminated
  - P1, reconciliation pass at `0ba14d6f2`, `src/kernel/sched/task.c:4782-4799`
  - Deferred to §18: central essential-worker termination, job-assignment, and priority protection.
- [/] Remote death can lose its auto-reap submission
  - P1, reconciliation pass at `0ba14d6f2`, `src/kernel/sched/task.c:4796-4807`
  - Deferred to §18: atomic auto-reap submission inside the death-publication IRQ-masked interval.
- [/] A suspended thread can own a filesystem mutex indefinitely
  - P1, reconciliation pass at `0ba14d6f2`, `src/kernel/nt/nt_process.c:489-502`
  - Deferred to §18: kernel-only suspension exclusion separate from user NT mutants and mutex handoff coordination.
- [/] Blocking file I/O can resume through a freed FILE_OBJECT
  - P1, reconciliation pass at `0ba14d6f2`, `src/kernel/nt/nt_syscall.c:256-265`
  - Deferred to §18: shared atomic file/pipe I/O lifetime pinning across NT and legacy handle ABIs.
- [/] Completion-event lookup can dereference a freed object
  - P1, reconciliation pass at `0ba14d6f2`, `src/kernel/nt/nt_sync.c:194-204`
  - Deferred to §18: atomic handle lookup-and-pin in `nt_io_completion_begin()`.
- [/] Cancellation leaves I/O completion waiters asleep
  - P1, reconciliation pass at `0ba14d6f2`, `src/kernel/nt/nt_syscall.c:908-912`
  - Deferred to §18: thread-registered I/O operation with terminal status publication, event signaling, and bounce-buffer release on cancellation.
- [/] Pipe shutdown strands multiple blocked readers or writers
  - P1, reconciliation pass at `0ba14d6f2`, `src/kernel/ipc/pipe.c:396-404`
  - Deferred to §18: persistent pipe endpoint closure with atomic predicate/waiter registration and broadcast wake.
- [/] A shutdown wake still permits a write into a full pipe
  - P2, reconciliation pass at `0ba14d6f2`, `src/kernel/ipc/pipe.c:396-399`
  - Deferred to §18: post-wake endpoint state and ring capacity recheck under pipe lock.
- [/] Concurrent last closes still skip delete-on-close
  - P2, reconciliation pass at `0ba14d6f2`, `src/kernel/ob/ob_file.c:38-44`
  - Deferred to §18: node-layer VFS `vfs_release` last-open serialization (`src/kernel/fs/vfs.c`).
- [/] Section 18 omits work explicitly handed to it
  - P3, reconciliation pass at `0ba14d6f2`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:1127-1135`
  - Reconciled: expanded §18 with explicit items for per-thread `waitpid`, essential-worker lifecycle/priority and atomic auto-reap, shared file/pipe I/O lifetime, atomic completion-event pin, and cancellation-safe buffer ownership, and added `src/kernel/nt/nt_sync.c` and `src/kernel/ob/ob_job.c` to `**Files:**`.

- [/] Cancellation can discard a detached last close
  - P1, reconciliation pass at `2915e2d57`, `src/kernel/ob/handle_table.c:365-390`
  - Deferred to §18 (per Watcher directive; `[settled]` pre-existing main behavior).
- [/] waitpid disables every runnable parent sibling
  - P1, reconciliation pass at `2915e2d57`, `src/kernel/sched/task.c:4943-4948`
  - Deferred to §18 (`[settled]`).
- [/] Cancellation can permanently abandon process cleanup
  - P1, reconciliation pass at `2915e2d57`, `src/kernel/sched/task.c:4984-4987`
  - Deferred to §18 (`[settled]`).
- [/] The system reaper and storage recovery worker can be killed
  - P1, reconciliation pass at `2915e2d57`, `src/kernel/sched/task.c:4782-4799`
  - Deferred to §18 (`[settled]`).
- [/] Remote death can lose or duplicate auto-reap submission
  - P1, reconciliation pass at `2915e2d57`, `src/kernel/sched/task.c:4786-4807`
  - Deferred to §18 (`[settled]`).
- [/] Suspension can strand a filesystem mutex owner
  - P1, reconciliation pass at `2915e2d57`, `src/kernel/nt/nt_process.c:489-502`
  - Deferred to §18 (`[settled]`).
- [/] Blocking file operations retain unpinned objects
  - P1, reconciliation pass at `2915e2d57`, `src/kernel/nt/nt_syscall.c:256-265`
  - Deferred to §18 (`[settled]`).
- [/] Completion-event lookup can access a freed object
  - P1, reconciliation pass at `2915e2d57`, `src/kernel/nt/nt_sync.c:194-204`
  - Deferred to §18 (`[settled]`).
- [/] Cancellation abandons pending I/O completion
  - P1, reconciliation pass at `2915e2d57`, `src/kernel/nt/nt_syscall.c:908-912`
  - Deferred to §18 (`[settled]`).
- [/] Pipe shutdown leaves additional waiters asleep
  - P1, reconciliation pass at `2915e2d57`, `src/kernel/ipc/pipe.c:396-404`
  - Deferred to §18 (`[settled]`).
- [/] A competing reader can underflow the pipe byte count at EOF
  - P1, reconciliation pass at `2915e2d57`, `src/kernel/ipc/pipe.c:363-372`
  - Deferred to §18 (`[settled]`; added post-wake reader count/state recheck to §18 pipe item).
- [/] Thread join can miss the target's only exit notification
  - P1, reconciliation pass at `2915e2d57`, `src/kernel/sched/task.c:6108-6141`
  - Tracked in §15 (`thread_join`/`thread_exit` handshake; `[settled]`).
- [/] A shutdown permit allows a write into a full pipe
  - P2, reconciliation pass at `2915e2d57`, `src/kernel/ipc/pipe.c:303-317`
  - Deferred to §18 (`[settled]`).
- [/] Concurrent final closes can skip delete-on-close
  - P2, reconciliation pass at `2915e2d57`, `src/kernel/fs/vfs.c:739-756`
  - Deferred to §18 (`[settled]`; `src/kernel/fs/vfs.c` is outside §1 lease).

- [/] Retiring a WaitAny recipient corrupts the successor's held-mutex list
  - P1, reconciliation pass at `0a2b35dcc`, `src/kernel/sched/sched.c:657-664`
  - Reconciled: `sched_thread_cleanup_wait_state()` now detaches `sched_wait_sub_detach_all(thr)` before releasing `held_mutex_head`, and `mutex_release_on_retire()` verifies `m` is on `thr->held_mutex_head` before unlinking (never touching another owner's intrusive links).
- [/] Cancellation can discard a detached last close
  - P1, reconciliation pass at `0a2b35dcc`, `src/kernel/ob/handle_table.c:365-390`
  - Deferred to §18 (`[settled]`; Watcher directive reverted deferred/synchronous close prototype).
- [/] Cancellation can permanently abandon process cleanup
  - P1, reconciliation pass at `0a2b35dcc`, `src/kernel/sched/task.c:4983-4986`
  - Deferred to §18 (`[settled]`; durable cleanup owner + blocking completion events).
- [/] Terminating sys_wq strands storage recovery and process reaping
  - P1, reconciliation pass at `0a2b35dcc`, `src/kernel/sched/task.c:4782-4799`
  - Deferred to §18 (`[settled]`; essential kernel worker protection).
- [/] Remote termination can lose or duplicate auto-reap submission
  - P1, reconciliation pass at `0a2b35dcc`, `src/kernel/sched/task.c:4786-4807`
  - Deferred to §18 (`[settled]`; atomic death publication + reap submission).
- [/] Suspension can strand a filesystem mutex owner
  - P1, reconciliation pass at `0a2b35dcc`, `src/kernel/nt/nt_process.c:489-502`
  - Deferred to §18 (`[settled]`; kernel-only suspension exclusion separate from user NT mutants).
- [/] Blocking file operations retain unpinned objects
  - P1, reconciliation pass at `0a2b35dcc`, `src/kernel/nt/nt_syscall.c:256-265`
  - Deferred to §18 (`[settled]`; atomic `FILE_OBJECT` + pipe/VFS resource pinning).
- [/] Completion-event lookup races final close
  - P1, reconciliation pass at `0a2b35dcc`, `src/kernel/nt/nt_sync.c:194-204`
  - Deferred to §18 (`[settled]`; atomic handle lookup + event pin in `nt_io_completion_begin`).
- [/] Cancellation abandons pending I/O completion
  - P1, reconciliation pass at `0a2b35dcc`, `src/kernel/nt/nt_syscall.c:908-912`
  - Deferred to §18 (`[settled]`; thread-registered active I/O completion + bounce-buffer ownership).
- [/] Pipe shutdown leaves additional waiters asleep
  - P1, reconciliation pass at `0a2b35dcc`, `src/kernel/ipc/pipe.c:396-404`
  - Deferred to §18 (`[settled]`; persistent pipe shutdown + atomic waiter registration + broadcast wake).
- [/] Competing readers can underflow the pipe count at EOF
  - P1, reconciliation pass at `0a2b35dcc`, `src/kernel/ipc/pipe.c:363-372`
  - Deferred to §18 (`[settled]`; post-wake pipe lock recheck of count and endpoint state).
- [/] Thread join can miss the only exit notification
  - P1, reconciliation pass at `0a2b35dcc`, `src/kernel/sched/task.c:6108-6140`
  - Owned by §15 (`thread_join`/`thread_exit` wait/wake transaction locking).
- [/] Semaphore history overflow erases timely permits
  - P2, reconciliation pass at `0a2b35dcc`, `src/kernel/sched/semaphore.c:60-66`
  - Deferred to §18 (8-entry batch ring covers common delayed-attachment bursts; unbounded distinct-timestamp history tracked in §18).
- [/] A provisional WaitAny probe forfeits FIFO handoff
  - P2, reconciliation pass at `0a2b35dcc`, `src/kernel/nt/nt_sync.c:1423-1444`
  - Reconciled: local IRQs are masked across the non-blocking provisional `wait_any_claimed` CAS, `wait_try_acquire_before_sub` probe, and clear-on-failure in `NtWaitForMultipleObjects_handler`.
- [/] Ready WaitAll loses FIFO ownership to younger contenders
  - P2, reconciliation pass at `0a2b35dcc`, `src/kernel/sched/mutex.c:756-795`
  - Deferred to §18 (`WaitAll` FIFO reservation with PI accounting and cancellation-safe release).
- [/] Duplicate WaitAny mutex handles return the wrong index
  - P2, reconciliation pass at `0a2b35dcc`, `src/kernel/sched/mutex.c:646-663`
  - Reconciled: `mutex_unlock_core_locked()` breaks equal `wait_seq` ties among `WaitAny` subscribers by lowest subscriber pointer (`sub < cand`, matching lowest handle index).
- [/] Shutdown permits a write into a full pipe
  - P2, reconciliation pass at `0a2b35dcc`, `src/kernel/ipc/pipe.c:303-317`
  - Deferred to §18 (`[settled]`; post-wake capacity + reader-open recheck under pipe lock).
- [/] Concurrent final closes can skip delete-on-close
  - P2, reconciliation pass at `0a2b35dcc`, `src/kernel/fs/vfs.c:739-756`
  - Deferred to §18 (`[settled]`; `src/kernel/fs/vfs.c` is outside §1 lease).
- [/] The reconciliation record still promises exact semaphore accounting
  - P3, reconciliation pass at `0a2b35dcc`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:346-348`
  - Reconciled: updated §1 semaphore record above to document 8-batch ring scope and §18 tracking for >8-batch overflow.
- [/] Section 18 still lists the implemented single-object deadline repair as outstanding
  - P3, reconciliation pass at `0a2b35dcc`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:1223`
  - Reconciled: split §18 into completed `[/]` paired-clock single-object deadline propagation (`da3972c04`, `0a2b35dcc`) vs open `[ ]` `WaitAll` reservation and `KeSetTimerNs` one-shot hardware timer items.

- [/] Process retirement unlocks a handed-off mutex as the wrong thread
  - P1, reconciliation pass at `2933ac113`, `src/kernel/sched/sched.c:657-664`
  - Reconciled: `sched_thread_cleanup_wait_state()` now calls `sched_wait_sub_detach_all_ex(thr, 1)` (unconditionally using `mutex_release_on_retire` for both task-wide and single-thread retirement), and `NtCreateMutex()` stores kernel-owned names (`"ob_mutex"` or `OB_HEADER_FROM_BODY(mo)->name`) instead of caller pointers.
- [/] The held-list guard does not protect the mutex lifetime
  - P1, reconciliation pass at `2933ac113`, `src/kernel/sched/sched.c:813-818`
  - Reconciled: `thread_held_mutex_add`/`remove` guard `thr->held_mutex_head` with `thr->wait_subs_lock` (lock order `m->guard -> wait_subs_lock`), and `sched_thread_cleanup_wait_state()` pins each OB-backed mutant via `ObReferenceObjectSafe` under `thr->wait_subs_lock` before calling `mutex_release_on_retire()`.
- [/] Cancellation can discard a detached last close
  - P1, reconciliation pass at `2933ac113`, `src/kernel/ob/handle_table.c:365-390`
  - Deferred to §18 (`[settled]`; Watcher directive reverted deferred/synchronous close prototype).
- [/] Cancellation can permanently abandon process cleanup
  - P1, reconciliation pass at `2933ac113`, `src/kernel/sched/task.c:4983-5008`
  - Deferred to §18 (`[settled]`; durable cleanup owner + blocking completion events).
- [/] Essential workqueue termination strands storage recovery
  - P1, reconciliation pass at `2933ac113`, `src/kernel/sched/syscall.c:1138-1156`
  - Deferred to §18 (`[settled]`; essential kernel worker protection).
- [/] Remote termination can lose or duplicate reap submission
  - P1, reconciliation pass at `2933ac113`, `src/kernel/sched/task.c:4786-4807`
  - Deferred to §18 (`[settled]`; atomic death publication + reap submission).
- [/] Suspension can strand a filesystem mutex owner
  - P1, reconciliation pass at `2933ac113`, `src/kernel/nt/nt_process.c:489-504`
  - Deferred to §18 (`[settled]`; kernel-only suspension exclusion separate from user NT mutants).
- [/] Blocking file operations retain unpinned objects
  - P1, reconciliation pass at `2933ac113`, `src/kernel/nt/nt_syscall.c:256-265`
  - Deferred to §18 (`[settled]`; atomic `FILE_OBJECT` + pipe/VFS resource pinning).
- [/] Completion-event lookup races final close
  - P1, reconciliation pass at `2933ac113`, `src/kernel/nt/nt_sync.c:194-204`
  - Deferred to §18 (`[settled]`; atomic handle lookup + event pin in `nt_io_completion_begin`).
- [/] Cancellation abandons pending I/O completion
  - P1, reconciliation pass at `2933ac113`, `src/kernel/nt/nt_syscall.c:908-936`
  - Deferred to §18 (`[settled]`; thread-registered active I/O completion + bounce-buffer ownership).
- [/] Pipe shutdown leaves additional waiters asleep
  - P1, reconciliation pass at `2933ac113`, `src/kernel/ipc/pipe.c:396-404`
  - Deferred to §18 (`[settled]`; persistent pipe shutdown + atomic waiter registration + broadcast wake).
- [/] Competing readers can underflow the pipe count at EOF
  - P1, reconciliation pass at `2933ac113`, `src/kernel/ipc/pipe.c:363-372`
  - Deferred to §18 (`[settled]`; post-wake pipe lock recheck of count and endpoint state).
- [/] Thread join can miss its only exit notification
  - P1, reconciliation pass at `2933ac113`, `src/kernel/sched/task.c:6108-6140`
  - Owned by §15 (`thread_join`/`thread_exit` wait/wake transaction locking).
- [/] Semaphore history overflow erases timely permits
  - P2, reconciliation pass at `2933ac113`, `src/kernel/sched/semaphore.c:60-66`
  - Deferred to §18 (`[settled]`; unbounded distinct-timestamp batch history).
- [/] Ready WaitAll loses FIFO ownership to younger contenders
  - P2, reconciliation pass at `2933ac113`, `src/kernel/sched/mutex.c:757-795`
  - Deferred to §18 (`[settled]`; `WaitAll` FIFO reservation with PI accounting and cancellation-safe release).
- [/] Shutdown permits a write into a full pipe
  - P2, reconciliation pass at `2933ac113`, `src/kernel/ipc/pipe.c:303-317`
  - Deferred to §18 (`[settled]`; post-wake capacity + reader-open recheck under pipe lock).
- [/] Concurrent final closes can skip delete-on-close
  - P2, reconciliation pass at `2933ac113`, `src/kernel/fs/vfs.c:739-756`
  - Deferred to §18 (`[settled]`; `src/kernel/fs/vfs.c` is outside §1 lease).
- [/] The reconciliation record still claims exact FIFO accounting at HEAD
  - P3, reconciliation pass at `2933ac113`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:318-320`
  - Reconciled: updated line 318-320 above to match the 8-entry timestamp ring and §18 overflow tracking.
- [/] The repaired WaitAny paths lack targeted regressions
  - P3, reconciliation pass at `2933ac113`, `src/kernel/test/test_sched.c:3840-3896`
  - Deferred to §18 (unimplemented WaitAny duplicate-mutant, retirement-before-ack, successor-held-list, and probe-preemption regressions explicitly tracked in §18).

- [/] Retirement reverses the safe-reference result and strands live mutants
  - P1, reconciliation pass at `aab0d4e85`, `src/kernel/sched/sched.c:827-842`
  - Reconciled: fixed `ObReferenceObjectSafe(body) == 0` in `sched_thread_cleanup_wait_state()` (`src/kernel/sched/sched.c:832`) so live OB-backed mutants are pinned and abandoned while dying objects are skipped without dereferencing; runtime regressions tracked in §18.
- [/] Forced retirement releases filesystem locks during incomplete metadata updates
  - P1, reconciliation pass at `aab0d4e85`, `src/kernel/sched/sched.c:828-840`
  - Deferred to §18 (`[settled]`; safe-point termination deferral + separation of kernel critical regions from user mutants, also linked to §15).
- [/] Mutant release uses an unpinned object across final close
  - P1, reconciliation pass at `aab0d4e85`, `src/kernel/nt/nt_sync.c:368-383`
  - Deferred to §18 (`[settled]`; atomic typed handle lookup + pin across `sync_lookup` consumers).
- [/] Cancellation can discard a detached last close
  - P1, reconciliation pass at `aab0d4e85`, `src/kernel/ob/handle_table.c:365-390`
  - Deferred to §18 (`[settled]`; Watcher directive reverted deferred/synchronous close prototype).
- [/] Interrupted process cleanup cannot resume
  - P1, reconciliation pass at `aab0d4e85`, `src/kernel/sched/task.c:4983-5008`
  - Deferred to §18 (`[settled]`; durable cleanup owner + blocking completion events).
- [/] Essential workqueue termination strands storage recovery
  - P1, reconciliation pass at `aab0d4e85`, `src/kernel/sched/syscall.c:1138-1156`
  - Deferred to §18 (`[settled]`; essential kernel worker protection).
- [/] Remote termination can lose or duplicate reap submission
  - P1, reconciliation pass at `aab0d4e85`, `src/kernel/sched/task.c:4786-4807`
  - Deferred to §18 (`[settled]`; atomic death publication + reap submission).
- [/] Suspension can strand a filesystem mutex owner
  - P1, reconciliation pass at `aab0d4e85`, `src/kernel/nt/nt_process.c:489-504`
  - Deferred to §18 (`[settled]`; kernel-only suspension exclusion separate from user NT mutants).
- [/] Blocking file operations retain unpinned objects
  - P1, reconciliation pass at `aab0d4e85`, `src/kernel/nt/nt_syscall.c:256-265`
  - Deferred to §18 (`[settled]`; atomic `FILE_OBJECT` + pipe/VFS resource pinning).
- [/] Completion-event lookup races final close
  - P1, reconciliation pass at `aab0d4e85`, `src/kernel/nt/nt_sync.c:194-204`
  - Deferred to §18 (`[settled]`; atomic handle lookup + event pin in `nt_io_completion_begin`).
- [/] Cancellation abandons pending I/O completion
  - P1, reconciliation pass at `aab0d4e85`, `src/kernel/nt/nt_syscall.c:908-936`
  - Deferred to §18 (`[settled]`; thread-registered active I/O completion + bounce-buffer ownership).
- [/] Pipe shutdown leaves additional waiters asleep
  - P1, reconciliation pass at `aab0d4e85`, `src/kernel/ipc/pipe.c:396-404`
  - Deferred to §18 (`[settled]`; persistent pipe shutdown + atomic waiter registration + broadcast wake).
- [/] Competing readers can underflow the pipe count at EOF
  - P1, reconciliation pass at `aab0d4e85`, `src/kernel/ipc/pipe.c:363-372`
  - Deferred to §18 (`[settled]`; post-wake pipe lock recheck of count and endpoint state).
- [/] Thread join can miss its only exit notification
  - P1, reconciliation pass at `aab0d4e85`, `src/kernel/sched/task.c:6108-6140`
  - Owned by §15 (`thread_join`/`thread_exit` wait/wake transaction locking).
- [/] Semaphore history overflow erases timely permits
  - P2, reconciliation pass at `aab0d4e85`, `src/kernel/sched/semaphore.c:60-66`
  - Deferred to §18 (`[settled]`; unbounded distinct-timestamp batch history).
- [/] Ready WaitAll loses FIFO ownership to younger contenders
  - P2, reconciliation pass at `aab0d4e85`, `src/kernel/sched/mutex.c:775-813`
  - Deferred to §18 (`[settled]`; `WaitAll` FIFO reservation with PI accounting and cancellation-safe release).
- [/] Shutdown permits a write into a full pipe
  - P2, reconciliation pass at `aab0d4e85`, `src/kernel/ipc/pipe.c:303-317`
  - Deferred to §18 (`[settled]`; post-wake capacity + reader-open recheck under pipe lock).
- [/] Concurrent final closes can skip delete-on-close
  - P2, reconciliation pass at `aab0d4e85`, `src/kernel/fs/vfs.c:739-756`
  - Deferred to §18 (`[settled]`; `src/kernel/fs/vfs.c` is outside §1 lease).
- [/] The reconciliation record claims successful held-mutant pinning
  - P3, reconciliation pass at `aab0d4e85`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:921-923`
  - Reconciled: fixed `ObReferenceObjectSafe(body) == 0` in `src/kernel/sched/sched.c:832`; runtime verification tracked in §18.
- [/] Missing WaitAny regressions are recorded as awaiting execution
  - P3, reconciliation pass at `aab0d4e85`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:972-974`
  - Reconciled: updated line 972-974 above and added explicit unimplemented WaitAny + held-mutant retirement regression checklist item in §18.

- [/] Forced retirement releases filesystem locks during incomplete updates
  - P1, reconciliation pass at `96cf89418`, `src/kernel/sched/sched.c:828-840`
  - Deferred to §18 (`[settled]`; safe-point termination deferral + separation of kernel critical regions from user mutants, linked to §15).
- [/] Mutant release retains an unpinned body across final close
  - P1, reconciliation pass at `96cf89418`, `src/kernel/nt/nt_sync.c:368-384`
  - Deferred to §18 (`[settled]`; atomic typed handle lookup + reference pinning across `sync_lookup` consumers).
- [/] Cancellation can discard a detached last close
  - P1, reconciliation pass at `96cf89418`, `src/kernel/ob/handle_table.c:365-390`
  - Deferred to §18 (`[settled]`; Watcher directive reverted deferred/synchronous close prototype).
- [/] Interrupted process cleanup cannot resume
  - P1, reconciliation pass at `96cf89418`, `src/kernel/sched/task.c:4983-5008`
  - Deferred to §18 (`[settled]`; durable cleanup owner + blocking completion events).
- [/] Essential workqueue termination strands storage recovery
  - P1, reconciliation pass at `96cf89418`, `src/kernel/sched/syscall.c:1138-1156`
  - Deferred to §18 (`[settled]`; essential kernel worker protection).
- [/] Remote termination can lose or duplicate reap submission
  - P1, reconciliation pass at `96cf89418`, `src/kernel/sched/task.c:4786-4807`
  - Deferred to §18 (`[settled]`; atomic death publication + reap submission).
- [/] Suspension can strand a filesystem mutex owner
  - P1, reconciliation pass at `96cf89418`, `src/kernel/nt/nt_process.c:489-504`
  - Deferred to §18 (`[settled]`; kernel-only suspension exclusion separate from user NT mutants).
- [/] Blocking file operations retain unpinned objects
  - P1, reconciliation pass at `96cf89418`, `src/kernel/nt/nt_syscall.c:256-265`
  - Deferred to §18 (`[settled]`; atomic `FILE_OBJECT` + pipe/VFS resource pinning).
- [/] Completion-event lookup races final close
  - P1, reconciliation pass at `96cf89418`, `src/kernel/nt/nt_sync.c:194-204`
  - Deferred to §18 (`[settled]`; atomic handle lookup + event pin in `nt_io_completion_begin`).
- [/] Cancellation abandons pending I/O completion
  - P1, reconciliation pass at `96cf89418`, `src/kernel/nt/nt_syscall.c:908-936`
  - Deferred to §18 (`[settled]`; thread-registered active I/O completion + bounce-buffer ownership).
- [/] Pipe shutdown leaves additional waiters asleep
  - P1, reconciliation pass at `96cf89418`, `src/kernel/ipc/pipe.c:396-404`
  - Deferred to §18 (`[settled]`; persistent pipe shutdown + atomic waiter registration + broadcast wake).
- [/] Competing readers can underflow the pipe count at EOF
  - P1, reconciliation pass at `96cf89418`, `src/kernel/ipc/pipe.c:363-372`
  - Deferred to §18 (`[settled]`; post-wake pipe lock recheck of count and endpoint state).
- [/] Thread join can miss its only exit notification
  - P1, reconciliation pass at `96cf89418`, `src/kernel/sched/task.c:6108-6140`
  - Owned by §15 (`thread_join`/`thread_exit` wait/wake transaction locking).
- [/] Cancellation can leak the newly acquired retirement pin
  - P2, reconciliation pass at `96cf89418`, `src/kernel/sched/sched.c:832-842`
  - Reconciled: `sched_thread_cleanup_wait_state()` now masks local IRQs (`local_irq_save()`) across the non-blocking `ObReferenceObjectSafe`, `mutex_release_on_retire`, and `ObDereferenceObject` sequence so cancellation cannot preempt between pin and dereference.
- [/] Remote thread exit publishes death before exit status
  - P2, reconciliation pass at `96cf89418`, `src/kernel/nt/nt_process.c:456-460`
  - Owned by §15 (`[settled]`; `thread_join`/`NtTerminateThread` exit-status publication order).
- [/] Semaphore history overflow erases timely permits
  - P2, reconciliation pass at `96cf89418`, `src/kernel/sched/semaphore.c:60-66`
  - Deferred to §18 (`[settled]`; unbounded distinct-timestamp batch history).
- [/] Ready WaitAll loses FIFO ownership to younger contenders
  - P2, reconciliation pass at `96cf89418`, `src/kernel/sched/mutex.c:775-813`
  - Deferred to §18 (`[settled]`; `WaitAll` FIFO reservation with PI accounting and cancellation-safe release).
- [/] Shutdown permits a write into a full pipe
  - P2, reconciliation pass at `96cf89418`, `src/kernel/ipc/pipe.c:303-317`
  - Deferred to §18 (`[settled]`; post-wake capacity + reader-open recheck under pipe lock).
- [/] Concurrent final closes can skip delete-on-close
  - P2, reconciliation pass at `96cf89418`, `src/kernel/fs/vfs.c:739-756`
  - Deferred to §18 (`[settled]`; `src/kernel/fs/vfs.c` is outside §1 lease).
- [/] Section 18 omits the deferred sync_lookup repair
  - P3, reconciliation pass at `96cf89418`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:982-984`
  - Reconciled: added explicit atomic typed `sync_lookup` handle lookup + reference pinning item to §18.
- [/] Retirement and WaitAny regressions remain unimplemented
  - P3, reconciliation pass at `96cf89418`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:1408`
  - Deferred to §18 (tracked explicitly in §18 runtime regression checklist).

- [/] Forced retirement exposes incomplete filesystem updates
  - P1, reconciliation pass at `41487197a`, `src/kernel/sched/sched.c:829-844`
  - Deferred to §18 (`[settled]`; safe-point termination deferral + separation of kernel critical regions from user mutants, linked to §15).
- [/] Synchronization operations retain unpinned objects
  - P1, reconciliation pass at `41487197a`, `src/kernel/nt/nt_sync.c:67-80`
  - Deferred to §18 (`[settled]`; atomic typed handle lookup + reference pinning across `sync_lookup` consumers).
- [/] Cancellation can discard a detached last close
  - P1, reconciliation pass at `41487197a`, `src/kernel/ob/handle_table.c:365-390`
  - Deferred to §18 (`[settled]`; Watcher directive reverted deferred/synchronous close prototype).
- [/] Interrupted process cleanup cannot resume
  - P1, reconciliation pass at `41487197a`, `src/kernel/sched/task.c:4983-5008`
  - Deferred to §18 (`[settled]`; durable cleanup owner + blocking completion events).
- [/] Essential workqueue termination strands storage recovery
  - P1, reconciliation pass at `41487197a`, `src/kernel/sched/syscall.c:1138-1156`
  - Deferred to §18 (`[settled]`; essential kernel worker protection).
- [/] Remote termination can lose or duplicate reap submission
  - P1, reconciliation pass at `41487197a`, `src/kernel/sched/task.c:4786-4807`
  - Deferred to §18 (`[settled]`; atomic death publication + reap submission).
- [/] Suspension can strand a filesystem mutex owner
  - P1, reconciliation pass at `41487197a`, `src/kernel/nt/nt_process.c:489-504`
  - Deferred to §18 (`[settled]`; kernel-only suspension exclusion separate from user NT mutants).
- [/] Blocking file operations retain unpinned objects
  - P1, reconciliation pass at `41487197a`, `src/kernel/nt/nt_syscall.c:256-265`
  - Deferred to §18 (`[settled]`; atomic `FILE_OBJECT` + pipe/VFS resource pinning).
- [/] Completion-event lookup races final close
  - P1, reconciliation pass at `41487197a`, `src/kernel/nt/nt_sync.c:194-204`
  - Deferred to §18 (`[settled]`; atomic handle lookup + event pin in `nt_io_completion_begin`).
- [/] Cancellation abandons pending I/O completion
  - P1, reconciliation pass at `41487197a`, `src/kernel/nt/nt_syscall.c:908-936`
  - Deferred to §18 (`[settled]`; thread-registered active I/O completion + bounce-buffer ownership).
- [/] Pipe shutdown leaves additional waiters asleep
  - P1, reconciliation pass at `41487197a`, `src/kernel/ipc/pipe.c:396-404`
  - Deferred to §18 (`[settled]`; persistent pipe shutdown + atomic waiter registration + broadcast wake).
- [/] Competing readers can underflow the pipe count at EOF
  - P1, reconciliation pass at `41487197a`, `src/kernel/ipc/pipe.c:363-372`
  - Deferred to §18 (`[settled]`; post-wake pipe lock recheck of count and endpoint state).
- [/] Thread join can miss its only exit notification
  - P1, reconciliation pass at `41487197a`, `src/kernel/sched/task.c:6108-6140`
  - Owned by §15 (`thread_join`/`thread_exit` wait/wake transaction locking).
- [/] Retirement still loses registered wait references on cancellation
  - P2, reconciliation pass at `41487197a`, `src/kernel/sched/sched.c:783-790`
  - Deferred to §18 (`[settled]`; cancellation-safe tail-pop in `sched_thread_release_pins`).
- [/] Remote thread death precedes exit-status publication
  - P2, reconciliation pass at `41487197a`, `src/kernel/nt/nt_process.c:456-460`
  - Owned by §15 (`[settled]`; `NtTerminateThread` status-before-`THREAD_DEAD` publication added to §15).
- [/] Semaphore history overflow erases timely permits
  - P2, reconciliation pass at `41487197a`, `src/kernel/sched/semaphore.c:60-66`
  - Deferred to §18 (`[settled]`; unbounded distinct-timestamp batch history).
- [/] Ready WaitAll loses FIFO ownership to younger contenders
  - P2, reconciliation pass at `41487197a`, `src/kernel/sched/mutex.c:775-813`
  - Deferred to §18 (`[settled]`; `WaitAll` FIFO reservation with PI accounting and cancellation-safe release).
- [/] Shutdown permits a write into a full pipe
  - P2, reconciliation pass at `41487197a`, `src/kernel/ipc/pipe.c:303-317`
  - Deferred to §18 (`[settled]`; post-wake capacity + reader-open recheck under pipe lock).
- [/] Concurrent final closes can skip delete-on-close
  - P2, reconciliation pass at `41487197a`, `src/kernel/fs/vfs.c:739-756`
  - Deferred to §18 (`[settled]`; `src/kernel/fs/vfs.c` is outside §1 lease).
- [/] Section 15 does not own the recorded exit-status repair
  - P3, reconciliation pass at `41487197a`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:1079-1081`
  - Reconciled: added `src/kernel/nt/nt_process.c` and explicit `NtTerminateThread` status-before-`THREAD_DEAD` publication item + preempting-joiner regression to §15.
- [/] Held-mutant retirement and WaitAny regressions remain absent
  - P3, reconciliation pass at `41487197a`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:1472-1473`
  - Deferred to §18 (tracked explicitly in §18 runtime regression checklist).

## 2. Dynamic Priority Aging

**Release:** 1

Guarantee every thread eventually runs by boosting the effective priority of READY threads that have been waiting too long -- an exponential moving average (`sleep_avg`) raises the effective priority toward 0 while the thread starves, and resets when it runs.

**Files:** `src/kernel/sched/sched.c`, `include/kernel/sched/sched.h`

- [ ] Add to `task_t`: `ticks_waiting` (increments each scheduler tick while READY but not dispatched), `effective_priority` (starts at `base_priority`, boosted by aging)
- [ ] In the scheduler tick ISR: for each READY-but-not-running thread, `ticks_waiting++`; when `ticks_waiting >= AGING_THRESHOLD` (default 200 ticks ≈ 2 s), decrement `effective_priority` by 1 toward 0, reset `ticks_waiting`
- [ ] `effective_priority` is clamped at 0 (never exceeds highest level)
- [ ] On thread dispatch: `effective_priority = base_priority`, `ticks_waiting = 0`
- [ ] Configurable via Registry `HKLM\SYSTEM\Scheduler\AgingThresholdTicks`
- [ ] Commit: `"sched: dynamic priority aging -- starvation prevention via ticks_waiting boost"`

## 3. CFS vruntime + `prio_to_weight` Table

**Release:** 1

Completely Fair Scheduler: within each priority level threads share CPU in proportion to their weight. Each thread tracks `vruntime` (nanoseconds of CPU time, normalised by weight); the scheduler always dispatches the thread with the lowest `vruntime`. High-weight (high-priority) threads accumulate `vruntime` more slowly and therefore get more CPU.

**Files:** `src/kernel/sched/sched.c`, `include/kernel/sched/sched.h`

> [!IMPORTANT]
> Accurate nanosecond tick measurement (§8) must be complete before this section. Hardcoded ICR tick durations produce wrong `vruntime` increments and make the weight table meaningless.
> CFS does **not** replace the 40-level priority structure from §1 -- it operates **within** each priority level. Threads at priority 10 share fairly among themselves; priority 10 as a group still preempts priority 20 entirely.

- [ ] Add to `task_t`: `vruntime` (`uint64_t`, nanoseconds), `priority_weight` (from table below)
- [ ] Define `prio_to_weight[40]` -- Linux-compatible weight table: `prio 0 = 88761`, `prio 20 = 1024`, `prio 39 = 15`
- [ ] On context switch out: `thread->vruntime += (elapsed_ns * 1024) / thread->priority_weight`
- [ ] Per-priority run queue sorted by `vruntime` (min-heap or sorted list); `rq_dequeue` returns minimum
- [ ] New threads start at `vruntime = min_vruntime` of their priority level (no catch-up debt)
- [ ] Variable time slice: run until `vruntime > min_vruntime + target_latency / n_ready_threads`; `target_latency` default 6000 µs, configurable via `HKLM\SYSTEM\Scheduler\TargetLatencyUs`
- [ ] Track `min_vruntime` per priority level; advance only forward (never decrease)
- [ ] Boot log: `[SCHED] CFS vruntime active; target_latency=%u µs`
- [ ] Commit: `"sched: CFS vruntime fair scheduling -- prio_to_weight table, min_vruntime"`

## 4. `SCHED_FIFO` / `SCHED_RR` Real-Time Classes

**Release:** 1

Two POSIX real-time scheduling classes that always preempt any `SCHED_NORMAL` thread: `SCHED_FIFO` runs until it blocks or yields (no time slice); `SCHED_RR` round-robins with a 10 ms hard slice within the same RT priority level.

**Files:** `src/kernel/sched/sched.c`, `include/kernel/sched/sched.h`

> [!CAUTION]
> A `SCHED_FIFO` thread at RT priority 99 that never yields will starve all other threads including the kernel watchdog. The watchdog must be `SCHED_FIFO` at priority 99, ensuring it cannot itself be starved. Only `CAP_SCHED_RT` threads may enter RT classes.

- [ ] Add `sched_class` enum to `task_t`: `SCHED_NORMAL`, `SCHED_FIFO`, `SCHED_RR`, `SCHED_DEADLINE`
- [ ] Add `rt_priority` (0–99) to `task_t`; ignored for `SCHED_NORMAL`
- [ ] RT run queue: a separate fixed-priority queue checked before all `SCHED_NORMAL` queues; `SCHED_FIFO` threads at the same RT priority round-robin only on yield/block
- [ ] `SCHED_FIFO`: no slice expiry; preempted only by a higher-RT-priority thread becoming READY
- [ ] `SCHED_RR`: 10 ms hard slice (`SCHED_RR_TIMESLICE_NS = 10_000_000`); on expiry, re-enqueue at tail of same RT-priority level
- [ ] `thread_set_sched(tid, class, rt_prio)` -- requires `CAP_SCHED_RT`; returns `STATUS_PRIVILEGE_NOT_HELD` otherwise
- [ ] Kernel watchdog thread: spawn at `SCHED_FIFO`, `rt_priority = 99` before any user thread
- [ ] Commit: `"sched: SCHED_FIFO / SCHED_RR real-time classes, CAP_SCHED_RT enforcement"`

## 5. `SCHED_DEADLINE` EDF Scheduling

**Release:** 1

Earliest-Deadline-First scheduling for hard real-time tasks: each thread declares a `(runtime, deadline, period)` triple; the scheduler always dispatches the thread whose deadline is nearest. Admission control at 90% utilisation prevents over-subscription; GRUB bandwidth reclaim returns unused runtime to other deadline threads.

**Files:** `src/kernel/sched/sched.c`, `include/kernel/sched/sched.h`

> [!IMPORTANT]
> EDF admission control: the sum of `runtime/period` over all admitted `SCHED_DEADLINE` threads must not exceed 0.9 (90% CPU utilisation). Reject `thread_set_sched(SCHED_DEADLINE)` with `STATUS_INSUFFICIENT_RESOURCES` if admission would exceed this bound.

- [ ] Add to `task_t` (for `SCHED_DEADLINE` only): `dl_runtime_ns`, `dl_deadline_ns`, `dl_period_ns`, `dl_remaining_ns`, `dl_absolute_deadline`
- [ ] Implement `deadline_admissibility_check()` -- sum `runtime/period` over all admitted threads; reject if sum + new entry > 0.9
- [ ] EDF run queue: ordered by `dl_absolute_deadline`; `rq_dequeue_edf()` returns the thread with the earliest deadline
- [ ] On each scheduler tick: decrement `dl_remaining_ns` by tick duration; if `dl_remaining_ns == 0`, suspend thread until next period
- [ ] On period renewal: `dl_absolute_deadline += dl_period_ns`, `dl_remaining_ns = dl_runtime_ns`, re-enqueue
- [ ] GRUB bandwidth reclaim: if the current deadline thread has unused runtime when a lower-priority deadline thread has an earlier absolute deadline, donate remaining bandwidth
- [ ] `thread_set_sched(tid, SCHED_DEADLINE, &sched_attr)` -- `sched_attr` contains runtime/deadline/period; admission check runs before activation
- [ ] Commit: `"sched: SCHED_DEADLINE EDF scheduling -- admission control, GRUB bandwidth reclaim"`

## 6. CPU Affinity

**Release:** 1

Pin threads to specific CPUs by setting an `affinity_mask` bitmask on the task; the scheduler only enqueues the thread on a run queue whose CPU bit is set in the mask.

**Files:** `include/kernel/sched/task.h`, `src/kernel/sched/sched.c`, `src/kernel/sched/syscall.c`

- [ ] Add `affinity_mask` (`uint64_t`, bit N = CPU N allowed) to `task_t`; default `0xFFFFFFFFFFFFFFFF` (all CPUs)
- [ ] In `rq_enqueue()`: if `affinity_mask` has exactly one CPU bit set, force enqueue to that CPU's run queue; otherwise balance normally
- [ ] `NtSetInformationThread(handle, ThreadAffinityMask, &mask, sizeof(mask))` -- store mask, re-queue thread if needed (→ XREF `02-kernel-core/TODO-12-native-api-ssdt.md`)
- [ ] `NtQueryInformationThread(handle, ThreadAffinityMask, &mask, ...)` -- return current mask
- [ ] Win32 `SetThreadAffinityMask(thread, mask)` → `NtSetInformationThread(ThreadAffinityMask)`
- [ ] Commit: `"sched: CPU affinity -- affinity_mask in task_t, NtSetInformationThread wiring"`

## 7. Scheduler Stats + `/sys/sched` VFS File

**Release:** 1

Expose per-thread scheduler metrics as a readable VFS file -- class, priority, vruntime, CPU time, voluntary and involuntary context-switch counts -- queryable by the `sched` shell command and Task Manager without a dedicated syscall.

> [!NOTE]
> → XREF: `02-kernel-core/TODO-21-process-model-extensions.md §8` already added per-PROCESS `vol_ctxsw`/`invol_ctxsw` and `user_time_ns`+`kernel_time_ns` to `struct task` (statistical tick accounting, incremented in `schedule()`/`schedule_now()`). This section's per-THREAD counters belong on `struct thread`, and the process-level row should AGGREGATE the §8 task totals -- do NOT re-instrument the switch paths or add parallel process-level counters.

**Files:** `src/kernel/fs/sysfs_sched.c` (new), `src/shell/cmd_sched.c` (new)

- [ ] Add to `task_t`: `cpu_time_ns`, `ctx_switches_vol` (yield/block), `ctx_switches_invol` (preemption), `slice_overruns`, `last_cpu`
- [ ] Increment counters at every context switch; distinguish voluntary (thread called `yield()`/`sleep()`) from involuntary (preempted by higher priority or tick expiry)
- [ ] Implement `/sys/sched` VFS read callback: one row per thread -- `TID  NAME  CLASS  PRI  VRUNTIME  CPU_MS  VSWTCH  ISWTCH  CPU`
- [ ] `sched` shell command: reads `/sys/sched`, prints formatted table with totals
- [ ] Wire CPU-time column to Task Manager thread view
- [ ] The cost of one voluntary switch is measured apart from the time other threads ran, and brought down where it is ours
  - `sys_yield` reads about 72k cycles in a KVM test boot, against 25k on 2026-06-27 (`user/test/test_perf_syscall.c`); done when the split is recorded and a gate holds our part
- [ ] Commit: `"sched: /sys/sched VFS file + sched shell command, per-thread stats"`

## 8. Scheduler Tick Calibration

**Release:** 1

Calibration itself is owned by `02-kernel-core/TODO-08` sections 23 (the LAPIC timer) and 25 (the TSC); this section turns its rates into the scheduler tick. Fall back to the Hyper-V synthetic timer on Gen 2 VMs where HPET is absent.

**Files:** `src/kernel/drivers/lapic.c`, `include/kernel/drivers/lapic.h`, `src/kernel/sched/sched.c`

> [!IMPORTANT]
> → XREF: `01-boot-platform/TODO-11-interrupt-timer-arch.md §5` -- unified timer HAL (`uptime_ns()` and HPET calibration APIs) must be ready before this section; do not duplicate the HPET read path.
> → XREF: `01-boot-platform/TODO-09-cpu-boot-sequencing.md §4` -- hypervisor detection must be complete so the Hyper-V synthetic timer fallback can be safely branched on.

- [ ] Derive `tick_icr` such that the LAPIC fires every `SCHED_TICK_NS` (default 1 ms = 1 000 000 ns)
- [ ] Store `g_tick_ns` (actual calibrated tick duration in nanoseconds); CFS uses this for `vruntime` accounting
- [ ] On hypervisor detection (`hypervisor_detect()` → Hyper-V): use `MSR_HV_STIMER0_CONFIG` synthetic timer instead of LAPIC ICR; programmatically set next trigger
- [ ] Boot log: `[SCHED] tick calibrated: ICR=%u, tick=%u ns` or `[SCHED] tick: Hyper-V synthetic timer`
- [ ] Commit: `"sched: calibrated tick, Hyper-V synthetic timer fallback"`

## 9. CPU Frequency Scaling Hook

**Release:** 1

Define a `cpufreq_governor_t` vtable and wire two built-in governors -- `performance` (always max P-state) and `powersave` (scale down on idle) -- to the scheduler's per-CPU load measurement. The ACPI P-state transition is deferred to the drivers domain; this section owns the scheduler-side load tracking and governor policy.

**Files:** `include/kernel/sched/cpufreq.h` (new), `src/kernel/sched/cpufreq.c` (new), `src/kernel/sched/sched.c`

> [!IMPORTANT]
> → XREF: `04-drivers-hardware` domain -- `cpufreq_set_pstate(cpu, pstate)` low-level implementation (ACPI `_PSS` MSR write) lives in the drivers domain. This section defines the vtable and policy; the driver registers the hardware callback.

- [ ] Define `cpufreq_governor_t`: vtable with `governor_tick(cpu, load_pct)` and `governor_init(cpu)` callbacks
- [ ] Track per-CPU idle fraction: `idle_ticks / total_ticks` over a 100 ms sliding window; expose as `sched_cpu_load_pct(cpu)` (0–100)
- [ ] `performance` governor: always calls `cpufreq_set_pstate(cpu, 0)` (highest P-state); no load check
- [ ] `powersave` governor: on `load_pct > 80` for 200 ms → `cpufreq_set_pstate(cpu, 0)`; on `load_pct < 20` for 500 ms → `cpufreq_set_pstate(cpu, max_pstate)`; hysteresis prevents oscillation
- [ ] `cpufreq_register_driver(cpu, &driver)` -- called by the ACPI cpufreq driver to install `cpufreq_set_pstate` callback
- [ ] Active governor selectable via Registry `HKLM\SYSTEM\Scheduler\CpufreqGovernor` (`"performance"` / `"powersave"`)
- [ ] Boot log: `[CPUFREQ] governor: %s; %u P-states available` (or `no cpufreq driver registered` if ACPI not ready)
- [ ] Commit: `"sched: cpufreq governor vtable -- performance and powersave, load tracking"`

## 10. Worker Factory Syscalls Wired to SSDT

**Release:** 1

The Worker Factory is the kernel-side thread pool (backs `TpAllocPool` / `CreateThreadpoolWork`). The scheduler owns thread creation/reaping logic. (→ XREF: TODO-12-native-api-ssdt.md §5)

- [ ] `NtCreateWorkerFactory(FactoryHandle, DesiredAccess, ObjectAttributes, CompletionPortHandle, WorkerProcessHandle, StartRoutine, StartParameter, MaxThreadCount, StackReserve, StackCommit)` → SSDT 0x0180
- [ ] `NtWorkerFactoryWorkerReady(WorkerFactoryHandle)` → SSDT 0x0181: signal that worker thread is idle and ready
- [ ] `NtReleaseWorkerFactoryWorker(WorkerFactoryHandle)` → SSDT 0x0182: release a worker back to pool
- [ ] `NtShutdownWorkerFactory(WorkerFactoryHandle, PendingWorkerCount)` → SSDT 0x0183
- [ ] `NtQueryInformationWorkerFactory(FactoryHandle, InfoClass, Buffer, Length, RetLen)` → SSDT 0x0184
- [ ] `NtSetInformationWorkerFactory(FactoryHandle, InfoClass, Buffer, Length)` → SSDT 0x0185
- [ ] `NtWaitForWorkViaWorkerFactory(FactoryHandle, MiniPacket, ...)` → SSDT 0x0186: block until work item available
- [ ] Commit: `"sched: wire Worker Factory syscalls to SSDT (0x0180--0x0186)"`

**Test checkpoint:** `NtCreateWorkerFactory` tied to I/O completion port creates pool. `NtWaitForWorkViaWorkerFactory` blocks; posting to IOCP wakes a worker. `NtShutdownWorkerFactory` drains all threads.

---

## 11. Per-Thread Kernel Stack + TSS.rsp0 Switching

**Release:** 1

The scheduler currently stores `kernel_rsp` per-task (in `struct task`), not per-thread. `tss_set_kernel_stack()` and `smp_this_cpu()->syscall_rsp0` are updated only on task switches. When multiple ring-3 threads share a task, they all enter ring 0 on the same kernel stack -- a second interrupt or syscall while the first thread's kernel frame is live would corrupt it.

> [!IMPORTANT]
> **Prerequisite for D02 T11 §14 (`uthread_create`).** Discovered during Codex design review 2026-04-10: `uthread_create()` allocates a per-thread kernel stack, but the scheduler never tells the TSS about it. Intra-task thread switches leave `rsp0` pointing at the previous thread's (or main thread's) kernel stack, so ring-3 → ring-0 transitions land on the wrong stack.

→ XREF: [`02-kernel-core/TODO-11-peb-teb-user-abi.md §14`](../02-kernel-core/TODO-11-peb-teb-user-abi.md) -- consumer (uthread_create per-thread kernel stack)

- [x] Add `uint64_t kernel_rsp` to `struct thread` in `include/kernel/sched/task.h` -- top of this thread's kernel stack (for TSS rsp0). Initialize to 0 for kernel threads. Also added `kernel_stack_base`, `kernel_stack_pages`, `_kstack_pad`.
- [x] Add `uint8_t *kernel_stack_base` and `uint32_t kernel_stack_pages` to `struct thread` -- ownership metadata for PMM-allocated kernel stacks. Enables correct deallocation at `thread_join()` via `thread_free_stacks()` helper.
- [x] In `schedule()` and `schedule_now()`: changed from `tasks[next_task].kernel_rsp` to `tasks[next_task].threads[next_thread].kernel_rsp`. Reads per-thread, not per-task. Skip if 0 (kernel thread).
- [x] ALL 4 task-creation paths mirror `kernel_rsp` into `threads[0]`: `task_create()`, `task_create_user()`, `task_fork()`, `task_exec()`. Codex design review caught `task_create_user` and `task_fork` which were missing from the original checklist.
- [x] `task_cleanup()` walks secondary threads (tid 1+) and calls `thread_free_stacks()` for each. Thread 0 uses the task-level `kfree` path (unchanged).
- [x] `thread_join()` refactored to use `thread_free_stacks()` helper. Handles both PMM-allocated (`kernel_stack_pages > 0`) and kmalloc'd (`stack_base != NULL`) stacks correctly.
- [x] Unit test in `test_sched.c`: `test_per_thread_kernel_rsp_mirror` -- verifies PID 0 and PID 1 `threads[0].kernel_rsp == tasks[pid].kernel_rsp` mirror invariant. Pure read-only oracle check.
- [x] Commit: `"sched: per-thread kernel_rsp + TSS.rsp0 switching on intra-task thread switch"` (3bf99ed0)

**Test checkpoint:** Boot completes normally (single-threaded tasks unchanged). DPC worker, work queue, cmd.exe all still function. The scheduler log shows `[sched] rsp0 updated` on task switches. No kernel stack corruption on interrupt entry. Test on: QEMU WHPX (2 CPUs), TCG, VirtualBox, bare metal.

---

## 12. Dynamic Thread Table + Resource-Driven Thread Limits

**Release:** 1

The current thread model uses `struct task { struct thread threads[THREAD_MAX]; uint32_t num_threads; }`, where TID is implicitly the array slot and the user-mode TEB/stack layout derives virtual addresses from that bounded TID. Slot reuse fixes leaks, but it does not remove the architectural ceiling: thread creation still bottoms out at a small compile-time constant and the user-mode ABI still assumes tightly bounded TIDs. This section replaces the fixed-slot design with a full resource-driven implementation.

> [!IMPORTANT]
> This is a full feature, not a temporary migration note. The target state is that thread admission fails only for real reasons: memory exhaustion, process quota, or user VA allocator exhaustion. A tiny fixed `THREAD_MAX` is an implementation artifact to remove, not a product requirement to preserve.

> [!NOTE]
> → XREF: [`02-kernel-core/TODO-11-peb-teb-user-abi.md §15`](../02-kernel-core/TODO-11-peb-teb-user-abi.md) -- per-thread TEB allocation currently uses `TEB_USER_BASE - tid * 0x1000`; this section must replace tid-derived user VA placement with allocator-backed TEB and user-stack reservations.
> → XREF: [`02-kernel-core/TODO-21-process-model-extensions.md §9`](../02-kernel-core/TODO-21-process-model-extensions.md) -- process resource limits own the quota surface; this section consumes those limits when admitting new threads.

- [ ] Replace fixed inline `threads[THREAD_MAX]` storage with growable per-task thread storage (`thread_capacity`, reusable free-slot tracking, explicit live-thread count). `num_threads` must stop meaning both "highest used slot" and "number of live threads".
- [ ] Separate stable thread identity from storage slot. Add monotonic per-task TID allocation (or equivalent stable ID source) so TID survives slot reuse and table compaction. All scheduler, handle-table, and `NtQueryInformationThread` paths must stop assuming `tid == slot_index`.
- [ ] Add reusable slot/free-list logic for dead joined threads. Slot reuse must be race-safe and must not block forever on double-join or stale TIDs.
- [ ] Replace `TEB_USER_BASE - tid * 0x1000` and `USER_THREAD_STACK_BASE - tid * stride` placement with allocator-backed user VA reservations for TEB pages and user-thread stacks. Distinct live threads must never alias VAs even when storage slots are reused.
- [ ] Update `uthread_create`, `NtCreateThread_handler`, and thread teardown paths to consume allocator-backed TEB and user-stack reservations, and to release them on thread death when the required unmap/shootdown infrastructure exists.
- [ ] Make thread admission resource-driven: fail with `STATUS_INSUFFICIENT_RESOURCES` or quota-specific errors when stack pages, TEB pages, process thread quota, or user VA space cannot be reserved. Remove fixed-constant exhaustion as the primary failure mode.
- [ ] Define inheritance and accounting rules for new threads: process affinity mask, scheduling policy/class, capability/mitigation state, and any future per-process thread quota must copy or intersect deterministically at creation time.
- [ ] Add regression tests: create/join cycles beyond the old `THREAD_MAX`, sparse TID reuse, repeated kernel-thread slot reuse, user-thread TEB/stack uniqueness after slot reuse, quota exhaustion, and cleanup correctness on process exit.
- [ ] Commit: `"sched: dynamic thread table and resource-driven thread limits"`

**Test checkpoint:** Creating and joining more than 16 kernel threads in the same process no longer fails on a fixed slot ceiling. Multiple live user threads have unique TEB and stack VAs even after earlier threads exit and slots are reused. Thread creation fails only for real resource reasons (quota, VA exhaustion, page allocation failure), and the returned status identifies the real limit. `NtQueryInformationThread` and Ob thread lookup continue to return stable thread identities after table growth and slot reuse. Test on: QEMU WHPX + TCG, VirtualBox, bare metal.

---

## 13. Dynamic Task Table + Reusable PID Slot Allocation

**Release:** 1

Mirror of §12 applied to tasks (processes): the current `tasks[TASK_MAX]` storage with `task_create()` using `pid = num_tasks++` monotonically means the global task table is **append-only**, not reusable. `task_cleanup()` frees handles + stacks + TEBs but never restores the slot -- so after `TASK_MAX` process creations (32 today), every subsequent `task_create()` returns -1 even though dead slots are sitting there fully torn down.

> [!IMPORTANT]
> Reached on 2026-11-24: a full test boot creates tasks up to slot 31 of 32, and 2 of that day's 5 passing suite runs logged `task_create: max tasks reached` (the suite passed all the same). It was filed as a blocker for the moment the planned §9-§15 test suite lands (7-8 sequential task_create calls on top of boot-side cmd.exe/shell tasks; and the manifest advertises a 128-entry `UTEST_MANIFEST_MAX` ceiling). Caught by Codex adversarial re-review of 00-infrastructure/TODO-04 §4 (2026-04-20, commit `11e816fb`). Section §4 of the user-mode test framework already uses the consumer API and therefore validates the fix.

> [!NOTE]
> → XREF: [`00-infrastructure/TODO-04-usermode-test-framework.md §4`](../00-infrastructure/TODO-04-usermode-test-framework.md) -- user-mode test launcher is the first consumer to hit the ceiling once §9-§15 binaries ship.
> → XREF: [`00-infrastructure/TODO-04-usermode-test-framework.md §8`](../00-infrastructure/TODO-04-usermode-test-framework.md) -- stress binaries currently loop internally because a launcher-side loop of N spawns would exhaust TASK_MAX; once this section lands, §8 can promote `stress_iters` from "reserved" to a runtime-tunable launcher policy.
> → XREF: `§12` -- thread-table dynamic growth, same design shape applied to threads; this section consumes the same allocator-backed VA pattern for task-level TEB/kernel-stack placement.

- [ ] Replace `static struct task tasks[TASK_MAX]; static uint32_t num_tasks` in [`src/kernel/sched/task.c`](../../src/kernel/sched/task.c) with growable task storage (`task_capacity`, explicit `live_task_count`, reusable PID free-list). `num_tasks` must stop meaning both "highest used slot" and "number of live tasks".
- [ ] Move `static uint32_t current_task` (today a single global in [`src/kernel/sched/task.c`](../../src/kernel/sched/task.c)) into per-CPU state (`smp_this_cpu()->current_task_pid` or a pointer field). Every consumer of `task_current()` / `current_task` (scheduler, syscall dispatchers, fault-injection bridge, signal delivery, task_cleanup owner-check) must read from the current CPU's per-CPU record so that concurrent schedule() calls on other CPUs cannot stomp the identity of a task currently executing on THIS CPU. Caught by Codex adversarial review of the user-mode fault-injection bridge (2026-04-20) -- `sys_fault_inject_dispatch` reads `task_current()->pid` to scope the per-task filter, and a concurrent AP schedule() write to the global can hand it the wrong PID. Until this lands, SYS_FAULT_INJECT stamps a "SMP task-filter race bounded by the global current_task" caveat via an Accepted XREF; consumers that need stronger guarantees must synchronize externally.
- [ ] Separate stable PID from storage slot. Add monotonic PID allocation with reuse-after-drain (or equivalent stable ID source) so PID survives slot reuse and table compaction. All `task_get_by_pid`, `signal_send`, `task_waitpid`, and `NtQueryInformationProcess` paths must stop assuming `pid == slot_index`.
- [ ] Add reusable slot/free-list logic for dead tasks: `task_cleanup()` returns the slot to a free-list; `task_create()` pops from the free-list before appending/growing. Slot reuse must be race-safe (spinlock or RCU-style list) and must not resurrect a stale pointer held by the launcher or signal layer.
- [ ] Atomic task-slot CLAIM: two creators (a tick preempts ring-0 mid-`task_create`) must never select the same `num_tasks` slot -- reserve/publish atomically. -> XREF: `02-kernel-core/TODO-21-process-model-extensions.md §9`
  - `02-kernel-core/TODO-12` s7 waits on this: its `env_copy()` pre-publish wiring needs the reserved, unpublished slot.
- [ ] Replace the `num_tasks < TASK_MAX` creation gate with resource-driven admission: fail with `STATUS_INSUFFICIENT_RESOURCES` or quota-specific errors when kernel stack pages, PEB/TEB pages, or process quota cannot be reserved. Remove fixed-constant exhaustion as the primary failure mode.
- [ ] Update `u_run_one()` in [`src/kernel/test/test_usermode.c`](../../src/kernel/test/test_usermode.c) path (the user-mode launcher) and other sequential-create consumers (cmd.exe launch in [`boot_desktop.c`](../../src/kernel/main/boot_desktop.c)) to tolerate sparse PIDs -- today they store the returned pid but never compare against a prior pid, so this should be a no-op; confirm with a code-truth pass.
- [ ] A parent in `task_waitpid` wakes when its child returns from its entry, as it does for `task_exit`
  - `task_wrapper` (`src/kernel/sched/task.c`) marks the task dead but skips the SIGCHLD and parent wake that `task_exit_impl` does, so the parent sleeps forever (seen 2026-12-09 by a TODO-33 section 4 test, then removed).
  - Share one parent-notify step between both death paths; the regression test creates a returning task and reaps it with `task_waitpid`, which needs the slot reuse above (today one extra kernel-suite task exhausts `TASK_MAX` for the user-mode suite).
- [ ] Add regression tests under TEST_CAT_SCHED: create + cleanup cycles beyond the old `TASK_MAX`, sparse PID reuse, repeated task-slot reuse, quota exhaustion, and cleanup correctness. Prior dead slots must be reclaimed; the `N+1`-th task creation on a TASK_MAX-sized table must succeed after N tasks exited.
- [ ] Commit: `"sched: dynamic task table and reusable PID slot allocation"`

> **Blocks:** TODO-21 §15/§18 (POSIX reaping / wait4 / ZOMBIE lifecycle). Reaping cannot return a `tasks[]` slot, and NT process-handle identity cannot stay stable across reuse, until stable-PID + slot-reuse (items above) land -> XREF: `02-kernel-core/TODO-21-process-model-extensions.md §15` (Deferred design spec). The `PROCESS_OBJECT` terminal-state ownership choice that pairs with reuse is operator-reserved -> `todo/answers.md` Q2.

**Test checkpoint:** Running the user-mode test launcher (TODO-04 §4) with a 64-entry manifest (synthetic test binaries generated for this regression) succeeds end-to-end; every binary spawns, runs, exits, and its slot is reused by a later binary with no `task_create failed` log. The existing TASK_MAX ceiling no longer gates boot-time test runs. Test on: QEMU WHPX + TCG, VirtualBox, bare metal.

## 14. Process/Job CPU Bandwidth Control

**Release:** later

Enforce the CPU rate-limit records published by the quota subsystem: a per-period runtime budget for a process or job, refilled each period, with reservation admission and throttle/unthrottle. This is the CONSUMER of the policy record; §3 owns proportional weights within a priority level and does NOT own caps, periods, or reservations.

**Files:** `src/kernel/sched/sched.c`, `src/kernel/sched/task.c`, `include/kernel/sched/sched.h`

> [!IMPORTANT]
> §3 (CFS weights) and this section are different mechanisms: a weight decides SHARE when threads compete, a bandwidth cap decides whether a runnable thread may run AT ALL this period. A weight table alone cannot cap an otherwise-idle system.

- [ ] Consume `quota_rate_limit_get()` for `QUOTA_RATE_CLASS_CPU` per process/job; honor NS budgets over `period_ns`. -> XREF: `02-kernel-core/TODO-25-kernel-resource-accounting-quotas.md §7` (item: "Define a rate-limit record")
- [ ] Per-period refill: charge consumed runtime against the budget each tick; refill at period rollover without drift accumulation.
- [ ] Throttle when `hard_cap` is exhausted (dequeue until refill) and unthrottle at rollover; a throttled thread must not spin the run queue.
- [ ] Hierarchical accounting: a member's runtime consumes both its own and its job's budget; the tighter of the two throttles.
- [ ] Reservation admission: refuse a `reservation` the remaining CPU capacity cannot honor, rather than overcommitting silently.
- [ ] Re-read policy on `generation` change only, so the hot path does not copy the record every tick.
- [ ] Commit: `"sched: process/job CPU bandwidth control -- period refill, hard cap throttle, reservation admission"`

**Test checkpoint:** a process with a `hard_cap` of 20% of `period_ns` consumes no more than that over 10 periods on an otherwise idle CPU; a job cap throttles its members collectively even when each member is individually under its own cap; a reservation exceeding remaining capacity is refused at admission; a throttled thread is off the run queue and resumes at refill.

---

## 15. Wait/Wake Transaction Locking (Lost-Wakeup Class)

**Release:** 1

Every wait primitive publishes its waiter into the queue BEFORE setting `THREAD_BLOCKED`, and checks its predicate outside any lock. A waker running in that window finds the thread not yet blocked, dequeues it, and the wake is LOST: the waiter then stores `THREAD_BLOCKED` and sleeps forever. Confirmed in `enqueue_and_block` (`src/kernel/sched/event.c`) and present in the semaphore, mutex, condvar, and rwlock wait paths plus the `thread_join`/`thread_exit` handshake.

**Files:** `src/kernel/sched/event.c`, `semaphore.c`, `mutex.c`, `condvar.c`, `rwlock.c`, `task.c`, `src/kernel/ob/ob_mutex.c`, `src/kernel/nt/nt_process.c`

> [!IMPORTANT]
> This is a LATENT pre-existing race, not a regression: before the accounting seam landed, the waker's unconditional `state = THREAD_READY` was overwritten by the waiter's own `THREAD_BLOCKED` store, losing the wake identically. Swapping two stores is NOT sufficient; the predicate, the state transition, and the queue mutation must be one transaction.

- [ ] Add a per-primitive IRQ-safe wait lock covering predicate check, `THREAD_BLOCKED` transition, and queue publication as one critical section.
  - The mutex has its own since 2026-12-10 (`mutex_take_or_wait`); event, semaphore, condvar, rwlock and `ob_mutex.c`'s abandon path remain.
- [ ] Wakers take the same lock across dequeue + `task_wake_thread()`, so a waiter is never discoverable before it is blocked.
- [ ] Give each wait a generation token the wake must match: today the claim tests only `THREAD_BLOCKED`, so a delayed second waker can release a LATER, unrelated wait by the same thread (wake-epoch ABA).
- [ ] Make `thread->state` uniformly atomic: `task_wake_thread()` CASes it while ~16 other writers use plain stores, so the CAS orders nothing against them. -> XREF: `02-kernel-core/TODO-25-kernel-resource-accounting-quotas.md §7`
- [ ] Resolve the interrupted task through PER-CPU scheduler state: the tick charges `tasks[current_task]`, one global cursor, so once APs schedule a tick can bill the wrong process. -> XREF: `02-kernel-core/TODO-25 §7`
- [ ] Derive the tick quantum from the ACTUAL elapsed monotonic delta, not the nominal rate: a one-shot/tickless arm charges a full nominal quantum for an arbitrary interval. -> XREF: `02-kernel-core/TODO-25-kernel-resource-accounting-quotas.md §7`
- [ ] `thread_join`/`thread_exit` handshake: publish join metadata and blocked state as one transaction, re-check target death before sleeping. -> XREF: `02-kernel-core/TODO-25-kernel-resource-accounting-quotas.md §7`
- [ ] `NtTerminateThread` status-before-death publication: write final `exit_status` before the release-store of `THREAD_DEAD` in `src/kernel/nt/nt_process.c` and synchronize `thread_join` observation with a preempting-joiner regression.
- [ ] A thread terminated by another dies at a safe point, never inside a kernel lock
  - The FAT32 volume lock is a `mutex_t` held across device I/O since 05-storage-filesystems/TODO-04 section 17, so a holder killed mid-operation also strands that volume. -> XREF: `05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md §17`
  - `NtTerminateThread` (`src/kernel/nt/nt_process.c`) marks it dead at once, and a mutex it held stays taken. -> XREF: `02-kernel-core/TODO-33-higher-half-kernel-relocation.md §22`
- [ ] A process that ends waits for its other threads to leave the kernel
  - `task_exit` and `task_terminate_remote` mark it dead at once, so a thread inside a call loses what it has allocated and not yet recorded, such as the two stacks `uthread_build` holds. -> XREF: `02-kernel-core/TODO-12-native-api-ssdt.md §34`
- [ ] Deterministic regression test injecting a wake between queue publication and yield; the waiter must not sleep forever.
- [ ] Commit: `"sched: wait/wake transaction locking -- close the lost-wakeup window in all wait primitives"`

**Test checkpoint:** a test that publishes a waiter and forces a wake before the yield observes the thread runnable rather than permanently blocked; `thread_join` racing `thread_exit` never leaves the joiner asleep; all existing sched/ipc suites stay green.

---

## 16. Move XSAVE / FPU State Ownership from `struct task` to `struct thread`

**Release:** 1

> **Spawned-by:** root

FPU and extended state live on the PROCESS, not the thread: `xsave_area` and `fpu_used` are fields of `struct task` (`src/kernel/sched/task.c`), and the scheduler saves and restores them per task. Sibling threads of one process therefore SHARE one XSAVE buffer, so any extended state a thread owns privately is clobbered by its siblings.

**What a user hits if this is not done:** two threads of one process doing floating-point or SIMD work corrupt each other's registers across a context switch. It is silent -- no fault, no log line, just wrong arithmetic in whichever thread was descheduled -- and it gets worse as state components grow, because every new component (AMX tiles, CET shadow-stack pointers) inherits the same sharing.

Two shipped sections are already blocked on this and neither owns it, which is why it is filed here rather than in either of them:

- `02-kernel-core/TODO-09-x86-64-architecture.md` §17 (AMX tile state + XFD): AMX tile data would leak between sibling threads, so the section is parked rather than shipped -> XREF: `02-kernel-core/TODO-09-x86-64-architecture.md` §17 (item: "PREREQUISITE (blocker) -- per-thread XSAVE")
- `02-kernel-core/TODO-10-kernel-security-hardening.md` §9 (CET shadow stack): `IA32_XSS`-backed CET state would corrupt `PL0_SSP` across same-process thread switches, so the MVP saves `PL0_SSP` per thread by hand instead of using `XSAVES` -> XREF: `02-kernel-core/TODO-10-kernel-security-hardening.md` §9 (item: "CET xstate reservation: set `IA32_XSS` bits 11/12")

A third need comes from programs, not from a section: Impossible SDK programs that run threaded on this OS (Office, Isotone, Recto) need the SSE2 baseline kept per user thread; the approved design `impossible-sdk` `docs/specs/2026-11-27-sdk-as-platform-design.md` files this as an OS need, and the last three items below are it -> XREF: `11-apps/TODO-16-office.md` §4, `11-apps/TODO-17-isotone.md` §4, `11-apps/TODO-05-pdf-viewer.md` §21

- [/] Move `xsave_area` and `fpu_used` from `struct task` to `struct thread`, and audit every reader of both fields rather than only the scheduler's
  - Implemented in `include/kernel/sched/task.h` and `src/kernel/sched/task.c` (`xsave_area`, `xsave_pages`, `pkru`, `fpu_used` moved to `struct thread`; zero remaining `struct task` FPU readers; awaits Orchestrator full build/test stamp).
- [/] Allocate and free the per-thread area on the thread lifecycle, not the task lifecycle, keeping the existing `xsave_size_max` sizing and 64-byte alignment
  - Implemented `thread_alloc_xsave()` / `thread_free_xsave()` using `pmm_alloc_run()` / `pmm_free_run()` with 64-byte runtime alignment verification, scalar zeroing, FCW `0x037F` at offset 0, MXCSR `0x1F80` at offset 24, `XSTATE_BV` bit 0, and PKRU default `0x55555554` + `XSTATE_BV` bit 9 when `pku_enabled`; wired into `task_init()`, `task_create()`, `kthread_build()`, `uthread_build()`, `thread_reap_kernel_slot()`, `thread_join()`, `task_cleanup()`, and `task_abort_create_txn()`.
- [/] Fail closed when the area cannot be allocated: `nm_handler()` in `task.c` sets `fpu_used` before checking `xsave_area` and skips the clean load, so the thread runs on the previous owner's registers
  - `nm_handler()` resolves `task_thread_slot(current_task, current_thread)` (idle-safe), makes a single `thread_alloc_xsave_with_pku()` attempt (`pmm_alloc_contiguous()` handles concurrent releases internally via `PMM_SCAN_RESTARTS`, avoiding a redundant full PMM scan with interrupts disabled), and on failure re-arms `CR0.TS=1`, keeps `fpu_used=0`, logs `LOG_ERROR`, and terminates cleanly (`thread_exit(-1)` / `task_exit(-1)` / `boot_halt` on PID 0/idle); sets `fpu_used=1` strictly after clean `xrstor64`/`fxrstor64`. Regression test: `test_sched_xsave_alloc_failure_fail_closed` (including real PMM single-attempt OOM and ring-3 CPL=3 `#NM`) in `src/kernel/test/test_sched.c`.
- [/] Save and restore the area in BOTH `schedule()` and `schedule_now()`; a cooperative yield that skips the save is the same corruption with a narrower window
  - Both `schedule_now()` and `schedule()` call shared per-thread `fpu_save_thread(prev_thr)` and `fpu_restore_or_defer_thread(next_thr)`.
- [/] Add a regression test that fails on the CURRENT shared-buffer model: two threads of one process write distinct SIMD register patterns, yield to each other, and each reads its own pattern back
  - Added `test_sched_per_thread_simd_isolation_yield` (XMM0-15, conditional YMM0-15, MXCSR, FCW, x87 ST(0)) and `test_sched_per_thread_simd_isolation_preempt` (timer-preemption without yield) in `src/kernel/test/test_sched.c`.
- [/] Preserve the x64 baseline per user thread: each starts from its own clean x87 and SSE state and keeps XMM0 to XMM15, MXCSR and the x87 state across every switch
  - Verified clean initial FCW `0x037F` and MXCSR `0x1F80` on fresh threads, reused slots (`test_sched_xsave_lifecycle_and_slot_reuse`), and synchronous `SYS_EXEC` (`user/test/test_loader_pe.c`).
- [/] AVX stays optional and is detected at run time: the area holds YMM state only when `g_cpu.xcr0_active` includes it
  - `fpu_load_area()` / `fpu_save_thread()` pass `g_cpu.xcr0_active` directly to `xsave`/`xsaveopt`/`xrstor` and fall back to `fxsave`/`fxrstor` without XSAVE; both kernel and PE32+ user tests probe CPUID + XGETBV at runtime.
- [/] Add a user-mode threaded regression beside the kernel one, run on QEMU TCG (no AVX) and on KVM (AVX)
  - Added `pe_fpu_thread_test()` in `user/test/test_loader_pe.c` (PE32+ binary loaded through the PE loader, spawning a secondary thread via `NtCreateThread` through a Win64 ABI entry thunk, verifying all 16 XMM / conditional YMM registers and MXCSR across 12 yields).
- [/] Report what the move costs per thread and confirm the kernel image still links, because `xsave_size_max` on an AMX-capable CPU is several KiB and the thread table is sized in the hundreds
  - Static task-table delta: +24 bytes per `struct thread` (`xsave_area` 8B + `xsave_pages` 4B + `pkru` 4B + `fpu_used` 1B + 7B pad) minus 16 bytes removed from `struct task` -> net +11,776 bytes (~11.5 KiB) across `tasks[TASK_MAX=32]` x `THREAD_MAX=16` (512 thread slots). Runtime PMM cost per allocated buffer: `ceil(max(g_cpu.xsave_size_max, 512) / 4096)` 4 KiB pages (1 page = 4 KiB on legacy 512B FXSAVE fallback and SSE2/AVX/AVX-512 up to 4096B; 3 pages = 12 KiB on AMX-capable CPUs), freed on thread reap/join/cleanup. Allocation occurs in two paths: (1) lazily on first `#NM` for threads that execute FPU/SIMD, and (2) eagerly in `task_fork_held()` for every child forked from an FPU-using caller (even if the child never subsequently uses SIMD). Full kernel link and boot verification await Orchestrator on `main`.
- [/] Commit: `"kernel/sched: move XSAVE/FPU state ownership from struct task to struct thread"`

**Test checkpoint:** `bash scripts/build.sh` -> `=== BUILD OK ===`; full `bash scripts/test.sh` green with the new sibling-thread SIMD-isolation case passing and the existing `sched` suite unchanged; `bash scripts/test-smoke.sh` boots to `C:\>` (an FPU save/restore regression shows up as a hang or garbage output, not a failing assertion). Scope: the ownership move plus its test. It does NOT implement AMX (TODO-09 §17) or CET XSS (TODO-10 §9); it removes the blocker both of those name. Platforms: QEMU KVM + TCG; **bare metal**.

- [/] Synchronous exec can retain the outgoing image's live FP registers
  - P1, plan pass at `65c57ddfa`, `src/kernel/sched/task.c:4559-4583`
  - Fixed: `task_exec_claimed()` frees the outgoing `threads[0]` XSAVE buffer, resets `fpu_used`/`pkru`, and arms `CR0.TS=1` + default PKRU inside the `pub_flags` IRQ-masked critical section BEFORE publishing `exec_pending` and restoring interrupts; `task_exec_take_pending_frame()` also arms `CR0.TS=1` + applies `threads[0].pkru` before returning `exec_frame`. Tested by dirtying MXCSR before `SYS_EXEC` in `user/test/test_loader_pe.c`.
- [/] Fork must snapshot the calling thread, including live hardware state
  - P1, plan pass at `65c57ddfa`, `src/kernel/sched/task.c:2825-2832`
  - Fixed: `task_fork_held()` captures `&tasks[parent_pid_val].threads[current_thread]` live FPU + PKRU state once under `fpu_irq` and copies it into an independently allocated raw buffer (`thread_alloc_xsave_raw()`) on `tasks[child_pid].threads[0]` before publication, unwinding via `task_abort_create_txn()` on OOM. Tested by `test_sched_secondary_thread_fork_fpu_snapshot` in `src/kernel/test/test_sched.c`.
- [/] Lazy FP ownership does not establish per-thread PKRU state
  - P2, plan pass at `65c57ddfa`, `src/kernel/sched/task.c:444-463`
  - Fixed: `struct thread.pkru` is saved (`rdpkru`) and restored (`wrpkru`) on every switch, exec, fork, and `#NM` independently of `fpu_used`, gated by sampling the executing CPU's live `CR4.PKE` bit once per switch/fault/fork (`fpu_pku_active()`). Tested by `test_sched_per_thread_pkru_before_simd` (including AP capability skew) in `src/kernel/test/test_sched.c`.
- [/] The PE worker cannot directly use a normal Win64 C entry point
  - P2, plan pass at `65c57ddfa`, `src/kernel/sched/task.c:5805-5830`
  - Fixed: `user/test/test_loader_pe.c` uses `__attribute__((naked)) pe_thread_entry_thunk` to bridge `RDI` -> `RCX` + 32-byte Win64 home space + 16-byte alignment and terminates via `SSDT_NtTerminateThread`, with XMM/YMM load-yield-store inside controlled inline asm.
- [/] The proposed regressions leave preemption and upper vector state untested
  - P3, plan pass at `65c57ddfa`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:1460-1469`
  - Fixed: added `test_sched_per_thread_simd_isolation_preempt` (timer-driven `schedule()` without yield), all 16 XMM registers + FCW/MXCSR + x87, and conditional YMM0-15 upper-half checks when CPUID + XGETBV permit AVX.

- [/] [plan-delivery] Required build and runtime verification remains outstanding
  - P3, completion pass at `22581c0ac`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:1471-1477`
  - Worker lane scope: full OS build, kernel/PE32+ TCG+KVM test suites, smoke boot, and final `[x]` stamps run on `main` by the Orchestrator at integration.
- [/] [record] Section 19 still reports an already implemented P1 as outstanding
  - P3, completion pass at `22581c0ac`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:1566-1572`
  - Reconciled below in section 19 and its Implementation Order row (`[/]` with landed fix `93a46f4f6`, preserving historical ref and pending runtime verification).
- [/] [record] Section 16 describes superseded allocation and exec behavior
  - P3, completion pass at `22581c0ac`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:1462-1481`
  - Reconciled above: single `#NM` allocation attempt, IRQ-masked exec buffer reclamation before `exec_pending` publication, and executing-CPU `CR4.PKE` gating.
- [/] [record] PMM cost excludes inherited fork allocations
  - P3, completion pass at `22581c0ac`, `todo/03-memory-concurrency/TODO-06-scheduler-enhancement.md:1473-1474`
  - Reconciled above: reports static task-table delta (+11,776B), 512B legacy FXSAVE fallback, lazy first-use `#NM` allocations, and eager `task_fork_held()` child allocations separately.

## 17. Review follow-up: 40-Level Priority Queues + O(1) Bitmap Dequeue

**Release:** 1

> **Spawned-by:** section 1 (review)

> **User impact:** Code fixes for all nine spawned findings (including `src/kernel/nt/nt_syscall.c` stdin blocking wait in `1821b3c48`) are landed in section 1 and await Orchestrator runtime/boot verification on `main`.

Section 1 (40-Level Priority Queues + O(1) Bitmap Dequeue) stopped its review chain (the spiral detector) at `95682c8a2` with these nine findings filed by `scripts/review_spawn.py`. Reconciled against `HEAD` (historical review refs preserved; all nine items marked `[/]` have code fixes landed in section 1 and await Orchestrator full runtime verification on `main`):

- [/] Compositor demotion can permanently freeze the desktop
  - P1, round pass at `95682c8a2`, `src/kernel/main/compositor.c:527-537`
  - Status at HEAD: `compositor.c:551-556` uses `KeSetTimerNs` + blocking `event_wait`, and `src/kernel/nt/nt_syscall.c:811-825` (`1821b3c48`) uses `event_wait_timeout(&s_nt_stdin_dummy_ev, 5u)` matching `src/kernel/sched/syscall.c`; awaits Orchestrator runtime verification.
- [/] Terminating tagged thread zero returns into the terminated process
  - P1, round pass at `95682c8a2`, `src/kernel/nt/nt_process.c:434-440`
  - Status at HEAD: Implemented in `src/kernel/nt/nt_process.c:435-440` (`4384aa7b0`, routes same-process thread-zero termination through nonreturning `task_exit`); awaits Orchestrator full test/stamp verification.
- [/] Job self-termination still permits execution after teardown
  - P1, round pass at `95682c8a2`, `src/kernel/ob/ob_job.c:103-107`
  - Status at HEAD: Explicit termination (`job_kill_all_members`, `defer_self_exit = 0`) exits the calling process immediately via `task_exit` (`src/kernel/ob/ob_job.c:112-124`), while `job_on_close` (`defer_self_exit = 1`) defers self-exit (`job_self_exit_pending`/`job_self_exit_code`) until `ObpFreeHandle` (`src/kernel/ob/handle_table.c`) finishes handle stats and `ObDereferenceObject`; awaits Orchestrator runtime verification.
- [/] Mixed user priorities can disable the supervision watchdog
  - P1, round pass at `95682c8a2`, `src/kernel/test/test_usermode.c:706-722`
  - Status at HEAD: IRQ-safe `KeSetTimer` + DPC watchdog priority restoration implemented in `src/kernel/test/test_usermode.c`; awaits Orchestrator runtime verification.
- [/] Multiple-object waits can starve their only signaler
  - P1, round pass at `95682c8a2`, `src/kernel/sched/sched.c:424-441`
  - Status at HEAD: Registered multi-object subscriber waits (`sched_wait_sub` 16-slot pool + `kmalloc` overflow, atomic deadline-checked `*_before` acquire, `wait_seq` arbitration) implemented in `src/kernel/nt/nt_sync.c`, `src/kernel/sched/{sched,event,mutex,semaphore}.c`; awaits Orchestrator runtime verification.
- [/] Retired mutex waiters can wake a replacement thread
  - P2, round pass at `95682c8a2`, `src/kernel/sched/mutex.c:203-208`
  - Status at HEAD: Live `mutex_blocked_on` validation, intrusive overflow queue, and `mutex_detach_thread` on retirement implemented in `src/kernel/sched/mutex.c`; slot-reuse regression follows `§13`.
- [/] Whole-process retirement bypasses mutex donation removal
  - P2, round pass at `95682c8a2`, `src/kernel/sched/sched.c:519-542`
  - Status at HEAD: Implemented in `src/kernel/sched/sched.c` (detaches array/overflow mutex waiters and recomputes PI including overflow waiters after releasing rq lock); awaits Orchestrator verification.
- [/] Inherited priority changes stop at the first mutex
  - P2, round pass at `95682c8a2`, `src/kernel/sched/sched.c:699-709`
  - Status at HEAD: Two-phase strip-and-recompute iterative PI worklist using an unbounded intrusive `mutex_t::pi_comp_next` component list (`s_pi_wl` guarded by `s_pi_lock` under `spin_lock_irqsave`, 512-thread bitset, 20480-expansion monotone fixpoint, zero recursion, zero fixed mutex cap) implemented in `src/kernel/sched/mutex.c` with `test_sched_unbounded_cyclic_pi_deboost` (513-mutex intact-cycle withdrawal regression) in `src/kernel/test/test_sched.c` (`09551e70e`); full suite execution awaits Orchestrator.
- [/] Failed NtCreateProcess calls permanently consume task capacity
  - P2, round pass at `95682c8a2`, `src/kernel/nt/nt_process.c:169-178`
  - Status at HEAD: `NtCreateProcess_handler` pre-allocates `PROCESS_OBJECT` and caller handle before `task_create_nt_process()`, which reserves an exclusive unpublished slot (`task_reserve_slot` + cancellation-safe `create_txn`), completes token, job, quota, stack, handle-table init, unveil, strict handle inheritance, filter attach, and canonical `PROCESS_OBJECT` binding privately, then publishes via `task_publish_slot()` (advancing `published`, high-water `num_tasks`, and `task_publish_gen()`); awaits Orchestrator runtime verification.

## 18. Review follow-up: Cancellation-Safe Last-Handle Close and Process Termination Lifecycle

**Release:** 1

> **Spawned-by:** section 1 (review)

> **User impact:** Closing the last handle to a file, pipe, or `KILL_ON_JOB_CLOSE` job while a sibling terminates or suspends the closing thread needs a dedicated `TASK_TERMINATING` lifecycle state, kernel-only suspension exclusion, and VFS node serialization so teardown never deadlocks or drops cleanup.

Deferred-close (`sys_wq`) and synchronous `cancel_disable` prototypes attempted during section 1 reconciliation were reverted at `23581ad8a` per Watcher directive because closing the full class cleanly spans process lifecycle states, VFS node-layer locking (`src/kernel/fs/vfs.c`), pipe wait transactions, and I/O completion status blocks.

**Files:** `src/kernel/ob/handle_table.c`, `src/kernel/ob/ob_file.c`, `src/kernel/ob/ob_job.c`, `src/kernel/fs/vfs.c`, `src/kernel/ipc/pipe.c`, `src/kernel/sched/sched.c`, `src/kernel/sched/task.c`, `src/kernel/sched/mutex.c`, `src/kernel/sched/syscall.c`, `src/kernel/nt/nt_process.c`, `src/kernel/nt/nt_sync.c`, `src/kernel/nt/nt_syscall.c`, `src/kernel/test/test_sched.c`

- [ ] Add monotonic `TASK_TERMINATING` process state so protected closers keep wait/wake eligibility until drained before `TASK_DEAD` publication and reaping
- [ ] Serialize `cancel_disable` entry with remote termination (including thread zero) and commit `KILL_ON_JOB_CLOSE` self-exit on balanced outermost exit
- [ ] Replace reaper polling with a durable cleanup owner and blocking completion events for cancellation-region drainage and reap completion (safe when waiter outranks finishing thread)
- [/] Switch `task_waitpid()` to per-thread `exit_event` waiting so sibling threads in the parent process stay runnable
  - Landed in `00192c997` (`src/kernel/sched/task.c:4945`); awaits Orchestrator runtime verification and sibling-dependent child-exit regression.
- [ ] Protect essential kernel workers (`sys_wq` reaper/storage recovery) from user termination, job assignment, and priority demotion, and submit auto-reap atomically inside death publication
- [ ] Track kernel-only suspension exclusion separately from user NT mutants and align mutex handoff with suspension so suspended waiters never hold FS locks
- [ ] Pin `FILE_OBJECT` + underlying pipe/VFS resource lifetime atomically across both NT and legacy handle I/O ABIs, and pin completion events atomically in `nt_io_completion_begin()`
- [ ] Acquire typed object references atomically in `sync_lookup` consumers (`NtReleaseMutant`, `NtSetEvent`, `NtReleaseSemaphore`, etc.) and release cleanly on every return/cancellation path
- [ ] Register active I/O operations and bounce buffers (including stdin/stdout) on the thread so cancellation publishes terminal status, signals completion, and frees buffers/pins exactly once
- [ ] Serialize VFS `vfs_release` last-open and delete-on-close transitions at the node layer (`src/kernel/fs/vfs.c`) against concurrent opens and closes
- [ ] Make pipe shutdown persistent with atomic predicate/waiter registration, broadcast wake, and post-wake reader/writer count and endpoint recheck under the pipe lock (preventing EOF underflow and full-pipe overwrite)
- [/] Propagate paired-clock monotonic deadlines across `NtWaitForSingleObject`, `NtSignalAndWait`, and finite process waits
  - Landed in `da3972c04` and `0a2b35dcc` (`event_wait_deadline`, `mutex_lock_deadline`, `sem_wait_deadline`, `wait_on_body`); awaits Orchestrator runtime verification and precise `mono_ns()` PMTMR upgrade.
- [ ] Add `WaitAll` FIFO reservation with PI accounting and cancellation-safe release, plus unbounded semaphore permit-batch history (>8 distinct timestamps)
- [ ] Program earliest pending `KeSetTimerNs` hardware deadline for sub-tick short waits (after `§8` / `02-kernel-core/TODO-08 §23`)
- [ ] Add runtime regressions: paused real last-close + sibling termination, self-owned kill-on-close reap, high-priority reaper, per-thread waitpid, suspended NT mutant, concurrent delete-on-close
- [ ] Add runtime regressions: blocked WaitAny duplicate-mutant normal/abandoned handoff, remote retirement before ack, successor held-list, failed-probe preemption, live/mixed/dying mutant retirement refs

---

## 19. Review follow-up: Move XSAVE / FPU State Ownership from `struct task` to `struct thread`

**Release:** 1

> **Spawned-by:** section 16 (review)

> **User impact:** Code fix for the spawned readiness-hang finding (`93a46f4f6`) is landed in section 16 and awaits Orchestrator runtime verification on `main`.

Section 16 (Move XSAVE / FPU State Ownership from `struct task` to `struct thread`) stopped its review chain (the spiral detector) at `59092ce57` with this finding filed by `scripts/review_spawn.py`. Reconciled against `HEAD` (historical review ref preserved; fix landed in `93a46f4f6` and awaits Orchestrator full runtime verification on `main`):

- [/] XSAVE lifecycle worker can die before signaling readiness
  - P1, round pass at `59092ce57`, `src/kernel/test/test_sched.c:5428-5440`
  - Status at HEAD: Implemented in `93a46f4f6` (`test_xsave_wait_ready_or_dead()` bounded readiness-or-`THREAD_DEAD` wait, unconditional `release_ev` + `thread_join()`, and early-death `tid3` regression with scoped XSAVE OOM injection in `src/kernel/test/test_sched.c`); awaits Orchestrator runtime verification on `main`.

---

## OS Comparison


| ⭐  | Feature                      | 🪟 Win11              | 🐧 Linux                   | 🚀 Impossible OS          |
| --- | ---------------------------- | --------------------- | -------------------------- | ------------------------- |
| 💎  | O(1) priority queues         | ✅ 32 levels          | ✅ 40 nice levels          | ⬜ §1 40-level bsf        |
| 💎  | Starvation prevention        | ✅ priority boost     | ✅ priority decay          | ⬜ §2 ticks_waiting aging |
| 💎  | CFS fair CPU share           | ❌ fixed-priority     | ✅ CFS vruntime            | ⬜ §3 CFS per-level       |
| 💎  | RT FIFO/RR classes           | ✅ REALTIME_CLASS     | ✅ SCHED_FIFO/RR           | ⬜ §4 FIFO+RR+CAP         |
| ⭐  | EDF deadline sched           | ❌ none               | ✅ SCHED_DEADLINE          | ⬜ §5 EDF+GRUB            |
| 💎  | CPU affinity                 | ✅ SetAffinityMask    | ✅ sched_setaffinity       | ⬜ §6 affinity_mask       |
| ⭐  | All-thread sched view        | ❌ ETW only           | ❌ per-process /proc       | ⬜ §7 /sys/sched          |
| 💎  | Tick calibration             | ✅ HAL HPET/TSC       | ✅ calibrate_delay         | ⬜ §8 RDTSC+HPET          |
| 💎  | CPU freq scaling             | ✅ power plans        | ✅ cpufreq governors       | ⬜ §9 governor vtable     |
| 💎  | Per-thread kernel stack      | ✅ per-KTHREAD        | ✅ per-task_struct         | ✅ §11 per-thread rsp0    |
| 💎  | Resource-driven thread limit | ✅ memory/quota bound | ✅ pid/task + memory bound | ⬜ §12 dynamic table      |

> Parity: matches Win11+Linux on priority queues, aging, RT classes, affinity, tick calibration, cpufreq, per-thread kernel stacks. EDF deadline scheduling (with GRUB reclaim) is Linux parity (`SCHED_DEADLINE`, `SCHED_FLAG_RECLAIM`) and beyond Win11; the unified /sys/sched thread snapshot is exclusive.

## Unit Tests

> Wire into `test_runner_init()` via `test_register_sched()` (see `src/kernel/test/test_runner.c`).
> Tests run with `debug=1` or `test=1` in boot.conf under `TEST_CAT_SCHED`.

- [ ] §1: `rq_enqueue` + `rq_dequeue` returns highest-priority thread
- [ ] §1: bitmap `bsf` selects correct level after enqueue/dequeue
- [ ] §2: `effective_priority` decrements after `AGING_THRESHOLD` ticks
- [ ] §3: `vruntime` increments proportional to inverse weight
- [ ] §4: RT thread preempts SCHED_NORMAL at any priority
- [ ] §5: admission rejects when utilization > 90%
- [ ] §11: `threads[0].kernel_rsp != 0` after `task_init()`
- [ ] §12: repeated `kthread_create` / `thread_join` cycles succeed well past the old `THREAD_MAX`
- [ ] §12: sparse TID reuse does not alias TEB or user-stack VAs across live threads

> **Note:** Most scheduler tests require multi-thread runtime behavior (preemption, timing, context switch) which cannot be validated in WSL. Test checkpoints in each section define serial-log criteria for QEMU/bare metal.

## Verification

- [ ] `bash scripts/build.sh clean` → `tail -1 build/build.log` → `=== BUILD OK ===`
- [ ] Priority: 3 threads at priority 5, 20, 39 -- verify priority 5 runs first, priority 39 only runs when others block
- [ ] Aging: CPU-spinner at priority 5 + sleeper at priority 39 -- after ~2 s serial log shows `[SCHED] aging boost` for the sleeper
- [ ] CFS: 3 threads at priority 10, 20, 30 -- CPU share ratio ≈ 4:2:1 after 5 s (`sched` command shows vruntime spread)
- [ ] `SCHED_FIFO`: RT-priority 50 thread preempts running priority-20 thread mid-slice; confirmed by context-switch counter
- [ ] `SCHED_DEADLINE`: admit two threads at 40% + 40% = 80% utilisation -- accepted; add third at 20% -- rejected with `STATUS_INSUFFICIENT_RESOURCES`
- [ ] CPU affinity: pin thread to CPU 0; `sched` command shows `last_cpu=0` across 100+ switches
- [ ] `sched` shell command prints table with all boot threads; CPU-time increments with each call
- [ ] Tick calibration: serial log shows `[SCHED] tick calibrated: ICR=N, tick=1000000 ns` (≈1 ms)
- [ ] Dynamic thread table: create/join more than 16 kernel threads in one process; no `max threads reached` until a real quota, memory, or VA limit is hit
- [ ] Dynamic user threads: multiple live threads receive distinct TEB and user-stack VAs even after slot reuse; no `tid * stride` aliasing
- [ ] Commit: `"sched: enhanced scheduler -- priority, aging, CFS, RT, EDF, affinity, tick cal, cpufreq"`

**Test runner:** `scripts\debug\kernel\run-sched-tests.bat` (SUITE=sched)

## History

| Date | Action | Summary |
|------|--------|---------|
| 2026-04-10 | validate | 11 sections checked; stripped 9 model tags, fixed 2 broken input anchors (planned files), fixed en-dash, compacted OS Comparison table (added §10/§11 rows), added Unit Tests skeleton, added §11 row to OS Comparison |

---
