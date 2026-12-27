---
schema_version: 1
id: advanced-allocator
domain: 03-memory-concurrency
status: active
title: "TODO-03 -- Advanced Kernel Allocator"
---

# TODO-03 -- Advanced Kernel Allocator

> **Goal:** Build the most self-defending kernel memory allocator in existence. Start with parity (growable heap, SLAB caches, vmalloc, NonPagedPool/PagedPool, tagged allocation, memory pressure, live stats) then go beyond both Windows and Linux with out-of-band metadata, type-isolated pools, probabilistic guard pages, production quarantine, per-page header encoding, zero-on-free, and lock-free SMP fast paths. Every allocation is tagged, every free is verified, every overflow is caught -- in production, not just in debug builds.
>
> When complete, Impossible OS has the only kernel allocator where:
> - Heap overflow cannot corrupt allocator metadata (out-of-band)
> - Type confusion after UAF has < 10% success rate (type isolation, inspired by Apple XNU kalloc_type)
> - Production systems detect UAF/overflow with < 1% overhead (probabilistic guard pages, inspired by GWP-ASan/KFENCE)
> - Every allocation carries a 4-byte tag verified on free (Windows parity + mismatch = panic)
> - Freed memory enters quarantine before reuse (catches UAF in production)

> [!IMPORTANT]
> **Memory rule:** `kmalloc` is only for structs <= 4 KB. `pmm_alloc_contiguous()` for buffers that can grow past 4 KB. Once the growable heap (section 1) is done that ceiling relaxes, but the `pmm_alloc_contiguous` rule for physically-contiguous DMA buffers still holds.

> [!CAUTION]
> **SMP critical:** The current heap has ZERO synchronization. Every section in this TODO must be SMP-safe from the start -- per-CPU freelists, spinlocks on shared state, atomic operations. No single-CPU assumptions. See CLAUDE.md "SMP From Day One" policy.

---

## Inputs

- `src/kernel/mm/heap.c` -- current 2 MiB fixed first-fit allocator (to be replaced)
- `include/kernel/mm/heap.h` -- kmalloc/kfree/krealloc API
- `src/kernel/mm/pmm.c` -- physical frame allocator (backing store)
- `include/kernel/mm/pmm.h` -- pmm_alloc_frame/pmm_alloc_contiguous API
- `src/kernel/mm/vmm.c` -- page table management
- `include/kernel/mm/vmm.h` -- vmm_map_page/vmm_unmap_page API
- -> XREF: `03-memory-concurrency/TODO-01-vmm-memory-protection.md §3` -- demand paging needed before vmalloc
- -> XREF: `03-memory-concurrency/TODO-04-pager-reclaim-working-set.md §3,§5` -- pressure callbacks and pageable-pool victim rules are consumed by the pager and reclaim policy
- -> XREF: `03-memory-concurrency/TODO-10-concurrency-diagnostics.md §3,§4` -- SLAB red zones, KASAN (COMPLEMENT: diagnostics layer on top of allocator)
- -> XREF: `02-kernel-core/TODO-01-kernel-init-sequencing.md` -- heap init timing; growable heap must not regress boot
- -> XREF: `02-kernel-core/TODO-07-irql-model-dpcs.md §1` -- IRQL enforcement for PagedPool vs NonPagedPool
- -> XREF: `02-kernel-core/TODO-14-registry-completion.md` -- `/sys/pooltags` registry integration
- -> XREF: `02-kernel-core/TODO-31-kernel-bulletproofing.md` -- 5-layer defense pattern for allocator invariants
- -> XREF: `05-storage-filesystems` domain -- `/sys/slab` VFS files require VFS ready

---

## Outcome

- `kmalloc`/`kfree` backed by a growable heap with SMP spinlock protection -- the fixed 2 MiB ceiling is gone.
- SLAB caches provide O(1) object allocation with lock-free per-CPU fast path (cmpxchg-based, no interrupt disable needed).
- `vmalloc(size)` maps scattered PMM frames into a contiguous virtual range.
- `kmalloc_tag(size, tag)` / `kfree_tag(ptr, tag)` mirror `ExAllocatePoolWithTag`; tag mismatch = panic.
- `kmalloc_nonpaged` / `kmalloc_paged` separate DMA-safe and swappable pools (Windows NonPagedPool/PagedPool contract).
- Three-level pressure notifications allow caches to shed memory before OOM.
- `/sys/slab` and `/sys/pooltags` VFS files surface live allocator state.
- **Out-of-band metadata** eliminates the entire class of overflow-to-header attacks.
- **Type-isolated pools** reduce UAF exploitation success rate to < 10% (Apple kalloc_type model).
- **Probabilistic guard pages** catch overflow/UAF in production with < 1% overhead (KFENCE/GWP-ASan model).
- **Production quarantine** delays freed memory reuse, catching UAF without debug-mode slowdown.
- **Per-page encoding keys** make header forgery require per-page info leak, not per-heap.
- **Zero-on-free** eliminates info leaks from stale data without hot-path cost.

---

## Implementation Order

| Star | Order | Deliverable                                                                                                                               | Depends On        | Status |
| ---- | :---: | ----------------------------------------------------------------------------------------------------------------------------------------- | ----------------- | :----: |
| 💎   |   1   | §1 Growable kernel heap + SMP spinlock                                                                                                    | PMM, VMM          |  [x]   |
| 💎   |   2   | §2 Memory pressure notifications                                                                                                          | PMM stats         |  [ ]   |
| 💎   |   3   | §3 vmalloc                                                                                                                                | §1, TODO-01 §3    |  [ ]   |
| 💎   |   4   | §4 SLAB allocator + lock-free per-CPU fast path                                                                                           | §1                |  [ ]   |
| 💎   |   5   | §5 SLAB shrinker                                                                                                                          | §4, §2            |  [ ]   |
| 💎   |   6   | §6 Tagged allocation API                                                                                                                  | §1                |  [ ]   |
| 💎   |   7   | §7 NonPagedPool / PagedPool                                                                                                               | §4, §3            |  [ ]   |
| ⭐   |   8   | §8 Out-of-band metadata                                                                                                                   | §4                |  [ ]   |
| ⭐   |   9   | §9 Type-isolated pools (kalloc_type model)                                                                                                | §4, §8            |  [ ]   |
| ⭐   |  10   | §10 Per-page header encoding keys                                                                                                         | §8                |  [ ]   |
| ⭐   |  11   | §11 Probabilistic guard pages (KFENCE model)                                                                                              | §4                |  [ ]   |
| ⭐   |  12   | §12 Production quarantine (delayed reuse)                                                                                                 | §4, §11           |  [ ]   |
| ⭐   |  13   | §13 Zero-on-free                                                                                                                          | §1                |  [ ]   |
| ⭐   |  14   | §14 Bulk alloc/free API                                                                                                                   | §4                |  [ ]   |
| 💎   |  15   | §15 `/sys/slab` + `/sys/pooltags` + shell commands                                                                                        | §4, §6, VFS ready |  [ ]   |
| 💎   |  16   | §16 Growable heap follow-up                                                                                                               | §1                |  [ ]   |
| 💎   |  17   | §17 Review follow-up: Growable Heap Follow-up: SMP Publisher Race, PMM Bound, Boot-Cap Regression -- 3 left when its review chain stopped | §16               |  [ ]   |
| 💎   |  18   | §18 Per-processor free-page caches                                                                                                        | §1                |  [ ]   |
| ⭐   |  19   | §19 Memory benchmark against Linux on the same machine                                                                                    | --                |  [ ]   |

> 💎 = parity (Windows + Linux both have equivalent). ⭐ = exclusive (neither OS does this in production, or Impossible OS does it better).

---

## 1. Growable Kernel Heap + SMP Spinlock

Replace the fixed 2 MiB first-fit allocator with a growable, SMP-safe heap. Starts at 256 KB; expands in 256 KB segments on demand up to 16 MiB. Protects all shared state with a spinlock.

**Files:** `src/kernel/mm/heap.c`, `include/kernel/mm/heap.h`

> [!IMPORTANT]
> The current heap has ZERO locking. On SMP, concurrent kmalloc from two CPUs corrupts the free list. The spinlock must be added FIRST, before any growth logic.

> [!NOTE]
> The irqsave heap spinlock + `block_header` `_Static_assert` shipped early as part of the kernel-heap-hardening work in `D02 T10 §11` (heap was lockless, an SMP-from-day-one gap). The growable-segment, PMM-lock, canary, and configurable-max items below are still open here.

- [x] Add `spinlock_t heap_lock` protecting `heap_start_block`, `total_heap_size`, `used_bytes` -- shipped as `s_heap_lock` in `D02 T10 §11`
- [x] Wrap `kmalloc`, `kfree`, `krealloc` with `spin_lock_irqsave` / `spin_unlock_irqrestore` -- shipped in `D02 T10 §11` (also `kmalloc_zeroed`/`kmalloc_tagged`/`kfree_tagged`/`heap_get_free`)
- [x] PMM bitmap SMP locking: one raw IRQ-off lock over the bitmap and used count in every entry point (2026-12-02; `test_pmm_lock_released_on_every_path`)
  - Allocation starts at a lowest-free hint and skips whole 64-frame words; a contiguous run is found and taken in one critical section with no provisional claims (`test_pmm_contiguous_across_words`); the free calls report the frames they released; `pmm_frame_is_free` locks.
  - -> XREF: `02-kernel-core/TODO-11` §25 (item: "[HIGH] PMM alloc is outside tls_lock"): its race fix waits on this lock.
- [x] Replace static 512-page BSS array with a linked list of heap segments (`struct heap_segment { uintptr_t base; uint64_t size; struct heap_segment *next; }`)
- [x] Initial segment: 256 KB from `pmm_alloc_contiguous(64)` at `heap_init()`
- [x] On `kmalloc` failure: if below max, `pmm_alloc_contiguous(64)` for new 256 KB segment; append to segment list; retry
- [x] Canary word at end of each segment (RDRAND-seeded); checked on kfree
- [x] Configurable max: read `HKLM\SYSTEM\Memory\HeapMaxMiB` (default 16)
- [x] `_Static_assert` on `sizeof(struct block_header)` to catch layout changes -- shipped in `D02 T10 §11` (pins size==48, %16==0, and the size/next/redzone_front offsets)
- [x] Commit: `"mm: growable SMP-safe kernel heap -- spinlock + dynamic 256 KB segments"`

**Test checkpoint:** Allocate objects until 256 KB exhausted -> `heap_get_grow_events()` rises and `heap_get_total()` passes 512 KiB. Run `kmalloc` from two CPUs simultaneously via IPI -> no corruption. QEMU WHPX/TCG/VBox.

**Regression risk:** Touches every kmalloc caller. If spinlock deadlocks in interrupt context -> triple fault. Use `irqsave` variant. Rollback: revert to fixed 2 MiB + no lock (known working).

- [x] Losing a growth race can return an unmapped guard frame to the PMM (resolved: growth segments install no guard frame, only the initial segment does (`heap.c` heap_init); rollback frees only the owned run)
- [x] Per-segment guards exhaust the shared kernel-stack guard table (resolved: one heap-end guard only; growth segments use the trailing canary)
- [x] Fixed-size segments regress legitimate single allocations (resolved: growth is request-sized in 256 KiB quanta (`heap_pages_for_need`))
- [x] The proposed registry hook always sees the default on normal boot (resolved: the registry publishes the cap from its own tree (`reg_publish_heap_policy_locked`))


- [x] Boot applies the configured heap cap after IXFS has already mounted (resolved: `heap_init` reads `heap_max_mib` from the kernel config before any growth)
- [x] Conservative growth estimate incorrectly predicts allocation refusal (resolved: fixtures size growth with the allocator's own `heap_pages_for_need` (`heap_test_growth_bytes_for`))

- [x] Registry tests reject valid heaps larger than 32 MiB (resolved: expected caps are floored at the committed total (`s_cap_for_mib`))

- [x] Growth rollback tests falsely reject supported large heaps (each case skips with its reason when the heap cannot provide its fixture; main, integration)
  - P2, plan pass at `e6a55e30c`, `src/kernel/test/test_heap.c:840-886`
  - Recommendation: Use a controlled heap fixture with guaranteed candidate capacity and a known free-block layout. Verify fixture preconditions separately from rollback assertions and exercise both large and constrained heap configurations.
- [x] The rollback fixture sizes its candidate as a whole segment (`heap_test_growth_bytes_for`), not the payload (round P2, main)
- [x] The registry publishes the heap cap from the HeapMaxMiB its tree holds under its own lock, on value set, delete and key rename, default when absent (`reg_publish_heap_policy_locked`; round P2, main)
- [x] A watcher hears of a cap change only after the heap enforces it (`test_heap_cap_follows_registry_binding`; round P2, main)
- [x] Back-redzone loads and stores are byte copies, defined at any request size (`heap_redzone_back_get`; round P3, main)
- [x] Rollback fixtures probe the PMM for their contiguous candidate runs and skip with the reason when it cannot supply them (`heap_pmm_can_supply`; round 2 P2)
- [x] Until a Memory key first exists the heap keeps its boot cap, so default population never installs an interim cap (round 2 P3)
- [x] The notify regression lowers the cap and has the watcher attempt growth past it, refused (round 2 P3)
- [x] A zero HeapMaxMiB does not outlive its key: publication is tracked by its own flag, not the raw value (round 3 P2)
- [x] The rollback fixtures count PMM refusals of growth candidates (`heap_test_candidate_refusals`) and skip only when one was refused; the cap-lowering fixture rounds its low cap down (rounds 4-5 P2)
- [x] The rollback fixtures reconcile their own candidates' frames (`heap_test_candidate_pages`), never the system-wide free count other allocators move (round 6 P2)
- [x] Free and realloc resolve a pointer's segment by binary search of a by-base index kept under the heap lock (`heap_find_segment_locked`); lock-free `heap_owns` keeps the list walk (performance P2)
- [x] Growth writes no log line on the allocation path (klog is synchronous); `heap_get_grow_events` counts every segment (performance P2; the deferred report moved to section 16)
- [x] Rollback credits the pages the PMM actually released, so a short release fails the reconciliation (round 7 P3)
- [x] The segment-index check walks the sorted index once under the lock; it skips only when no index exists and fails on a count mismatch (performance P3, round 8 P3)
- [x] Open review items moved to the follow-up -> XREF: section 16 (item: "Verify each carried plan-pass item against the shipped heap")

- [x] [plan-delivery] Segment-index regression bypasses the configured heap cap (fixed: grows only under the configured cap, asserts the total stays within it)
  - P2, completion pass at `019ba6693`, `src/kernel/test/test_heap.c:1153-1159`
  - Recommendation: Check the original cap before forcing growth. When headroom is insufficient, verify the existing index and explicitly skip the growth assertion, or use an isolated fixture. Assert that committed bytes never exceed the original cap after cleanup.

- [x] Growth-count regression silently accepts allocation failure (fixed: fails unless the PMM refused the candidate)
  - P3, reconciliation pass at `e2a9f9032`, `src/kernel/test/test_heap.c:1160-1169`
  - Recommendation: Explicitly skip a confirmed PMM refusal and fail an unexpected allocation failure. Retain the cap assertion and existing-index verification on both paths.
> **Test runner:** `bash scripts/test.sh SUITE=mm` (heap cases in `test_heap.c`); expected all pass, two documented skips when a fixture is absent.
> **Notes:**
> - Shipped: request-sized 256 KiB segments (`kmalloc_with_grow`, growth outside the lock at PASSIVE_LEVEL), shared small-bin + randomized Treap free indexes with segment-local O(1) neighbor coalescing, per-segment canaries, a by-base segment index for locked lookups, and 11+ registered heap test suites in `test_heap.c`.
> - Early boot configuration (`heap_max_mib` in `config.c`) sets the cap at `heap_init()`, and the registry propagates `HKLM\SYSTEM\Memory\HeapMaxMiB` live under its own lock (`reg_publish_heap_policy_locked`).
> - Growth writes no log line on the allocation path; `heap_get_grow_events()` counts segments and off-path reporting is owned by section 16.
> - Built by lane-13 (handoff 165a2bb552) and reviewed on main: plan, eleven rounds, three performance passes, completion and reconciliation.
> - Open review items, the PMM IRQ-off bound and the two-CPU publisher race included, are carried by section 16; WHPX/VBox boot-matrix verification remains pending.
> **Verified:** 2026-12-14 | commit `c1cab7271` | 35/35 items | build OK | SUITE=all 74152 + 17 user-mode passed, smoke matrix 50/50
> **Quality reviewed:** 2026-12-14 | Codex 18x (plan, round x11, performance x3, completion, reconciliation x2) | 0H+16M+7L fixed on main (rounds 8-10 resolved by removing the growth report), 38 open items from all passes carried by section 16 | scope: kernel-code-quality


---

## 2. Memory Pressure Notifications

**Release:** later

Poll PMM free-frame count at 1 Hz; broadcast pressure level to registered callbacks. Subsystems (glyph cache, disk buffer, SLAB shrinker) shed non-critical memory before OOM.

**Files:** `src/kernel/mm/pressure.c` (new), `include/kernel/mm/pressure.h` (new)

- [ ] Define levels: `MM_PRESSURE_NORMAL` (>= 64 MB free), `LOW` (< 64 MB), `HIGH` (< 16 MB), `CRITICAL` (< 4 MB)
- [ ] `mm_pressure_register(level, callback)` -- static callback table (max 32)
- [ ] Poll in scheduler tick (1 Hz): `pmm_get_free_frames()` -> compute level -> fire callbacks
- [ ] Hysteresis: 5 consecutive ticks below threshold to transition up; same to transition down
- [ ] Built-in: glyph cache eviction on `LOW`, disk buffer flush on `HIGH`, `slab_reap_all()` on `CRITICAL`
- [ ] Blocking allocation path (wait for reclaim instead of returning NULL) plus `quota_stall_task_stalled(QUOTA_STALL_MEM)` around the wait, which is the seam the PSI mem metric needs. -> XREF: `02-kernel-core/TODO-25 §12`
- [ ] Commit: `"mm: memory pressure notifications -- 4 levels, 1 Hz poll, shrinker callbacks"`

**Test checkpoint:** Artificially exhaust PMM -> serial shows `[MM] PRESSURE HIGH -- %u MiB free`. Restore frames -> returns to NORMAL after 5 ticks.

- [ ] A frame freed before waiter registration can be missed
  - P2, plan pass at `f6791fcce`, `src/kernel/mm/pmm.c:1420-1430`
  - Recommendation: Specify a publish-then-recheck protocol with ordered waiter registration, allocation retries after every wake, and one absolute deadline. Test a free between the initial allocation failure and waiter registration, including multiple waiters.
- [ ] Synchronous reclaim can exceed the allocation timeout
  - P2, plan pass at `f6791fcce`, `src/kernel/fs/fat32/fat32_ops.c:1534-1571`
  - Recommendation: Keep synchronous allocation reclaim limited to bounded, nonblocking shrinkers. Dispatch disk flush asynchronously and measure the allocation deadline from entry, including reclaim and retries.
- [ ] Memory stall reporting becomes valid without a production producer
  - P2, plan pass at `f6791fcce`, `src/kernel/quota/quota_stall.c:1066-1072`
  - Recommendation: Identify and migrate a real sleep-permitted allocation caller, expanding the lease if necessary. Keep the domain undeclared until the producer is wired and verify a real failed allocation followed by reclaim produces measurable stall time.
- [ ] Directional hysteresis can promote a level before its threshold qualifies
  - P2, plan pass at `f6791fcce`, `todo/03-memory-concurrency/TODO-03-advanced-allocator.md:175-179`
  - Recommendation: Track consecutive qualification per threshold in both directions and commit only qualified boundaries. Add mixed-severity escalation and recovery sequences with explicit expected levels.
- [ ] The planned glyph eviction test runs before the production cache exists
  - P3, plan pass at `f6791fcce`, `src/kernel/main/boot_desktop.c:412-575`
  - Recommendation: Provide an isolated PMM-backed LRU fixture and assert the exact released frame count, idempotent second eviction, and safe lookup across eviction.

> **Notes (worker lane-13):**
> - Implemented `include/kernel/mm/pressure.h` and `src/kernel/mm/pressure.c`: 4 levels (`NORMAL >= 64 MiB`, `LOW < 64 MiB`, `HIGH < 16 MiB`, `CRITICAL < 4 MiB`), per-threshold 5-tick consecutive hysteresis in both directions, static 32-slot callback table protected by irqsave spinlock, 1 Hz `kernel_timer_t` + `KDPC` sampler offloading transition logs (`[MM] PRESSURE <LEVEL> -- <N> MiB free`) and shrinker callbacks to `sys_wq` at `PASSIVE_LEVEL`.
> - Built-in shrinkers: SMP-safe `ttf_glyph_cache_evict()` (`src/kernel/gfx/gfx_text.c`, `include/font_mgr.h`) detaching and freeing the PMM-backed LRU glyph cache on `LOW`, mounted drive flush via `vfs_get_drive_root()` + `vfs_flush()` on `HIGH`, and `mm_pressure_register_slab_reaper()` hook on `CRITICAL` ready for section 5 (`slab_reap_all()`).
> - Blocking allocation path `pmm_alloc_frame_wait()` with publish-then-recheck SMP wakeup from `pmm_free_frame()` / `pmm_free_contiguous()`, single absolute deadline, bounded non-blocking direct reclaim + async disk flush, `QUOTA_STALL_MEM` instrumentation (`quota_stall_declare_instrumented` in `mm_pressure_init()` wired from `quota_pressure_init()`), and real `PASSIVE_LEVEL` production caller in `src/kernel/mm/mmap.c`.
> - Unit tests in `src/kernel/test/test_pressure.c` (6 suites registered in `src/kernel/test/test_runner.c` under `TEST_CAT_MM`), including an isolated PMM-backed LRU glyph fixture and publish-then-recheck race regression.

- [ ] Reversed workqueue return checks permanently suppress reclaim after queue exhaustion
  - P2, plan pass at `ec3cdf280`, `src/kernel/mm/pressure.c:156-196`
  - Recommendation: Check for zero on enqueue failure at both sites, retain the queued flag until worker execution, and retry pending transitions after admission failure. Exercise pool exhaustion and recovery in a regression test.
- [ ] Memory PSI reports valid measurements without a reachable production producer
  - P2, plan pass at `ec3cdf280`, `src/kernel/mm/pressure.c:509-511`
  - Recommendation: Migrate a demonstrably reachable sleep-permitted production allocation path before declaring the domain instrumented. Verify a positive stall-time delta after aggregation through that path.
- [ ] Runtime timer resolution changes invalidate five-second hysteresis
  - P2, plan pass at `ec3cdf280`, `src/kernel/mm/pressure.c:513-524`
  - Recommendation: Schedule qualification against monotonic elapsed time and rearm appropriately across heartbeat changes. Test both faster and slower timer resolution transitions.
- [ ] The shared auto-reset event collapses concurrent frame notifications
  - P3, plan pass at `ec3cdf280`, `src/kernel/mm/pressure.c:403-408`
  - Recommendation: Use a generation-aware timed wait or a counting wake mechanism and exercise multiple simultaneous waiters against one contiguous free.
- [ ] The allocation deadline excludes the initial allocation attempt
  - P3, plan pass at `ec3cdf280`, `src/kernel/mm/pressure.c:422-435`
  - Recommendation: Capture the absolute deadline at entry, check remaining budget before subsequent reclaim and retry work, and test elapsed time with a controlled delay in the initial attempt.

- [ ] Heartbeat slowdown leaves the outstanding timer armed for up to 31.25 seconds
  - P2, plan pass at `a64b0269e`, `src/kernel/mm/pressure.c:300-301`
  - Recommendation: Schedule against a monotonic deadline through a timer mechanism that responds to heartbeat changes, or rearm outstanding pressure timers when the rate changes. Test a real armed timer across a 2000 Hz to 64 Hz transition.
- [ ] Yield polling can starve the thread that would satisfy an allocation
  - P2, plan pass at `a64b0269e`, `src/kernel/mm/pressure.c:306-314`
  - Recommendation: Use a scheduler-backed timed wait with atomic generation rechecking and broadcast wakeup. Test actual concurrent waiters with a lower-priority freeing thread and verify allocation succeeds before the deadline.
- [ ] Queue saturation can still erase a qualified pressure transition
  - P2, plan pass at `a64b0269e`, `src/kernel/mm/pressure.c:431-441`
  - Recommendation: Preserve undelivered qualifying transitions across queue admission failures and worker delays. Add a regression that drives HIGH followed by NORMAL while dispatch is unavailable, then restores normal workqueue admission and verifies delivery.
- [ ] The PSI regression accepts zero measured stall time
  - P3, plan pass at `a64b0269e`, `src/kernel/test/test_pressure.c:540-557`
  - Recommendation: Inject allocation exhaustion through a real user_vm commit, allow a controlled stall followed by reclaim, aggregate the stall accounting, and assert a strictly positive memory stall delta.

- [ ] Heartbeat slowdown can double the allocation timeout
  - P2, plan pass at `9027b9e16`, `src/kernel/mm/pressure.c:368-370`
  - Recommendation: Give allocation waits a deadline-aware timer policy that accounts for the minimum supported heartbeat or rearms on resolution changes. Exercise a real blocked allocation across a 2000 Hz to 64 Hz transition and measure elapsed time.
- [ ] Sustained dispatch saturation permanently discards recovery notifications
  - P2, plan pass at `9027b9e16`, `src/kernel/mm/pressure.c:154-169`
  - Recommendation: Define an overflow policy that preserves outstanding severe reclaim obligations and guarantees delivery of the latest qualified state. Test more than 16 transitions during admission failure, then restore admission and verify the final observer state.
- [ ] PSI regression injects failure before reaching the blocking allocator
  - P2, plan pass at `9027b9e16`, `src/kernel/test/test_pressure.c:537-542`
  - Recommendation: Prepare the VM space and reserve the region without committing before enabling injection, then exercise user_vm_commit. Scope injection to the intended allocation and verify that the blocking path was entered.
- [ ] The low-priority helper can starve and outlive its stack context
  - P2, plan pass at `9027b9e16`, `src/kernel/test/test_pressure.c:532-560`
  - Recommendation: Use a freeing thread below the allocator but at least equal to the permanently runnable normal-priority worker. Establish explicit synchronization before injection and guarantee helper completion and thread_join before releasing its context or frame, including failure paths.
- [ ] Raised-IRQL regression cannot force the allocation failure it asserts
  - P2, plan pass at `9027b9e16`, `src/kernel/test/test_pressure.c:457-470`
  - Recommendation: Provide a test seam that can force the initial allocation miss at DISPATCH_LEVEL without changing production PMM behavior. Verify that reclaim and waiting are skipped, and release any unexpectedly successful allocation.

- [ ] Final timer rearm still overshoots the allocation deadline
  - P2, plan pass at `ede3c4cd5`, `src/kernel/mm/pressure.c:159-167`
  - Recommendation: Use a deadline-capable timer or avoid blocking for another full tick when the remaining budget is shorter than the maximum tick interval. Measure actual blocked allocation duration across the frequency change and final rearm.
- [ ] Quota test teardown permanently clears memory PSI instrumentation
  - P2, plan pass at `ede3c4cd5`, `src/kernel/mm/pressure.c:795-798`
  - Recommendation: Restore live producer declarations during quota fixture teardown and add a post-teardown assertion that a real memory stall becomes valid after aggregation.
- [ ] Overflow regression does not exercise preservation of a unique severe transition
  - P3, plan pass at `ede3c4cd5`, `src/kernel/test/test_pressure.c:312-344`
  - Recommendation: Fill the retained prefix with LOW and NORMAL transitions, place the only CRITICAL transition in the overflow tail, then recover to NORMAL. Assert that CRITICAL is delivered before the final NORMAL callback.

- [ ] Sub-tick deadline checks still depend on a tick-granularity clock
  - P2, plan pass at `91a2f5ec0`, `src/kernel/mm/pressure.c:444-453`
  - Recommendation: Use a precise deadline source where available and finish conservatively when the remaining budget is below the fallback clock resolution. Test elapsed allocation time across an actual heartbeat slowdown with the tick-only clock selected.
- [ ] Runnable sub-tick waiters can starve lower-priority reclaim
  - P2, plan pass at `91a2f5ec0`, `src/kernel/mm/pressure.c:448-453`
  - Recommendation: Keep the allocator blocked through the final interval using a deadline-capable wake mechanism. Add a regression where a NORMAL-priority helper becomes runnable only during the HIGH-priority allocator's final sub-tick interval and verify allocation succeeds.

- [ ] A mid-tick heartbeat change can still overshoot the allocation deadline
  - P2, plan pass at `8ec8f8839`, `src/kernel/mm/pressure.c:389-394`
  - Recommendation: Preserve elapsed partial-tick time when reprogramming the heartbeat, or provide a deadline wake mechanism independent of the restarted periodic countdown. Verify the blocked duration across a real mid-tick resolution change using an independent elapsed-time measurement.
- [ ] The timed-wait regression accepts the original deadline failure
  - P3, plan pass at `8ec8f8839`, `src/kernel/test/test_pressure.c:524-542`
  - Recommendation: Assert that the waiter actually enters THREAD_BLOCKED, exercise a real heartbeat slowdown during the wait, and measure elapsed time independently of the fallback clock with a tolerance that detects an extra tick.

- [ ] Pending LAPIC interrupt is charged at the new frequency
  - P2, plan pass at `7c2951725`, `src/kernel/drivers/lapic.c:1394-1407`
  - Recommendation: Make the reprogramming protocol account for an outstanding old-period interrupt exactly once at the old rate. Add a regression that forces expiration while interrupts are disabled across the rebase and measures elapsed time independently.
- [ ] PMTMR rate-change sweep still uses stale elapsed time
  - P2, plan pass at `7c2951725`, `src/kernel/mm/pressure.c:443-445`
  - Recommendation: Use a precise monotonic sample for allocation deadlines and rate-change sweeps whenever the selected source supports it. Exercise a near-period-end 64 Hz to 65 Hz change with PMTMR selected.
- [ ] Regression neither verifies the slowdown nor independently measures elapsed time
  - P3, plan pass at `7c2951725`, `src/kernel/test/test_pressure.c:552-589`
  - Recommendation: Require successful helper creation and observed 2000 Hz and 64 Hz rates, synchronize the helper with the specific blocked waiter, explicitly exercise the LAPIC fallback, and measure the interval using an independent calibrated counter. Report unsupported configurations explicitly.

- [ ] An old-rate LAPIC expiration can still escape the IRR checks
  - P2, plan pass at `7d3e11c13`, `src/kernel/drivers/lapic.c:1401-1419`
  - Recommendation: Quiesce the outgoing countdown and reconcile pending expiration before publishing the new epoch. Add a deterministic regression forcing expiration between the final IRR sample and timer replacement, with an independent elapsed-time reference.
- [ ] The slowdown regression can pass without a mid-wait transition
  - P3, plan pass at `7d3e11c13`, `src/kernel/test/test_pressure.c:563-612`
  - Recommendation: Require a successful 2000 Hz setup or explicitly report an unsupported configuration. Synchronize with the specific live waiter, verify successful release to 64 Hz before that waiter completes, and measure elapsed time using an independent calibrated counter while exercising the LAPIC fallback.

- [ ] Repeated rate changes can indefinitely postpone pressure notifications
  - P2, plan pass at `3fa3a573b`, `src/kernel/mm/pressure.c:434-447`
  - Recommendation: Service overdue pressure sampling independently of waiter presence during rate changes, with serialized poll scheduling. Add a regression that repeatedly changes the rate before expiration for more than five seconds of independently measured sustained pressure.
- [ ] The slowdown regression can still pass without exercising the required transition
  - P3, plan pass at `3fa3a573b`, `src/kernel/test/test_pressure.c:564-614`
  - Recommendation: Explicitly report unsupported setup, identify the target waiter by thread and registration generation, verify the release reaches TIMER_RES_DEFAULT and 64 Hz, and measure elapsed time with an independent calibrated counter while exercising the LAPIC fallback.

- [ ] Repeated rate changes can still starve pressure sampling across a PMTMR wrap
  - P2, plan pass at `6bfe4b27e`, `src/kernel/timer.c:399-405`
  - Recommendation: Bank the PMTMR epoch with mono_clock_pmtmr_sync() during successful heartbeat reprogramming, before the pressure callback reads time. Exercise repeated pre-expiration changes across multiple 24-bit wraps against an independent elapsed-time reference.
- [ ] The alternating-rate regression bypasses the mechanism that previously starved sampling
  - P3, plan pass at `6bfe4b27e`, `src/kernel/test/test_pressure.c:418-427`
  - Recommendation: Reset hysteresis independently, exercise the actual rate-change path with no waiters and changes faster than the heartbeat period, and verify NORMAL before the fifth qualifying sample and CRITICAL afterward using independently measured time.
- [ ] The slowdown regression still silently skips the required transition
  - P3, plan pass at `6bfe4b27e`, `src/kernel/test/test_pressure.c:583-636`
  - Recommendation: Explicitly report unsupported configurations, require successful setup on a capable BSP, verify the live heartbeat frequencies, and measure the blocked interval with an independent calibrated counter while exercising the LAPIC fallback.

- [ ] Repeated resolution changes can indefinitely starve reclaim and blocked allocators
  - P1, plan pass at `bc2dcf475`, `src/kernel/drivers/lapic.c:1403-1422`
  - Recommendation: Preserve the next scheduler interrupt deadline across reprogramming or provide an independent preemption source. Exercise repeated pre-expiration resolution changes from a running caller and verify that a separate worker executes callbacks and a blocked allocator returns within its budget.
- [ ] Pending LAPIC interrupts discard elapsed time after periodic reload
  - P2, plan pass at `bc2dcf475`, `src/kernel/drivers/lapic.c:1397-1412`
  - Recommendation: Reconcile the pending expiration and elapsed post-reload fraction together using a coherent countdown snapshot or independent elapsed-time source. Add a regression with an already-pending periodic interrupt and a partially elapsed reloaded countdown.
- [ ] Missing sys_wq leaves pressure notifications permanently undeliverable
  - P2, plan pass at `bc2dcf475`, `src/kernel/mm/pressure.c:236-245`
  - Recommendation: Provide a recoverable PASSIVE_LEVEL dispatch path when sys_wq creation fails, or make initialization retry worker creation and expose degraded readiness until dispatch is operational. Test boot-time worker absence separately from temporary queue saturation.
- [ ] Timer regressions still bypass the redesigned clock and scheduling paths
  - P3, plan pass at `bc2dcf475`, `src/kernel/test/test_pressure.c:418-446`
  - Recommendation: Drive real resolution changes across multiple 24-bit PMTMR wraps and the LAPIC fallback, measure elapsed time independently, and assert callback execution and allocator completion as well as hysteresis state.

- [ ] Missing workqueues still strand pressure notifications
  - P2, plan pass at `21e3c309e`, `src/kernel/mm/pressure.c:344-359`
  - Recommendation: Provide an independently scheduled PASSIVE_LEVEL recovery path that retries worker creation and drains pending transitions without requiring another allocation failure. Test recovery through the actual polling DPC.
- [ ] Degraded dispatch reintroduces synchronous disk I/O into timed allocation
  - P2, plan pass at `21e3c309e`, `src/kernel/mm/pressure.c:875-887`
  - Recommendation: Keep blocking notification callbacks off the timed allocation path even during degraded operation. Exercise a pending HIGH transition with both queues unavailable and a delayed disk flush.
- [ ] Lazy fallback creation can publish a queue whose worker already exited
  - P2, plan pass at `21e3c309e`, `src/kernel/mm/pressure.c:266-270`
  - Recommendation: Bind the worker to its queue before making it runnable, or use a startup handshake that prevents premature lookup. Force scheduling between task publication and creator return in a regression.
- [ ] Expiration between the first IRR read and CCR read still loses reload progress
  - P2, plan pass at `21e3c309e`, `src/kernel/drivers/lapic.c:1418-1438`
  - Recommendation: Use an independent elapsed-time reference or a snapshot protocol that distinguishes pre-expiration CCR from post-reload CCR. Add a deterministic regression covering expiration before CCR sampling with measurable reload progress.
- [ ] The independent timing regression becomes circular on the LAPIC fallback
  - P3, plan pass at `21e3c309e`, `src/kernel/test/test_pressure.c:48-56`
  - Recommendation: Exercise the LAPIC fallback with a separately qualified elapsed-time reference, or explicitly report independent timing coverage as unavailable. Verify the active source and require actual resolution transitions during the storm.

- [ ] A dead sys_wq worker still strands every pressure notification
  - P2, plan pass at `df0a127f2`, `src/kernel/mm/pressure.c:966-974`
  - Recommendation: Bind the primary worker to its queue before making it runnable, or require a positive worker startup acknowledgement before selecting sys_wq. Exercise preemption between task publication and creator return.
- [ ] The two-sample LAPIC snapshot still loses reload progress across firmware interruptions
  - P2, plan pass at `df0a127f2`, `src/kernel/drivers/lapic.c:1434-1445`
  - Recommendation: Use an independent elapsed-time reference where available to reconcile delayed snapshots, and explicitly handle the ambiguous fallback case. Add a deterministic snapshot regression with irr1 clear, irr2 set and a post-reload ccr2 below ccr1.
- [ ] The storm regression counts refused and unchanged requests as real transitions
  - P3, plan pass at `df0a127f2`, `src/kernel/test/test_pressure.c:475-497`
  - Recommendation: Require successful workqueue admission and verify both actual resolution and system_get_freq() after each set and release. Count complete observed 65-to-64 Hz cycles and explicitly report unsupported or overridden configurations.

- [ ] An SMI after CCR2 can double-count the outgoing period
  - P2, plan pass at `73d3d3fc5`, `src/kernel/drivers/lapic.c:1469-1489`
  - Recommendation: Reconcile elapsed time using ordered counter samples that account for observation uncertainty around CCR2 and quiescence. Add a deterministic regression for expiration between CCR2 and TSC1.
- [ ] Multiple periodic expirations collapse into one accounted tick
  - P2, plan pass at `73d3d3fc5`, `src/kernel/drivers/lapic.c:1393-1410`
  - Recommendation: Derive the elapsed whole periods and residual progress from a trustworthy independent delta. Bank missed periods as elapsed time separately from the single pending interrupt that will increment system_get_ticks(). Add a regression spanning at least two expirations.
- [ ] A transient worker creation failure disables pressure handling for the entire boot
  - P2, plan pass at `73d3d3fc5`, `src/kernel/mm/pressure.c:933-941`
  - Recommendation: Arrange a bounded PASSIVE_LEVEL retry through an existing initialization recovery path, with serialized initialization and readiness publication. Test a failed first creation followed by successful recovery and actual notification delivery.
- [ ] The storm regression can fail before exercising a rate-change cycle
  - P3, plan pass at `73d3d3fc5`, `src/kernel/test/test_pressure.c:469-509`
  - Recommendation: Establish the tick and time baselines after probing, synchronize callback admission with the measured interval, and require at least one complete observed cycle before evaluating callback progress.

- [ ] TSC conversion introduces an unavailable compiler runtime dependency
  - P1, plan pass at `b49c3c783`, `src/kernel/drivers/lapic.c:1504-1505`
  - Recommendation: Replace the division with an overflow-safe freestanding conversion using bounded 64-bit quotient and remainder arithmetic. Verify the generated object and complete kernel link.
- [ ] Pending shortened one-shots discard previously accumulated elapsed time
  - P2, plan pass at `b49c3c783`, `src/kernel/drivers/lapic.c:1409-1415`
  - Recommendation: Include the carried unfired duration when reconciling a pending shortened one-shot, or preserve a logical epoch anchor across rebases. Add a regression covering two consecutive rebases with a delayed one-shot expiration.
- [ ] Worker recovery runs only after the allocator has exhausted its frames
  - P2, plan pass at `b49c3c783`, `src/kernel/mm/pressure.c:875-890`
  - Recommendation: Schedule bounded initialization recovery from a kernel-owned PASSIVE_LEVEL context while frames are available, independently of allocation failure. Inject boot worker creation failure, restore availability and verify that polling, callbacks and blocking allocation recover without forcing another OOM.
- [ ] Recovery can attach the permanent pressure worker to a user process
  - P2, plan pass at `b49c3c783`, `src/kernel/mm/pressure.c:886-889`
  - Recommendation: Create the worker through a persistent kernel task or dispatch recovery to a kernel-owned executor. Test successful recovery from a user allocation followed by termination of that process and subsequent pressure dispatch.

- [ ] Delayed interrupt delivery loses elapsed time before the next rebase
  - P2, plan pass at `2d3c96a9b`, `src/kernel/drivers/lapic.c:1213-1217`
  - Recommendation: Preserve the hardware expiration phase across delayed ISR delivery. Reconcile the ISR timestamp with periodic countdown progress and missed periods. Add a regression covering delayed delivery followed by a rebase before the next expiration.
- [ ] Reconciliation trusts an unqualified or demoted TSC
  - P2, plan pass at `2d3c96a9b`, `src/kernel/drivers/lapic.c:1515-1536`
  - Recommendation: Use an independently qualified elapsed-time source that respects clock-source rejection and demotion. Fall back to the hardware countdown reconciliation when TSC qualification is absent. Test a nonzero boot frequency with an unqualified or demoted TSC.
- [ ] Failed kworker startup leaves pressure recovery dependent on another allocation failure
  - P2, plan pass at `2d3c96a9b`, `src/kernel/mm/pressure.c:968-978`
  - Recommendation: Provide a recovery trigger that survives unavailable kworker startup, or explicitly arrange retry when a usable PASSIVE_LEVEL executor becomes available. Report whether registration actually succeeded. Exercise simultaneous startup failures followed by resource recovery and verify notification delivery without another allocation failure.

- [ ] CCR fallback double-counts delayed ISR progress
  - P2, plan pass at `4ddb624e8`, `src/kernel/drivers/lapic.c:1559-1560`
  - Recommendation: For periodic CCR reconciliation without a pending interrupt, use the hardware progress as the complete elapsed count. Preserve additive carry for shortened one-shots and incremental TSC deltas. Test the combined delayed-ISR and unavailable-TSC case through the final deadline calculation.
- [ ] Recovery creates the permanent pressure worker inside the allocating process's job
  - P2, plan pass at `4ddb624e8`, `src/kernel/mm/pressure.c:311-315`
- [ ] Worker failure regression bypasses the injected failure
  - P3, plan pass at `4ddb624e8`, `src/kernel/test/test_pressure.c:598-604`
  - Recommendation: Exercise an isolated first-start failure with kworker unavailable, restore creation capacity, perform a successful PASSIVE_LEVEL allocation, and assert readiness and actual callback execution.

- [ ] Recovery regression can hang the kernel timer ISR
  - P1, plan pass at `c958be843`, `src/kernel/mm/pressure.c:1149-1166`
- [ ] Combined startup failure leaves user allocations unable to recover pressure monitoring
  - P2, plan pass at `c958be843`, `src/kernel/mm/pressure.c:305-313`
  - Recommendation: Provide a recovery route that creates a standalone system task without inheriting the requesting process's job, or dispatch retries through an independently available kernel-owned execution context. Test both workers initially unavailable, then recover through a user-context allocation with s_worker_started still zero.

- [ ] A full user job still prevents pressure recovery
  - P2, plan pass at `87170970a`, `src/kernel/mm/pressure.c:317-327`
  - Recommendation: Provide a scheduler-owned system-task creation path that skips user job inheritance before admission and publication. Exercise recovery from a job already at its active-process limit.
- [ ] Job termination can permanently strand the published pressure worker
  - P2, plan pass at `87170970a`, `src/kernel/mm/pressure.c:318-328`
  - Recommendation: Create the worker outside the requesting job from the outset, before it can enter the job's member array. Add a synchronized termination regression that verifies subsequent callback execution.
- [ ] Recovery regression restores the worker before exercising successful creation
  - P3, plan pass at `87170970a`, `src/kernel/mm/pressure.c:1148-1176`
  - Recommendation: Exercise isolated startup with both workers unavailable, retain s_worker_started at zero through the successful user-context allocation, and verify actual worker startup and callback delivery.


---

## 3. vmalloc -- Virtual Contiguous Allocator

**Release:** 1

Allocate virtually contiguous memory from scattered physical frames. For large kernel buffers that don't need DMA.

**Files:** `src/kernel/mm/vmalloc.c` (new), `include/kernel/mm/vmalloc.h` (new)

> [!IMPORTANT]
> vmalloc virtual range must not overlap identity map. Reserve `0xFFFF900000000000-0xFFFF980000000000` (32 TiB). Map with 4 KB pages; future: 2 MiB PMD mappings for large allocations.

- [ ] Define `VMALLOC_START` / `VMALLOC_END` constants
- [ ] Sorted interval list of live regions; protected by spinlock
- [ ] `vmalloc(size)` -- allocate individual PMM frames, find free virtual slot, map each with `vmm_map_page()`, return virtual base
- [ ] `vfree(ptr)` -- unmap all pages, free each PMM frame, remove from interval list
- [ ] NX bit on all vmalloc data pages
- [ ] Route exec image STAGING off the kmalloc heap once vmalloc exists, and retire the interim
      `EXEC_KMALLOC_STAGE_MAX` cap. Filed 2026-07-28 from TODO-21 §19's review.
      - **Three stagers read a whole executable into a `kmalloc` buffer** -- `SYS_EXEC` (`src/kernel/sched/syscall.c`), `shell_loader_func`, and `exec_loader_func` -- against a fixed 512-page / 2 MiB heap (`heap.c` `HEAP_INITIAL_PAGES`).
      - **An unprivileged exec of a 1-2 MiB file therefore holds most of the global heap** for the whole read-and-load and can starve concurrent kernel allocations, so those stagers are capped at `EXEC_KMALLOC_STAGE_MAX` (512 KiB, `include/kernel/exec.h`, derived as about a third of the boot-baseline free heap) purely to protect the arena.
      - **That cap is BELOW the format bound `EXEC_MAX_IMAGE_SIZE`** (16 MiB), so a raw image between the two is loadable only via a path that stages with `pmm_alloc_contiguous`.
      - **Shape**: switch the three stagers to `vmalloc`, raise them to the format bound, and add a heap-pressure / concurrent-exec regression.
      -> XREF: `02-kernel-core/TODO-21-process-model-extensions.md` §19 (item: "Caller staging-buffer release no longer races publication")
- [ ] Image decoding (`src/kernel/image.c`) and the accessibility tree's pool (`src/desktop/ui_access_tree.c`) take their large buffers from vmalloc, not from one run of frames
  - Both fail today on fragmented memory although enough frames are free; the pool asks for about 6 MB in one run
  - 2026-12-21: the boot matrix leg `map:tcg-96M` failed its wallpaper decode (3601 frames in one run) when the test kernel grew 14 frames; the second time this leg broke this way (Q85)
  - Last green matrix `80687e3db`, first red `27d025982` (both 2026-12-21; the registry recovery commits between them); done when `map:tcg-96M` passes again
  - 2026-12-22: it still fails, with 36 MiB free but no run of 3601 frames; the IXFS journal holds about 136 frames more from the mount on
  - 2026-12-26: it fails on every run, at `1c5786a78` too: `[FAIL] IMG: PMM alloc failed for 14745601 bytes (3601 frames)`, then `wallpaper: failed to decode`
  - Test: with free memory split so that no run of 1 MiB is left, a large wallpaper decodes and the accessibility tree starts, and both give every frame back
- [ ] Commit: `"mm: vmalloc -- virtual contiguous allocator, scattered PMM frames"`

**Test checkpoint:** `vmalloc(8 MiB)` succeeds; write pattern; read back; `vfree` -> PMM frames returned.

---

## 4. SLAB Allocator + Lock-Free Per-CPU Fast Path

**Release:** 1

Pre-sized object caches for high-frequency kernel types. Lock-free per-CPU freelist using `cmpxchg` (inspired by Linux SLUB's `cmpxchg_double` pattern). No interrupt disable needed on the fast path.

**Files:** `src/kernel/mm/slab.c` (new), `include/kernel/mm/slab.h` (new)

> [!TIP]
> **Better than Windows:** Windows LFH uses atomic bitmap ops (good) but activates only after 17 allocations of a size class. Our SLAB is always active for registered caches -- no warm-up delay.
>
> **Better than Linux:** Linux SLUB's `cmpxchg_double` requires `CMPXCHG16B` (128-bit atomic). We use a simpler `cmpxchg` on a single pointer + separate `tid` check, which works on all x86-64 CPUs.

- [ ] Define `struct slab_cache`: name, obj_size, align, slab page list, global free list (spinlock), per-CPU freelist array
- [ ] Per-CPU fast path: `struct slab_cpu { void *freelist; uint64_t tid; }` -- allocate via `cmpxchg(&cpu->freelist, old, next)` with tid ABA protection
- [ ] Slow path: per-CPU partial list -> per-node partial list (spinlock) -> allocate new slab page from PMM
- [ ] `slab_cache_create(name, obj_size, align)` -- register globally
- [ ] `slab_alloc(cache)` -- per-CPU fast path; fallback to slow path
- [ ] `slab_free(cache, ptr)` -- push to per-CPU freelist; if full, drain to global
- [ ] Size classes for `kmalloc`: 16, 32, 64, 96, 128, 192, 256, 512, 1024, 2048, 4096 (11 caches)
- [ ] Cache merging: if a new cache matches an existing cache's size+align+flags, share it
- [ ] Migrate `vfs_node_t`, `task_t`, `reg_key_t`, `reg_value_t` to dedicated SLAB caches
- [ ] Commit: `"mm: SLAB allocator with lock-free per-CPU fast path + kmalloc size classes"`

**Test checkpoint:** 10,000 `slab_alloc/slab_free` cycles from two CPUs via IPI -> no corruption, no lock contention on fast path. Serial shows per-cache stats.

---

## 5. SLAB Shrinker

**Release:** later

Release fully-empty slab pages back to PMM on memory pressure.

**Files:** `src/kernel/mm/slab.c`, `include/kernel/mm/slab.h`

- [ ] Track per-slab-page occupancy count; page is "empty" when count == 0
- [ ] `slab_cache_reap(cache)` -- walk slab pages; free empty ones to PMM
- [ ] Auto-register `MM_PRESSURE_HIGH` callback at `slab_cache_create` time
- [ ] `slab_reap_all()` on `MM_PRESSURE_CRITICAL`
- [ ] Commit: `"mm: SLAB shrinker -- release empty slab pages on memory pressure"`

**Test checkpoint:** Allocate 1000 objects; free all; trigger pressure HIGH -> empty slab pages released to PMM.

---

## 6. Tagged Allocation API

**Release:** later

Mirror `ExAllocatePoolWithTag` -- every allocation carries a 4-byte tag. Tag mismatch on free = immediate panic.

**Files:** `src/kernel/mm/heap.c`, `include/kernel/mm/heap.h`

- [ ] `kmalloc_tag(size, tag)` -- store tag in block header; return pointer
- [ ] `kfree_tag(ptr, tag)` -- verify tag matches; panic on mismatch with address + expected/actual tags
- [ ] Define canonical tags: `PTAG_VFS 'VFS '`, `PTAG_TASK 'TASK'`, `PTAG_NET 'NET '`, `PTAG_REG 'REG '`, `PTAG_OB 'OBJ '`, `PTAG_SEC 'SEC '`
- [ ] Pool tag tracking: per-tag count + total bytes (atomic counters)
- [ ] Accept an optional quota owner alongside the tag so a tagged allocation can be billed to a principal; the charge API and its cost budget already ship. -> XREF: `02-kernel-core/TODO-25 §5`
- [ ] Migrate lookaside backing to tagged pool: swap `backing_alloc`/`backing_free` in `ex_lookaside.c` to `kmalloc_tag`/`kfree_tag`, drop the interim local-IRQ mask once the pool is SMP+reentrancy-safe -> XREF: 02-kernel-core/TODO-06 §5
- [ ] Commit: `"mm: tagged allocation -- kmalloc_tag/kfree_tag + pool tag mismatch panic"`

**Test checkpoint:** `kfree_tag(ptr, wrong_tag)` -> kernel panics with tag-mismatch message. `/sys/pooltags` shows VFS and TASK tags after boot.

---

## 7. NonPagedPool / PagedPool

**Release:** later

Two pool classes matching the Windows NT contract. NonPagedPool: always resident, DMA-safe, any IRQL. PagedPool: swappable, PASSIVE_LEVEL only.

**Files:** `include/kernel/mm/pool.h` (new), `src/kernel/mm/pool.c` (new)

- [ ] `POOL_TYPE_NONPAGED` and `POOL_TYPE_PAGED` constants
- [ ] `kmalloc_nonpaged(size)` -> PMM-backed, always resident
- [ ] `kmalloc_paged(size)` -> vmalloc-backed, can be swapped
- [ ] `ExAllocatePool2(pool_type, size, tag)` Win32 wrapper
- [ ] IRQL assert: `kmalloc_paged` at above PASSIVE_LEVEL -> panic
- [ ] Charge paged/nonpaged pool allocations through a quota provider hook, and refuse an owner-less user-triggered allocation rather than billing System. -> XREF: `02-kernel-core/TODO-25 §5`
- [ ] Attribute pre-registry allocations to System: `kmalloc` is live from Phase 0 but the System block appears at Phase 3, so the hook needs a deferred replay. -> XREF: `02-kernel-core/TODO-25 §5`
- [ ] Cache-line-aligned pool allocation AND a 32-multiple counter-array offset for quota records: alignment alone leaves exactly half straddling (24-byte block prefix, 32-byte records). -> XREF: `02-kernel-core/TODO-25 §5`
- [ ] Commit: `"mm: NonPagedPool/PagedPool -- PMM-backed and vmalloc-backed pool classes"`

**Test checkpoint:** `kmalloc_nonpaged(4096)` succeeds at DISPATCH_LEVEL. `kmalloc_paged(4096)` at DISPATCH_LEVEL -> panic with IRQL message. A pool allocation billed to a quota owner charges that owner's paged/nonpaged usage and the free returns it; an owner-less user-triggered allocation is refused rather than billed to System.

---

## 8. Out-of-Band Metadata

**Release:** later

> [!TIP]
> **Neither Windows nor Linux does this.** Both store block headers immediately before user data (in-band). A heap overflow corrupts the next block's header, giving attackers control of the allocator. Out-of-band metadata stores headers in separate metadata pages -- overflow writes to user data only, never to allocator control structures.

Move SLAB and heap block headers to dedicated metadata pages, separate from user data pages.

**Files:** `src/kernel/mm/slab.c`, `src/kernel/mm/heap.c`

- [ ] For SLAB: store per-object metadata (allocated/free, tag, size class, cache pointer) in a separate metadata page per slab page. Each slab page has a companion metadata page.
- [ ] Metadata page contains: `struct slab_obj_meta { uint32_t tag; uint16_t flags; uint16_t cache_idx; }` array (one per object slot)
- [ ] User data pages contain ONLY user data -- no freelist pointers, no headers
- [ ] Free objects tracked via a bitmap in the metadata page (like Windows LFH), not an in-object freelist
- [ ] For heap (non-SLAB path): block headers stored in a separate header region at the start of each segment, indexed by offset
- [ ] `_Static_assert` on metadata struct sizes
- [ ] Commit: `"mm: out-of-band metadata -- separate metadata pages for SLAB and heap"`

**Test checkpoint:** Deliberately overflow a SLAB allocation by 16 bytes -> no metadata corruption; object freed successfully. Overflow into guard page -> #PF. Compare: with in-band metadata, same overflow would corrupt next block's header.

**Regression risk:** Changes fundamental allocation layout. All pointer arithmetic in slab_alloc/slab_free changes. Test thoroughly on all platforms before proceeding.

---

## 9. Type-Isolated Pools (kalloc_type Model)

**Release:** later

> [!TIP]
> **Inspired by Apple XNU kalloc_type.** Apple demonstrated that type isolation reduces UAF exploitation success rate from ~100% to ~8% by preventing cross-type reallocation. Windows has no type isolation at all. Linux has per-cache separation but allows cache merging, weakening isolation. Our implementation: strict type isolation with NO merging for security-critical types.

Assign security-critical kernel types to dedicated SLAB caches that are never merged. After UAF, the freed slot can only be reallocated by the SAME type -- cross-type confusion is architecturally impossible.

**Files:** `src/kernel/mm/slab.c`, `include/kernel/mm/slab.h`

- [ ] `slab_cache_create_isolated(name, obj_size, align, SLAB_FLAG_NO_MERGE)` -- create a cache that is NEVER merged with other caches
- [ ] Mandatory isolated caches for security-critical types: `ACCESS_TOKEN`, `SECURITY_DESCRIPTOR`, `HANDLE_TABLE_ENTRY`, `EPROCESS`, `ETHREAD`, `FILE_OBJECT`, `OB_HEADER`
- [ ] Type signature generation: at cache creation, record a 64-bit hash of the type name + size + alignment. Stored in cache metadata for diagnostics.
- [ ] Pointer-data layout tracking (future): separate caches for "contains pointers" vs "data only" types within the same size class
- [ ] Boot log: `[SLAB] isolated cache '%s': obj=%u B (no merge)`
- [ ] Commit: `"mm: type-isolated pools -- dedicated caches for security-critical types, no merge"`

**Test checkpoint:** Allocate `ACCESS_TOKEN` from isolated cache; free it; allocate `FILE_OBJECT` of same size -> different cache, different address range. Verify via `/sys/slab` that isolated caches show separate stats.

---

## 10. Per-Page Header Encoding Keys

**Release:** later

> [!TIP]
> **Better than Windows.** Windows XOR-encodes all block headers with a SINGLE per-heap key. One info leak anywhere in pool = all headers forgeable. Our approach: derive the encoding key from `page_address XOR boot_random_seed`. Each page has a unique key. An attacker must leak per-page info, not just a global secret.

Encode SLAB metadata entries with a key derived from the page address, preventing header forgery.

**Files:** `src/kernel/mm/slab.c`

- [ ] At boot: generate 64-bit `g_slab_random_seed` from RDRAND
- [ ] Encoding key for page at address `P`: `key = g_slab_random_seed ^ (P >> 12) ^ swab64(P)`
- [ ] Encode metadata on `slab_free`: `encoded = raw_meta ^ key`
- [ ] Decode + verify on `slab_alloc`: `raw_meta = encoded ^ key`; validate tag + flags; panic on corruption with page address + expected key
- [ ] Commit: `"mm: per-page encoding keys -- RDRAND seed + page-derived XOR for SLAB metadata"`

**Test checkpoint:** Corrupt a metadata entry directly -> panic with `[SLAB] metadata corruption at page 0x%x`. Valid alloc/free cycle -> no false positives.

---

## 11. Probabilistic Guard Pages (KFENCE Model)

**Release:** later

> [!TIP]
> **Better than both.** Linux KFENCE samples 255 objects into a fixed pool -- too small to catch rare bugs. Windows Special Pool uses 2 pages per allocation -- too expensive for production. Our approach: integrate guard pages WITHIN the SLAB allocator. 1-2% of slab page boundaries become guard pages (not-present PTE). Near-zero average overhead because most allocations are unaffected. On a system with millions of allocations, even 1% sampling catches bugs within hours.

Insert not-present guard pages at random slab page boundaries. Any out-of-bounds access that crosses a page boundary triggers an immediate #PF.

**Files:** `src/kernel/mm/slab.c`

- [ ] At slab page allocation: with probability 1/64 (configurable), allocate an extra guard page (not-present PTE) after the slab page
- [ ] Guard page insertion is random per-page (RDRAND bit) -- attacker cannot predict which pages are guarded
- [ ] Object alignment within guarded pages: right-align objects so overflow hits the guard page immediately
- [ ] On #PF in guard page: log `[SLAB] GUARD PAGE HIT at 0x%x -- probable overflow from cache '%s'` with allocation backtrace (from stack depot)
- [ ] Configurable: `HKLM\SYSTEM\Memory\GuardPageRate` (default 64 = 1/64 pages)
- [ ] Commit: `"mm: probabilistic guard pages -- 1/64 slab pages get guard page canary"`

**Test checkpoint:** Allocate 1000 objects of 64 bytes; write 65th byte on each; ~15 trigger #PF (1/64 rate). Zero overhead on the other 985. Verify on QEMU WHPX/TCG.

---

## 12. Production Quarantine (Delayed Reuse)

**Release:** later

> [!TIP]
> **Better than both.** Windows only has quarantine in Driver Verifier (debug mode, 5-10x slowdown). Linux only has quarantine in KASAN (3x slowdown). Our approach: a small FIFO quarantine (256 KB default) that is ALWAYS active. Freed objects sit in quarantine before reuse. If any code touches a quarantined object, it reads `0xDEADDEAD` poison bytes -- detectable. Cost: 256 KB memory + one pointer indirection on free.

Hold freed SLAB objects in a per-cache FIFO quarantine before returning them to the freelist. Catches use-after-free in production.

**Files:** `src/kernel/mm/slab.c`

- [ ] Per-cache quarantine: circular buffer of `QUARANTINE_DEPTH` freed object pointers (default 64 per cache)
- [ ] On `slab_free`: poison object bytes with `0xDEADDEAD` pattern; push to quarantine; if quarantine full, evict oldest entry to real freelist
- [ ] On eviction from quarantine: verify poison bytes still intact; if corrupted -> `[SLAB] USE-AFTER-FREE detected in cache '%s' at 0x%x` with backtrace
- [ ] Quarantine depth configurable: `HKLM\SYSTEM\Memory\QuarantineDepth` (default 64, 0 = disabled)
- [ ] Total quarantine overhead: ~256 KB across all caches (64 objects x 64 bytes avg x ~64 caches)
- [ ] Commit: `"mm: production quarantine -- FIFO delayed reuse with poison verification"`

**Test checkpoint:** Allocate object; free it; write to freed pointer -> quarantine poison detect on next eviction, logs UAF. Normal alloc/free cycle -> no false positives.

---

## 13. Zero-on-Free

**Release:** later

> [!TIP]
> **Better than Windows.** Microsoft is moving to zero-on-alloc (hot path cost -- every allocation pays). Linux has CONFIG_INIT_ON_FREE but it's opt-in. Our approach: zero freed memory at FREE time, not ALLOC time. The cost is amortized -- free typically happens at lower priority than alloc. For quarantined objects, zeroing happens at quarantine eviction (even lower priority). Info leaks from stale data are eliminated without slowing down the allocation fast path.

Zero freed memory to eliminate information leaks from stale data.

**Files:** `src/kernel/mm/slab.c`, `src/kernel/mm/heap.c`

- [ ] On `slab_free` (after quarantine eviction): `memset(obj, 0, cache->obj_size)` before returning to freelist
- [x] On `kfree` (heap path): zero the freed block data region. Shipped by `02-kernel-core/TODO-10` §32 (`heap_free_scrubbed()` in `src/kernel/mm/heap.c`), including `kfree_tagged` and `krealloc`.
- [ ] For large PMM allocations: zero pages at `pmm_free_frame` time (future: DMA engine offload)
- [ ] Skip zeroing if object will be immediately reused from per-CPU freelist (optimization: lazy zero flag)
- [ ] Commit: `"mm: zero-on-free -- eliminate info leaks from stale heap/SLAB data"`

**Test checkpoint:** Allocate 256 bytes; write `0xAA` pattern; free; reallocate same size -> all bytes are 0x00. No info leak.

---

## 14. Bulk Alloc/Free API

**Release:** later

Amortize per-object overhead across batches. Critical for networking (sk_buff-like structures) and VFS (inode batches).

**Files:** `src/kernel/mm/slab.c`, `include/kernel/mm/slab.h`

- [ ] `int slab_alloc_bulk(slab_cache_t *cache, uint32_t count, void **out)` -- allocate `count` objects into `out` array; return actual count allocated
- [ ] `void slab_free_bulk(slab_cache_t *cache, uint32_t count, void **ptrs)` -- free all objects in one call
- [ ] Bulk fast path: drain per-CPU freelist in a single locked region; refill from partial list once
- [ ] Commit: `"mm: bulk alloc/free API -- slab_alloc_bulk/slab_free_bulk for batched operations"`

**Test checkpoint:** `slab_alloc_bulk(cache, 64, ptrs)` returns 64; all pointers valid and distinct. `slab_free_bulk` frees all.

---

## 15. `/sys/slab` + `/sys/pooltags` + Shell Commands

**Release:** later

Surface live allocator state through VFS for diagnostics.

**Files:** `src/kernel/fs/sysfs_slab.c` (new), `src/shell/cmd_slab.c` (new)

- [ ] `/sys/slab` read callback: one line per cache: `name  obj_sz  active  total  slabpgs  wastepct  isolated  guarded`
- [ ] `slab` shell command: formatted table with totals row
- [ ] `/sys/pooltags`: one line per active tag: `tag  count  total_bytes`
- [ ] `pooltags` shell command: formatted output
- [ ] Include quarantine stats: `quarantine_depth  quarantine_uaf_detected`
- [ ] Commit: `"mm: /sys/slab and /sys/pooltags + shell commands + quarantine stats"`

**Test checkpoint:** `slab` command prints >= 3 caches. `pooltags` shows VFS and TASK tags. Quarantine column shows 0 UAF detected on clean run.

---

## 16. Growable Heap Follow-up: SMP Publisher Race, PMM Bound, Boot-Cap Regression

**Release:** 1

> **Spawned-by:** §1 (review)
> **User impact:** a machine with much memory still runs out of kernel heap at 16 MiB until someone raises the limit; the other items harden tests and bound worst-case IRQ-off time on large allocations, and make the boot-cap and two-CPU growth guarantees proven by a real boot rather than by unit fixtures.

Carries every open item the section 1 reviews found (worker plan passes, main's rounds and performance pass), so section 1 could stamp on its shipped behaviour.

**Files:** `include/kernel/mm/heap.h`, `include/kernel/mm/pmm.h`, `src/kernel/mm/heap.c`, `src/kernel/mm/pmm.c`, `src/kernel/registry.c`, `src/kernel/test/test_heap.c`, `src/kernel/test/test_pmm.c`, `scripts/test-heap-boot-cap.sh`

- [ ] Verify each carried plan-pass item against the shipped heap and close the ones it already satisfies, with evidence
- [ ] The default heap limit grows with the memory the machine has, between 16 and 256 MiB; today it is 16 MiB on every machine that sets none (`HEAP_DEFAULT_MAX_MIB_VALUE`). Test two memory sizes
- [ ] Report heap growth off the allocation path: a high-water mark under the heap lock, logged by a caller-owned `sys_wq` item that never loses, starves or reorders a milestone; test it with a controlled worker (rounds 8-10)
- [ ] Deliver a growth report posted before `sys_wq` exists once `boot_desktop.c` creates it
- [ ] Bind a work queue to its worker before the worker can run: `workqueue_create` publishes `worker_pid` after `task_create`, so an early-scheduled worker exits (`workqueue.c`, round 10 P2)
- [ ] The rollback fixtures assert `heap_get_grow_events()`: no event for a cap rejection, exactly one for a won race whose redundant candidate rolls back (round 11 P3)
- [ ] The rollback fixtures drop their preliminary PMM availability probes and classify availability from the real candidate attempt (performance 3 P3)
- [ ] Bound the PMM lock hold on a large contiguous take: the re-check and claim of the whole run run in one IRQ-off hold (`pmm.c`, Q88); claim in bounded pieces or a buddy order so the hold is O(1) in the run length.
  - The search has the same bound: after `PMM_SCAN_RESTARTS` release-churn retries the last search scans the rest of memory in one IRQ-off hold; keep run-availability metadata so an exact failure needs no whole-memory scan.
- [/] Close the timed-out-async-worker window: PMM bitmap race closed (2026-12-02) and bounded quiescence/exclusion shipped (`boot_storage.c:873-888`); remaining device quarantine/cancellation transferred -> XREF: `02-kernel-core/TODO-01 §13`
- [ ] The verification plan omits the required concurrent allocation checkpoint
  - P3, plan pass at `eef01cbb0`, `todo/03-memory-concurrency/TODO-03-advanced-allocator.md:118-120`
  - Recommendation: Add a synchronized two-CPU growth test near the cap, verify distinct allocations and heap_owns visibility, and reconcile PMM frame and guard counts after the losing candidate is discarded. Include the specified boot-platform checks.
- [ ] Boot still cannot apply a persisted nondefault heap cap
  - P2, plan pass at `c9e77e19c`, `src/kernel/main/boot_storage.c:1309-1311`
  - Recommendation: Provide a boot-time configuration source that restores the saved value before final cap publication. Verify a nondefault cap through an actual reboot.
- [ ] Forced growth and relocation still assume sufficient cap headroom
  - P3, plan pass at `c9e77e19c`, `src/kernel/test/test_heap.c:514-548`
  - Recommendation: Run the growth and relocation cases against controlled heap fixtures with sufficient reserved capacity, and separately verify expected refusal under constrained caps.
- [ ] Tight-rounding regression can pass without exercising growth
  - P3, plan pass at `c9e77e19c`, `src/kernel/test/test_heap.c:496-503`
  - Recommendation: Force an existing-block miss before the allocation and assert exactly one additional 512 KiB segment, with the temporary cap still enforced.
- [ ] The simulated grower does not exercise the required two-CPU checkpoint
  - P3, plan pass at `c9e77e19c`, `src/kernel/test/test_heap.c:716-733`
  - Recommendation: Retain the deterministic rollback hook and add a synchronized two-CPU test using passive-level workers coordinated through an IPI. Verify distinct live allocations, ownership visibility on both CPUs and frame reconciliation.
- [ ] Tight-rounding regression can still pass without testing rounding
  - P3, plan pass at `7d13e6858`, `src/kernel/test/test_heap.c:523-557`
  - Recommendation: Exercise the rounding boundary in a controlled fixture that guarantees a miss and exactly 512 KiB of headroom. Explicitly report an unavailable fixture as skipped and require an executed rounding case in the boot matrix.
- [ ] The IPI test cannot exercise competing segment publishers
  - P3, plan pass at `7d13e6858`, `src/kernel/test/test_heap.c:953-995`
  - Recommendation: Use the IPI to coordinate two PASSIVE_LEVEL workers, force both past candidate allocation before publication, and verify one published segment, distinct live allocations, cross-CPU ownership and exact PMM reconciliation. Treat barrier expiration as failure and drain both participants before returning.
- [ ] BSP consumes incomplete AP results after barrier expiry
  - P2, plan pass at `bfbc24fa8`, `src/kernel/test/test_heap.c:1073-1115`
  - Recommendation: Check and retain the BSP barrier outcome before inspecting pointers. On timeout, signal cancellation, release both barriers and drain the callback before returning. Handle unsuccessful KeRemoveQueueDpc cancellation through the same cleanup path.
- [ ] The SMP checkpoint cannot exercise competing segment publishers
  - P3, plan pass at `bfbc24fa8`, `src/kernel/test/test_heap.c:959-990`
  - Recommendation: Coordinate two PASSIVE_LEVEL workers through the IPI, synchronize them after candidate allocation, and verify publication count, distinct live allocations, cross-CPU ownership and PMM reconciliation.
- [ ] Boot-cap regression stops at argument parsing
  - P3, plan pass at `bfbc24fa8`, `src/kernel/test/test_heap.c:762-775`
  - Recommendation: Add a boot regression with a persisted nondefault cap and a checksummed IXFS volume requiring more than 16 MiB. Verify writable mounting and the same effective cap after registry initialization and reboot.
- [ ] AP free-barrier timeout races BSP pointer inspection
  - P2, plan pass at `744670ba4`, `src/kernel/test/test_heap.c:1094-1112`
  - Recommendation: On AP free-barrier expiry, record the timeout but retain the allocations and pointer array until the BSP explicitly releases free_go. Ensure every BSP exit releases that barrier and drains the callback. Add a regression that delays BSP inspection beyond the AP timeout.
- [ ] Timeout recovery remains untested
  - P3, plan pass at `00f8e9cfd`, `src/kernel/test/test_heap.c:1140-1143`
  - Recommendation: Add a deterministic timeout case with a reduced spin budget. Hold each BSP barrier until the corresponding timeout flag is observed, verify the AP has preserved the expected allocation state, then release and drain it. Check cleanup and canaries afterward.
- [ ] [plan-delivery] PMM contiguous allocation still has an unbounded IRQ-off hold
  - P3, completion pass at `95214e60c`, `todo/03-memory-concurrency/TODO-03-advanced-allocator.md:106-107`
  - Recommendation: Implement bounded claims and run-availability metadata, with regression coverage for large runs and release churn.
- [ ] [plan-delivery] Timed-out worker containment remains unresolved
  - P3, completion pass at `95214e60c`, `todo/03-memory-concurrency/TODO-03-advanced-allocator.md:108-109`
  - Recommendation: Close the remaining worker window through cooperative cancellation or driver quarantine, or explicitly transfer the outstanding obligation to its owning section with an accurate disposition.
- [ ] [plan-delivery] The SMP test cannot exercise competing growth publishers
  - P3, completion pass at `95214e60c`, `src/kernel/test/test_heap.c:976-999`
  - Recommendation: Coordinate two PASSIVE_LEVEL workers after both acquire candidate segments. Verify one publication, distinct live allocations, ownership on both CPUs and exact PMM reconciliation.
- [ ] [plan-delivery] Persisted boot-cap regression still stops at parsing
  - P3, completion pass at `95214e60c`, `src/kernel/test/test_heap.c:768-780`
  - Recommendation: Add a boot regression with a persisted nondefault cap and a checksummed IXFS volume requiring more than 16 MiB. Verify writable mounting and the effective cap after registry initialization and reboot.
- [ ] [plan-delivery] Timeout recovery has no deterministic regression
  - P3, completion pass at `95214e60c`, `src/kernel/test/test_heap.c:1140-1145`
  - Recommendation: Inject a reduced barrier budget, force each timeout independently, inspect retained allocation state, release and drain the AP, then verify cleanup and canaries.
- [ ] [record] The implementation note describes an earlier allocator and test count
  - P3, completion pass at `95214e60c`, `todo/03-memory-concurrency/TODO-03-advanced-allocator.md:138`
  - Recommendation: Update the implementation note to describe the shared allocation indexes, segment-local coalescing, eight registered tests, early boot configuration and live registry propagation. Keep unexecuted verification explicitly pending.
- [ ] The Treap regression isolates its extents and asserts the recovered addresses (round P3, `test_heap.c`)
- [ ] The growth matrix forces a contiguous-run failure through `pmm_alloc_fail_runs_set`, krealloc's moving case included (round P3)
- [ ] The SMP heap test logs nothing until both barriers release, and its timeout path is bounded (round P3, `test_heap.c`)
- [ ] The SMP checkpoint never races two segment publishers
  - P3, plan pass at `e6a55e30c`, `src/kernel/test/test_heap.c:965-1018`
  - Recommendation: Coordinate two PASSIVE_LEVEL workers after both obtain candidate runs. Keep both allocations live, verify cross-CPU ownership and distinct payloads, and reconcile published segments and returned PMM frames.
- [ ] The planned IRQ-off PMM bound remains unimplemented
  - P3, plan pass at `e6a55e30c`, `src/kernel/mm/pmm.c:1146-1174`
  - Recommendation: Complete the planned bounded claim and run-availability design. Verify maximum IRQ-off work under large requests, fragmentation and concurrent frame release on supported hardware.
- [ ] Boot-cap verification stops before the real boot path
  - P3, plan pass at `e6a55e30c`, `src/kernel/test/test_heap.c:768-780`
  - Recommendation: Boot with a persisted nondefault cmdline cap and a checksummed IXFS volume requiring more than 16 MiB. Verify writable mounting, the effective cap after registry initialization and the same outcome after reboot.
- [ ] Large allocations find and remove their Treap node in one walk, keeping the parent link from the best-fit search (performance P3, `heap.c` kmalloc_locked)
- [ ] Heap-policy publication reuses the resolved key and value on a direct write, and panic-only writes skip the Memory scan (performance P3, `registry.c`)
- [ ] Free scrubbing stores a word at a time with byte edges, still non-elidable and SIMD-free (performance P3, `heap_secure_zero`)
- [ ] Shrinking a large block with krealloc returns the discarded tail to the allocator, with a capped-heap shrink-and-reuse regression (performance P3)
- [ ] The rollback cases get their candidate refusal from an injected test hook in `kmalloc_with_grow`, not from counters, so each case is deterministic (watcher, 2026-12-14)
- [ ] Commit: `"mm/heap: growable heap follow-up -- publisher race, PMM bound, boot-cap regression"`

**Test checkpoint:** SUITE=mm passes with the two-CPU publisher test racing both candidates, the injected-refusal rollback cases running without skips, and the boot-cap regression booting a persisted nondefault cap.

- [ ] An unrelated PMM refusal can mask the growth-count regression
  - P3, reconciliation pass at `c1cab7271`, `src/kernel/test/test_heap.c:1161-1167`
  - Recommendation: Record the refusal outcome for the specific test allocation using a caller-scoped test hook or result. Exercise an unrelated concurrent refusal and verify that it cannot excuse the tested allocation's failure.
- [x] The quality stamp understates the findings carried into section 16 (fixed: the stamp counts all 38 open items in section 16)
  - P3, reconciliation pass at `c1cab7271`, `todo/03-memory-concurrency/TODO-03-advanced-allocator.md:164`
  - Recommendation: Reconcile the fixed and filed totals against all 17 review outputs, distinguishing findings resolved by removal from outstanding findings. Label any count limited to the newest repair explicitly.

- [ ] Piecewise PMM claims reintroduce false exhaustion
  - P2, plan pass at `3ca62ba7a`, `src/kernel/mm/pmm.c:1096-1103`
  - Recommendation: Specify one atomic ownership decision using authoritative range metadata, with bounded bitmap maintenance. Preserve the no-provisional-ownership guarantee and test competing allocations during a contested large take.
- [ ] Per-chunk summaries cannot independently establish coherent exhaustion
  - P2, plan pass at `3ca62ba7a`, `src/kernel/mm/pmm.c:1185-1204`
  - Recommendation: Define a coherent hierarchical range query with cross-chunk prefix and suffix composition, clipped interval handling and bounded progress under release churn. Preserve test_pmm.c:645-702 and measure maximum work per IRQ-off hold.
- [ ] Growth reporting lacks a single-item ownership and delivery protocol
  - P2, plan pass at `3ca62ba7a`, `src/kernel/sched/workqueue.c:228-247`
  - Recommendation: Specify an atomic pending/running handoff under the heap lock, publish queue readiness through the same synchronization, enqueue and log after unlocking, and track delivered milestones separately. Test concurrent flush, growth during callback completion and unrelated queued work.
- [ ] Shrink must scrub before free-index publication and account for the split
  - P3, plan pass at `3ca62ba7a`, `src/kernel/mm/heap.c:794-810`
  - Recommendation: Keep the original extent exclusively owned throughout scrubbing. Revalidate under the lock, create an unpublished tail, adjust used_bytes by the original-to-retained size difference, coalesce and insert exactly once. Verify accounting, redzones and adjacent-free reuse.
- [ ] The two-publisher fixture needs explicit allocation geometry and independent hooks
  - P3, plan pass at `3ca62ba7a`, `src/kernel/test/test_heap.c:1066-1075`
  - Recommendation: Choose two requests that both miss the controlled existing extents yet fit together in one new segment. Arm separate task-bound rendezvous after candidate acquisition, verify distinct CPUs and PASSIVE_LEVEL, and reconcile both candidate runs and unchanged guard counts.
- [ ] Reduced spin budgets leave unbounded recovery waits
  - P3, plan pass at `3ca62ba7a`, `src/kernel/test/test_heap.c:1379-1385`
  - Recommendation: Specify bounded cancellation and completion handling for every exit, including failed DPC removal. Retain callback storage until completion and define a terminal test failure path if draining cannot finish safely. Defer assertions and logging until both barriers release.
- [ ] The required persisted-cap boot regression is treated as optional
  - P3, plan pass at `3ca62ba7a`, `todo/03-memory-concurrency/TODO-03-advanced-allocator.md:755-757`
  - Recommendation: Include the boot harness and persisted volume fixture in the implementation scope. Require both boots to verify writable mounting and matching runtime and registry caps. Record WHPX, TCG and VBox results or explicitly retain missing platform evidence as pending.
- [ ] The proposed async-worker transfer points to an accepting section instead of the driver owner
  - P3, plan pass at `3ca62ba7a`, `src/kernel/main/boot_storage.c:873-888`
  - Recommendation: Record the bitmap race as closed, cite the existing fallback and exclusion evidence, and transfer remaining cancellation or device quarantine explicitly to TODO-01 §13. Keep driver changes outside the allocator lease unless separately authorized.

> **Notes (lane-13 implementation):**
> - PMM hierarchical run-summary segment tree (256 leaves, `pmm_run_find_in_tree`, `pmm_run_claim_bounded` with O(log C) boundary ancestor merge, and O(log C) `pmm_alloc_frame` leaf lookup in `pmm.c`) bounds coherent contiguous searches and exhaustion proofs per IRQ-off hold with zero provisional ownership and zero whole-memory scans (`test_pmm_coherent_tree_bound_and_churn`, including exact 39-step trailing differential and 4096-frame max-geometry fixture).
> - Off-path heap growth reporting (`heap.c`: single-item `s_prod_grow_rep.item` ownership protocol under `s_heap_lock`, `heap_flush_growth_report()`, `test_heap_deferred_growth_report`; `boot_desktop.c`: release-stores `sys_wq` and calls `heap_flush_growth_report()` immediately on creation) delivers milestones without blocking allocation or corrupting `sys_wq`.
> - Allocator and registry optimizations: single-walk `heap_treap_take_best_fit`, word-at-a-time non-elidable scalar `heap_secure_zero`, `krealloc` shrink-in-place with scrub-before-publish and exact `used_bytes` accounting (`test_heap_krealloc_shrink_and_reuse`), and direct-write / panic-only `registry.c` policy fast paths.
> - Deterministic regressions: caller-scoped candidate refusal tracking, thread-scoped `pmm_alloc_fail_runs_set()` matrix including moving `krealloc`, `heap_get_grow_events()` rollback assertions, isolated Treap arena address recovery, two-PASSIVE_LEVEL-thread competing publishers (`test_heap_two_passive_publishers_race`) with shared `heap_test_cancel_and_reap()` termination guard, bounded SMP IPI timeout-recovery regression, and two-boot `scripts/test-heap-boot-cap.sh` with bounded SIGKILL QEMU teardown.
> - Already verified on `main`: `workqueue_create` suspended startup + release-store (`workqueue.c:159-172`) and Phase 0 `heap_max_mib` boot cap (`config.c:60,620`, `heap.c:heap_init()` early configuration and `heap.c:heap_apply_registry_config()` post-registry application called from `boot_storage.c:1311`). Timed-out async-worker hardware quarantine explicitly transferred to `02-kernel-core/TODO-01 §13`. Two-CPU PASSIVE_LEVEL publisher execution awaits AP scheduler dispatch support (`sched.c:235-240`); WHPX/TCG/VBox and full `scripts/test.sh` / `scripts/test-heap-boot-cap.sh` runs await `main` integration.

- [ ] [plan-delivery] Exhausted cancellation budgets abandon worker teardown
  - P2, completion pass at `ee7fe9f59`, `src/kernel/test/test_heap.c:2346-2379`
  - Recommendation: Use a shared cancellation and reaping path for both helpers. Retain ownership until confirmed teardown and terminate the test run if bounded recovery cannot establish quiescence.
- [ ] [plan-delivery] The competing publishers never execute on distinct CPUs
  - P3, completion pass at `ee7fe9f59`, `src/kernel/test/test_heap.c:2315-2332`
  - Recommendation: Dispatch a PASSIVE_LEVEL participant on an actual AP using an AP execution mechanism, synchronize after candidate acquisition, assert distinct CPU identities and reconcile guard counts alongside candidate pages.
- [ ] [plan-delivery] Both boot checks can pass without the required cap and IXFS evidence
  - P3, completion pass at `ee7fe9f59`, `scripts/test-heap-boot-cap.sh:140-175`
  - Recommendation: Provide or validate the required checksummed volume fixture. Emit and require a pre-mutation guest checkpoint on both boots that verifies writable mounting, actual checksum-memory requirements, heap_get_max() and the original HeapMaxMiB registry value against the requested cap.
- [ ] [plan-delivery] Rollback fixtures still skip real PMM refusals
  - P3, completion pass at `ee7fe9f59`, `src/kernel/test/test_heap.c:1015-1026`
  - Recommendation: Provide caller-scoped deterministic candidate outcomes for both rollback cases and assert their refusal and rollback behavior without availability-dependent skips.
- [ ] [record] The completion record retains superseded implementation references and findings
  - P3, completion pass at `ee7fe9f59`, `todo/03-memory-concurrency/TODO-03-advanced-allocator.md:799-822`
  - Recommendation: Reconcile the notes and section 17 dispositions against the candidate, reference s_prod_grow_rep.item and the current boot-cap implementation, and retain outstanding teardown and runtime evidence explicitly.

- [ ] Exhausted AP drain budgets allow subsequent suites to run with outstanding heap work
  - P2, reconciliation pass at `9e0718cc8`, `src/kernel/test/test_heap.c:1632-1644`
  - Recommendation: Apply terminal failure handling to all three unsuccessful AP drainage paths after bounded cancellation. Permit subsequent suites only after confirmed callback completion or successful queue removal.
- [ ] Competing publishers still execute exclusively on CPU 0
  - P3, reconciliation pass at `9e0718cc8`, `src/kernel/test/test_heap.c:2333-2349`
  - Recommendation: Provide PASSIVE_LEVEL execution on a distinct AP, assert both CPU identities at the candidate rendezvous and reconcile guard counts alongside candidate pages.
- [ ] Both boot iterations can pass without proving the persisted cap or required IXFS geometry
  - P3, reconciliation pass at `9e0718cc8`, `scripts/test-heap-boot-cap.sh:140-175`
  - Recommendation: Validate a checksummed volume requiring more than 16 MiB and require a pre-mutation guest checkpoint reporting writable mount status, checksum memory demand, registry value and effective heap maximum on each boot.
- [ ] Both rollback cases still depend on ambient PMM availability
  - P3, reconciliation pass at `9e0718cc8`, `src/kernel/test/test_heap.c:1016-1026`
  - Recommendation: Inject deterministic caller-scoped candidate outcomes into both rollback fixtures and verify rollback, accounting and refusal behavior without availability-dependent skips.
- [ ] Revised boot-cap implementation reference names a nonexistent function
  - P3, reconciliation pass at `9e0718cc8`, `todo/03-memory-concurrency/TODO-03-advanced-allocator.md:804`
  - Recommendation: Reference heap_init() and heap_apply_registry_config(), including the boot_storage.c call site, and distinguish early configuration from post-registry application.

## 17. Review follow-up: Growable Heap Follow-up: SMP Publisher Race, PMM Bound, Boot-Cap Regression

**Release:** 1

> **Spawned-by:** section 16 (review)

> **User impact:** Shared PMM fixture metadata causes deterministic false exhaustion, and the other findings below, stay in the shipped code until this section lands.

Section 16 (Growable Heap Follow-up: SMP Publisher Race, PMM Bound, Boot-Cap Regression) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; all three items below were subsequently fixed on `lane/lane-13` (`9b97f2a82` serialized PMM run-tree fixture init, `2d2f12e3b` wired `boot_desktop.c` `sys_wq` release-store + `heap_flush_growth_report()`, and the reconciliation repair added shared `heap_test_cancel_and_reap()` with `panic_screen()` termination on undrained kthreads; final `[x]` stamps await Orchestrator integration).

- [ ] Shared PMM fixture metadata causes deterministic false exhaustion
  - P2, round pass at `ea7110283`, `src/kernel/test/test_pmm.c:998-1015`
  - Recommendation: Give each simultaneously live fixture independent run-tree storage, or complete the aligned measurement before initializing sp_odd. Retain the exact 39-step differential assertion.
- [ ] Publisher timeout transfers allocations but abandons thread teardown
  - P2, round pass at `ea7110283`, `src/kernel/test/test_heap.c:2346-2374`
  - Recommendation: Retain the worker identifier through cancellation and confirmed reaping. If bounded cancellation cannot establish quiescence, terminate the test run before permitting subsequent suites to execute.
- [ ] Early production growth reports remain pending after queue creation
  - P2, round pass at `ea7110283`, `src/kernel/main/boot_desktop.c:170-177`
  - Recommendation: Have the owning main lane publish sys_wq with release semantics and flush the production reporter immediately after successful creation. Verify delivery without additional growth.
- [x] The timed-wait test tells a late wake from a host that gave the guest no time
  - `test_pressure_blocking_alloc_and_psi` (`src/kernel/test/test_pressure.c`): both 48 ms bounds on the 40 ms wait fail when the host is busy and pass when it is not.
  - Seen in CI parity on 24, 25 and 26 December. On the 26th it failed one gate run and refused two of four tries of one push, at load 8 to 15, with a kernel that was green on GitHub.
  - Done when the time the guest did not run is measured and left out, a wake one 64 Hz tick late still fails, and the idle CPU is still idle during the wait.
  - Done 2026-12-26: the wait is judged by the time its delivered ticks stand for. A deadline one 64 Hz period late fails on TCG and KVM; the suite passes at load 20 and with the guest at nice 19.
  - Changed 2026-12-27: that measure failed once more under load at 100 Hz, where the wait reads the HPET and the test counted ticks. The test now reads what the kernel decides: the deadline, the ticks it arms (never past the deadline at 64 Hz) and when the sweep wakes a waiter. It no longer measures how long the wait took.
  - Limit: ticks the kernel itself holds back (interrupts off for long) look the same from inside the guest and are not judged here. A timer that runs slow is: `irq_timer: LAPIC rate holds` compares it with the PM timer.

---

## 18. Per-Processor Free-Page Caches

**Release:** 1

> **Spawned-by:** root

> **User impact:** every processor takes one lock for every free page, so programs that use memory at the same time wait for each other.

Each processor keeps a small stock of single free frames and goes to the shared frame bitmap only to refill or drain it, many frames at a time. Linux has per-CPU page lists; today every allocation takes the one PMM lock (`pmm_lock()` in `src/kernel/mm/pmm.c`).

**Files:** `src/kernel/mm/pmm.c`, `include/kernel/mm/pmm.h`

- -> XREF: `03-memory-concurrency/TODO-03-advanced-allocator.md §4` -- caches small kernel objects per processor; this section caches whole frames and does not re-cover it

- [ ] A single-frame allocation and free use the current processor's cache, with interrupts off and no shared lock while it has stock
- [ ] Refill and drain move a batch of frames under one hold of the PMM lock
- [ ] Cached frames count as free in every statistic and pressure level, and a double free of one is still caught
- [ ] Memory pressure, a failed contiguous allocation and a processor going offline drain the caches
- [ ] Measured with the section 19 benchmark at 1, 2 and 4 processors, before and after, with the numbers recorded here

**Test checkpoint:** every frame is returned after concurrent allocation and free on 2 processors; an allocation that needs the last cached frames succeeds.

---

## 19. Memory Benchmark Against Linux on the Same Machine

**Release:** later

> **Spawned-by:** root

> **User impact:** nothing shows today whether our memory is faster or slower than Linux, so a claim to beat it has no proof.

One small benchmark, built from the same source for both systems and run in the same virtual machine settings on the same host. It comes first in phase 8 of the focus plan, so every later section records what it gained.

**Files:** `tools/membench/` (new)

- -> XREF: `15-installer-release/TODO-04-release-qa.md §6` -- owns release benchmarks and their regression gate; this section owns the comparison with Linux

- [ ] Measure page allocation and first touch, small allocations, mapping and unmapping, protection change, and `fork()` of a small and a large process
- [ ] Each runs at 1, 2 and 4 processors, reports the median and the spread, and says when a feature is missing instead of giving a number
- [ ] One command runs both systems with the same processors, memory and accelerator, and prints one table with the kernel versions and settings used
- [ ] The first baseline is recorded here with its date and commit, losses included

**Test checkpoint:** two runs on an idle host agree within the spread they report.

---

## OS Comparison

| ⭐  | Feature                       | 🪟 Win11                      | 🐧 Linux                   | 🚀 Impossible OS                                |
| --- | ----------------------------- | ----------------------------- | -------------------------- | ----------------------------------------------- |
| 💎  | Growable kernel heap          | ✅ Segment Heap auto-grows    | ✅ SLUB backed by buddy    | ✅ §1 -- request-sized segments, HeapMaxMiB cap |
| 💎  | Memory pressure notifications | ✅ Memory resource events     | ✅ Shrinker + OOM notifier | ⬜ §2 -- 4-level, 1 Hz poll                     |
| 💎  | Virtual contiguous allocator  | ✅ MmAllocateMapping          | ✅ vmalloc/vfree           | ⬜ §3 -- scattered PMM, NX                      |
| 💎  | SLAB/slab caches              | ✅ Lookaside lists + LFH      | ✅ SLUB per-CPU slabs      | ⬜ §4 -- lock-free cmpxchg fast path            |
| 💎  | SLAB shrinker                 | ✅ Lookaside depth tuning     | ✅ kmem_cache_shrink       | ⬜ §5 -- pressure-driven reap                   |
| 💎  | Tagged allocation             | ✅ ExAllocatePoolWithTag      | ⚠️ kmemleak only           | ⬜ §6 -- tag mismatch = panic                   |
| 💎  | NonPagedPool / PagedPool      | ✅ Core NT contract           | ⚠️ GFP flags, not explicit | ⬜ §7 -- IRQL-enforced pool classes             |
| ⭐  | Out-of-band metadata          | ❌ In-band headers            | ❌ In-band freelist ptrs   | ⬜ §8 -- separate metadata pages                |
| ⭐  | Type-isolated pools           | ❌ No type isolation          | ⚠️ Cache merge weakens it  | ⬜ §9 -- no-merge for critical types            |
| ⭐  | Per-page encoding keys        | ⚠️ Single key per heap        | ⚠️ Per-cache key           | ⬜ §10 -- page-addr derived key                 |
| ⭐  | Probabilistic guard pages     | ❌ Special Pool too expensive | ⚠️ KFENCE 255 obj limit    | ⬜ §11 -- 1/64 slab pages, integrated           |
| ⭐  | Production quarantine         | ❌ Debug mode only            | ❌ KASAN only (3x slow)    | ⬜ §12 -- always-on FIFO, 256 KB cost           |
| ⭐  | Zero-on-free                  | ⚠️ Moving to zero-on-alloc    | ⚠️ Opt-in CONFIG           | ⬜ §13 -- zero at free time, not alloc          |
| ⭐  | Bulk alloc/free               | ❌ No bulk API                | ✅ kmem_cache_alloc_bulk   | ⬜ §14 -- slab_alloc_bulk/free_bulk             |
| 💎  | Live allocator stats          | ✅ !poolused, Poolmon         | ✅ /proc/slabinfo          | ⬜ §15 -- /sys/slab + /sys/pooltags             |

> **After all sections:** Impossible OS has the only kernel allocator where heap overflow cannot corrupt metadata (§8), type confusion succeeds < 10% of the time (§9), and production systems detect UAF/overflow with < 1% overhead (§11-§12). The parity features (§1-§7, §15) match Windows and Linux; the ⭐ features (§8-§14) surpass both.

---

## Unit Tests

> Tests register via `test_register_allocator()` and run when `test=1` or `test_suite=mm` in boot.conf.

- [ ] Create `src/kernel/test/test_allocator.c` with:
  - Heap growth: exhaust initial segment -> verify growth logged + new alloc succeeds
  - SMP safety: IPI-based concurrent kmalloc/kfree from 2 CPUs -> no corruption
  - SLAB fast path: 1000 alloc/free from per-CPU path -> verify O(1) (no PMM calls after warm-up)
  - SLAB slow path: exhaust per-CPU list -> verify fallback to partial -> verify fallback to new slab page
  - Tagged alloc: correct tag -> success; wrong tag -> panic (test with deliberate mismatch)
  - Type isolation: two isolated caches of same size -> allocations from different address ranges
  - Guard page: overflow past object end -> #PF on guarded page (probabilistic; run 100 iterations)
  - Quarantine: free + immediate write -> poison corruption detected on quarantine eviction
  - Zero-on-free: alloc + write pattern + free + realloc -> all zeros
  - Bulk: `slab_alloc_bulk(64)` returns 64 distinct pointers; `slab_free_bulk` frees all
  - Pressure: mock PMM free count below HIGH threshold -> callbacks fired
- [ ] Register in `test_runner_init()`: `test_register_allocator()`
- [ ] Commit: `"test: add advanced allocator test suite"`

---

## Verification

- [ ] `bash scripts/build.sh clean` -> `=== BUILD OK ===`
- [ ] Heap growth: `heap_get_grow_events()` rises and the total passes 512 KiB under load
- [ ] SLAB 10,000 alloc/free: no PMM call after warm-up (per-CPU hot path)
- [ ] vmalloc 8 MiB: write + readback + vfree -> PMM frames returned
- [ ] Tag mismatch: `kfree_tag(ptr, wrong)` -> panic
- [ ] Guard page: overflow -> #PF on guarded page
- [ ] Quarantine: UAF write -> detected on eviction
- [ ] Zero-on-free: stale data eliminated
- [ ] `/sys/slab` and `pooltags` commands show live stats
- [ ] All tests pass on QEMU WHPX, TCG, VBox, bare metal
