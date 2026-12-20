/* ============================================================================
 * heap.h -- Kernel Heap Allocator
 *
 * First-fit free-list allocator with block coalescing.
 * Backs onto the VMM/PMM for page allocation.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* Initialize the kernel heap (call after VMM is ready).
 * Returns BOOT_OK on success, BOOT_FATAL on failure. */
#include "kernel/boot_init.h"
boot_result_t heap_init(void);

/* Allocate 'size' bytes of kernel memory. Returns NULL on failure.
 * Every allocation carries a header cookie + front/back redzones; kfree
 * validates them and raises BUGCHECK_IOS_HEAP_CORRUPTION on a wild free,
 * header smash, or buffer over/underflow. The returned pointer is 16-byte
 * aligned. By default the user region is zeroed on allocation. */
void *kmalloc(size_t size);

/* Like kmalloc but always zeroes the user region regardless of the
 * HEAP_INIT_ON_ALLOC build knob (security-sensitive allocations). */
void *kmalloc_zeroed(size_t size);

/* Like kmalloc but stamps a 4-byte pool tag into the header; pair with
 * kfree_tagged to catch mixed-pool / wrong-type frees. */
void *kmalloc_tagged(size_t size, uint32_t tag);

/* Free a previously allocated block */
void kfree(void *ptr);

/* Free a block allocated with kmalloc_tagged, verifying the pool tag
 * matches (mismatch raises BUGCHECK_IOS_HEAP_CORRUPTION). */
void kfree_tagged(void *ptr, uint32_t tag);

/* Resize a previously allocated block. Returns NULL on failure */
void *krealloc(void *ptr, size_t new_size);

/* Get heap statistics */
uint64_t heap_get_total(void);
uint64_t heap_get_used(void);
uint64_t heap_get_requested(void);      /* of it, what callers asked for */
uint64_t heap_get_failures(void);       /* allocations refused since boot, for want of memory */
uint64_t heap_get_free(void);
uint64_t heap_get_max(void);
uint32_t heap_get_segment_count(void);
uint64_t heap_get_grow_events(void);   /* segments added by growth since boot */

/* Deliver any heap growth milestone recorded before sys_wq existed, and bind
 * sys_wq for subsequent off-path growth reports. Safe to call repeatedly. */
void     heap_flush_growth_report(void);

/* Apply configurable maximum heap cap from HKLM\SYSTEM\Memory\HeapMaxMiB,
 * clamped to [1, 256] MiB and never below current total_heap_size. Called
 * after registry_populate_defaults() during boot. */
void heap_apply_registry_config(void);

/* Generation-ordered live update of the heap max cap from registry.c.
 * Clamps mib to [1, 256] MiB (>= total_heap_size) and ignores stale
 * generations (gen <= last applied generation) so concurrent registry
 * writers can never leave an obsolete cap installed. */
void heap_apply_max_mib_gen(uint32_t mib, uint64_t gen);

/* The generation of a limit on the boot command line: it goes over a saved
 * setting already in force, and a change of the setting goes over it. */
#define HEAP_MAX_GEN_BOOT (~0ULL)

/* The same update without logging, safe under a spinlock (the registry
 * publishes the cap under its own lock; lock order is registry then heap).
 * Returns the cap installed in bytes, or 0 when the generation was stale. */
uint64_t heap_set_max_mib_gen(uint32_t mib, uint64_t gen);

/* Default cap in MiB when HKLM\SYSTEM\Memory\HeapMaxMiB is absent. */
#define HEAP_DEFAULT_MAX_MIB_VALUE 16u

/* Returns 1 if `ptr` is inside the kmalloc heap range, 0 if it is
 * elsewhere (likely a PMM pointer or NULL). Cheap 2-comparison check.
 * Use when a pointer could come from either kmalloc or PMM and you
 * need to pick the right free path. */
int heap_owns(const void *ptr);

#ifdef KERNEL_TESTS
/* Called for every free after its scrub and before the block can be reused, on
 * whichever CPU frees, so an observer must filter by payload. NULL when unset. */
extern void (*heap_test_scrub_observer)(const void *payload, size_t bytes);

/* ---- Test-only kmalloc fault injection (00-infrastructure kernel test
 * harness) -----------------------------------------------------------
 *
 * Arm the per-CPU counter so the N-th subsequent kmalloc() on THIS CPU
 * returns NULL instead of touching the real allocator. Used by unit
 * tests to exercise the failure-cleanup paths that cannot otherwise be
 * reached on a healthy heap.
 *
 *   kmalloc_fail_countdown_set(N)   arm -- fail the N-th subsequent call
 *                                   (N=1 => next call fails; N=2 => call
 *                                   after next fails; etc.)
 *   kmalloc_fail_next()             == kmalloc_fail_countdown_set(1)
 *   kmalloc_fail_countdown_clear()  disarm immediately
 *
 * The counter is strictly per-CPU (via smp_this_cpu()). A test running
 * on CPU 0 cannot poison a kmalloc from CPU 1.
 *
 * `kmalloc_fail_injections_triggered()` returns the cumulative count of
 * ALL fault-injected NULL returns since boot (aggregate across all
 * CPUs) so tests can assert "the hook actually fired".
 *
 * The test runner auto-clears the counter after each test suite, so a
 * test that arms the countdown and then fails an assertion cannot
 * leak the arming state into the next suite.
 *
 * Thread-context gate: the hook is silently bypassed when the current
 * IRQL is above PASSIVE_LEVEL. An IRQ or DPC that calls kmalloc on the
 * same CPU between `kmalloc_fail_next()` and the intended code-under-
 * test cannot steal the pending injection. Tests that want to inject
 * into IRQ-context allocators need a separate harness. */
void     kmalloc_fail_countdown_set(uint32_t n);
void     kmalloc_fail_countdown_clear(void);
void     kmalloc_fail_next(void);
uint64_t kmalloc_fail_injections_triggered(void);

/* extensions (task-filter + total-hits cap).
 *
 * task filter: when armed with a non-zero pid, the countdown only
 * decrements for the matching task. Sibling kthreads and foreign tasks
 * on the same CPU skip the hook completely (no countdown consumption),
 * so a test that spawns helper kthreads on the SAME CPU isolates the
 * injection to the intended consumer. Scope is PER-CPU: the countdown
 * state lives in the armed CPU's per_cpu_data, so a task that
 * migrates to a different CPU before calling the allocator does NOT
 * trigger -- the test runner is sequential single-CPU (see), so
 * this matches the usage pattern; cross-CPU migration-aware testing
 * would need a future broadcast-to-all-CPUs variant.
 *
 * max-injections cap (with auto-reload): setting max_injections=N and
 * arming the countdown (via _next or _set(1)) causes the next N
 * qualifying calls to return NULL. After each fire, the countdown
 * auto-reloads to 1 while fired_counter < max_injections, then stays
 * at 0 once the cap is reached. Delivers 'fail N of the next M calls'
 * multi-fire from a single arm. max_injections=0 disables the cap
 * (classic single-shot countdown semantics).
 *
 * Calling _task_filter_set(0) or _max_injections_set(0) disables the
 * respective gate. Both gates default to 0 after reset. */
void     kmalloc_fail_task_filter_set(uint32_t task_pid);
void     kmalloc_fail_task_filter_clear(void);
void     kmalloc_fail_max_injections_set(uint32_t max);
void     kmalloc_fail_max_injections_clear(void);
uint32_t kmalloc_fail_fired_counter(void);

/* Test-only hooks for growable-heap verification (test_heap.c). */
uint64_t heap_test_set_max(uint64_t new_max_bytes);
int      heap_test_verify_all_canaries(void);
int      heap_test_same_segment(const void *a, const void *b);
uint64_t heap_test_segment_size_of(const void *ptr);
int      heap_test_check_corrupted_canary(void);
uint64_t heap_test_segment_overhead(uint64_t raw_pages);
uint64_t heap_test_growth_bytes_for(size_t payload_sz);
uint64_t heap_test_largest_free_block(void);
uint64_t heap_test_get_applied_gen(void);
void     heap_test_set_applied_gen(uint64_t gen);
void     heap_test_set_grow_hook(void (*fn)(void *ctx), void *ctx);
/* Multi-slot thread-bound post-candidate grow hook (for 2-publisher SMP races
 * where two PASSIVE_LEVEL threads synchronize after both acquire candidates). */
void     heap_test_set_grow_hook_slot(uint32_t slot, uint32_t pid, uint32_t tid,
                                      void (*fn)(void *ctx), void *ctx);
/* Caller-scoped PMM candidate refusal tracking so an unrelated task's PMM
 * refusal cannot mask a tested allocation's failure. */
void     heap_test_caller_refusal_begin(uint32_t pid, uint32_t tid);
uint32_t heap_test_caller_refusal_end(void);
/* Controlled-worker test hooks for off-path heap growth reporting (uses an
 * isolated test reporter instance + work_item_t so live sys_wq reporting and
 * production growth counters are never perturbed). */
struct workqueue;
typedef void (*heap_test_grow_report_sink_t)(uint64_t events, uint64_t total_bytes,
                                             uint32_t segs, void *ctx);
void     heap_test_growth_report_attach(struct workqueue *wq,
                                        heap_test_grow_report_sink_t sink,
                                        void *ctx);
void     heap_test_growth_report_detach(void);
void     heap_test_growth_report_post_synthetic(uint64_t delta_events,
                                                uint64_t total_bytes,
                                                uint32_t segs);
void     heap_test_growth_report_flush(void);
int      heap_test_growth_report_is_armed(void);
/* How many growth candidates the PMM has refused since boot: a rollback
 * fixture that saw a refusal during its attempt is a missing fixture. */
uint32_t heap_test_candidate_refusals(void);
/* Locked by-base segment lookup agrees with the published list; returns the
 * segment count checked, -1 on a mismatch, -2 when no complete index exists. */
int      heap_test_segment_index_check(void);

/* Pages growth candidates took from the PMM and pages rollback returned,
 * since boot: a fixture reconciles its own candidates by these, never by the
 * system-wide free count other allocators move. */
void     heap_test_candidate_pages(uint64_t *taken, uint64_t *returned);
#endif /* KERNEL_TESTS */
