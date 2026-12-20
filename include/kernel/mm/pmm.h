/* ============================================================================
 * pmm.h -- Physical Memory Manager
 *
 * Bitmap-based allocator: 1 bit per 4 KiB physical frame.
 * Parses the UEFI memory map (with full type annotations) to discover
 * available RAM and classify reserved regions.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/mm/memmap.h"   /* mm_phys_to_hhdm, mm_hhdm_to_phys */

#define PMM_FRAME_SIZE  4096     /* 4 KiB page frame */

/* Round up without overflowing even at the top of the byte range. */
static inline uint64_t pmm_frames_for_bytes(uint64_t bytes)
{
    return bytes / PMM_FRAME_SIZE + (bytes % PMM_FRAME_SIZE != 0);
}

/* Highest physical address pmm_init tracks. Frames are handed to devices that
 * reach 32 bits of address, so the bitmap deliberately stops at 4 GiB. */
#define PMM_PHYS_ADDR_CAP  0x0000000100000000ULL

/* Initialize the PMM from the boot memory map.
 * Returns BOOT_OK on success, BOOT_FATAL if no usable memory. */
#include "kernel/boot_init.h"
boot_result_t pmm_init(void);

/* Whether the map is as the loader normalizes it: ascending, no range over another. Pure. */
struct boot_mmap_entry;
int pmm_map_ordered(const struct boot_mmap_entry *map, uint32_t count);

/* What the frame bitmap is clear of, into `keep` (PMM_BITMAP_KEEP_MAX): the low 1 MiB, the image, the
 * user window and every boot_reserved entry. Returns how many. */
#define PMM_BITMAP_KEEP_MAX (3 + BOOT_RESERVED_MAX)
struct boot_span;
uint32_t pmm_bitmap_keep(struct boot_span *keep);

/* Where the frame bitmap goes: the highest `bytes` of conventional memory below
 * PMM_PHYS_ADDR_CAP clear of `keep`, or 0. Pure. */
uint64_t pmm_bitmap_place(const struct boot_mmap_entry *map, uint32_t count,
                          uint64_t bytes, const struct boot_span *keep, uint32_t nkeep);

/* `count` contiguous frames of memory the map calls conventional, below PMM_PHYS_ADDR_CAP,
 * or 0 when no conventional run has them free. Firmware did not need this memory in this
 * boot, so it is where a record for the next boot is likeliest to last (RAM promises no
 * more): boot-services memory is free here too, and the next firmware writes it again. The longest run is
 * tried first, a quarter of the way in, clear of both ends, where firmware allocates. */
uintptr_t pmm_alloc_firmware_free(const struct boot_mmap_entry *map, uint32_t entries, uint64_t count);

/* Hierarchical run-availability summary node (256-leaf binary segment tree
 * over the frame bitmap). Enables coherent O(log C + leaf_words) exact search
 * and exhaustion proofs in a single bounded IRQ-off hold, with zero provisional
 * ownership and zero whole-memory scans. */
struct pmm_run_node {
    uint32_t lead;      /* contiguous free frames starting at node left edge */
    uint32_t max_run;   /* longest contiguous free run anywhere inside node */
    uint32_t trail;     /* contiguous free frames ending at node right edge */
    uint32_t len;       /* frames covered by this node (0 for unused tail leaves) */
    uint8_t  lazy_used; /* 1 = every frame in subtree is atomically claimed (bitmap deferred) */
    uint8_t  _pad[3];
};

/* The allocator's state. Production has one; a test builds its own over a
 * fixture bitmap (pmm_test_space_init) so the production scanner runs on
 * frames no other CPU can touch. Every field is written under `lock`. */
struct pmm_space {
    uint8_t *bitmap;    /* one bit per frame, set = used; reached through the direct map */
    uint64_t total;     /* frames tracked */
    uint64_t used;      /* frames marked used; read without the lock (atomic loads) */
    uint64_t hint;      /* no frame below this one is free: searches start here */
    uint64_t gen;       /* bumped by every release, so a failed search can tell a
                         * run may have been freed behind its cursor */
    uint32_t lock;      /* raw flag with IRQs off, not spin_lock_irqsave: the PMM
                         * serves Phase 0 before GS_BASE is set; held only across
                         * a bounded scan and bit updates, never a call out */
    uint32_t run_leaves;       /* power-of-two leaf count of run_tree (0 = disabled) */
    uint64_t run_leaf_frames;  /* 64-aligned frame span per leaf */
    struct pmm_run_node *run_tree; /* 2 * run_leaves nodes; coherent under `lock` */
    uint32_t last_hold_steps;  /* bounded tree + bitmap-word steps in last coherent query */
    uint64_t *read_obs; /* tests: highest frame bound a scan of this space read,
                         * set and cleared by that scan under `lock` */
};

#ifdef KERNEL_TESTS
/* The address the bitmap is read and written at. */
const void *pmm_test_bitmap(void);
/* 1 when this CPU can take the PMM lock within a bounded wait. Another CPU
 * holds it only for one bounded scan chunk; a lock leaked by an entry point
 * on this CPU never comes back, so 0 means a missed unlock. */
int pmm_test_lock_acquirable(void);
/* What one test scan observed: the highest exclusive frame bound any of its
 * bitmap reads reached, and how many times a whole-run recheck found a frame
 * taken since it was read. */
struct pmm_scan_obs {
    uint64_t reach;
    uint32_t recheck_fail;
    uint64_t lower_hint;   /* in: lower the lowest-free hint to this in the
                            * scan's first hold (~0 = leave it) */
};
/* pmm_alloc_contiguous with `chunk` frames scanned per lock hold, for this
 * call only, so a test can make a run span many holds; `between` (may be
 * NULL) runs each time the search releases the lock, with the physical
 * address of the candidate run it was reading (~0 when none) and how many
 * of its frames it had read. `obs` (may be NULL) receives what it saw. */
uintptr_t pmm_test_contiguous_chunked(uint64_t count, uint64_t chunk,
                                      void (*between)(void *ctx, uint64_t cand_phys,
                                                      uint64_t seen),
                                      void *ctx, struct pmm_scan_obs *obs);
/* A fixture allocator over a test-owned bitmap of `nframes` frames (set bit =
 * used; the bitmap's length a multiple of 8 bytes, 8-byte aligned). Frame f
 * is "address" f * PMM_FRAME_SIZE in that space; keep frame 0 used, since a
 * run at address 0 reads as failure. The scan, take and free are the
 * production code paths over this space's own lock, so no other CPU touches
 * the frames a test reasons about. */
void      pmm_test_space_init(struct pmm_space *sp, uint8_t *bm, uint64_t nframes);
uintptr_t pmm_test_space_scan(struct pmm_space *sp, uint64_t lo, uint64_t hi, uint64_t count,
                              uint64_t chunk,
                              void (*between)(void *ctx, uint64_t cand_phys, uint64_t seen),
                              void *ctx, struct pmm_scan_obs *obs);
uintptr_t pmm_test_space_take(struct pmm_space *sp, uint64_t lo, uint64_t hi, uint64_t count);
uint64_t  pmm_test_space_free(struct pmm_space *sp, uintptr_t base, uint64_t count);
int       pmm_test_space_frame_is_free(struct pmm_space *sp, uintptr_t addr);
uint32_t  pmm_test_space_last_hold_steps(const struct pmm_space *sp);
/* pmm_alloc_pages_hhdm's view-or-release step over a run taken from `sp`,
 * with the extent check supplied: a refusal gives the whole run back. */
void     *pmm_test_space_hhdm_view(struct pmm_space *sp, uintptr_t phys, uint64_t pages,
                                   int (*extent_ok)(uint64_t phys, uint64_t bytes));

/* Record the single frames the calling task allocates and releases until
 * pmm_test_track_end, which returns 1 when every frame it allocated in that
 * window was released in it (and stores how many it allocated). */
void pmm_test_track_begin(void);
int pmm_test_track_end(uint32_t *nalloc_out);
/* How many of them are not released yet. */
uint32_t pmm_test_track_outstanding(void);
/* Feed one allocation (is_free 0) or release (1) of `frame` to the record as
 * the recording task would, so a test can drive it with a known sequence. */
void pmm_test_track_feed(int is_free, uint64_t frame);
/* Clear an owned frame's bit, record whether the bitmap then reads it free,
 * and set it again, all in one critical section. Returns 0 when the frame
 * was not in use (nothing changes). */
int pmm_test_free_observe_retake(uintptr_t addr, int *seen_free);
#endif

/* Allocate a single 4 KiB physical frame. Returns physical address, or 0 on failure */
uintptr_t pmm_alloc_frame(void);

/* Blocking single-frame allocator for sleepable PASSIVE_LEVEL callers.
 * Defined in src/kernel/mm/pressure.c; fails fast above PASSIVE_LEVEL. */
uintptr_t pmm_alloc_frame_wait(uint32_t timeout_ms);
/* Shared-budget variant for bulk multi-page allocations: skips mono_ns() on
 * uncontended fast-path hits and captures *io_deadline_ns lazily on the first
 * miss so all pages share one bounded reclaim budget. */
uintptr_t pmm_alloc_frame_wait_budget(uint32_t timeout_ms, uint64_t *io_deadline_ns);

/* Allocate N contiguous 4 KiB frames. Returns base physical address, or 0 on failure */
uintptr_t pmm_alloc_contiguous(uint64_t count);

/* The same, all of it inside [lo, hi). */
uintptr_t pmm_alloc_contiguous_in(uint64_t lo, uint64_t hi, uint64_t count);

/* Free a previously allocated frame */
/* Returns 1 when the frame was in use and is now free, 0 otherwise. */
int pmm_free_frame(uintptr_t addr);

/* Free N contiguous frames previously obtained from pmm_alloc_contiguous().
 * pmm_free_frame() releases exactly ONE frame, so rolling back a multi-frame
 * allocation with it leaks every frame but the first; this is the symmetric
 * counterpart. Takes the PHYSICAL base -- never an HHDM alias. */
/* Returns how many of the count frames were in use and are now free. */
uint64_t pmm_free_contiguous(uintptr_t base, uint64_t count);

/* `pages` contiguous frames, as the direct-map address to read and write them through, or
 * NULL. pmm_free_run() takes that address back. A frame address is never a pointer. */
void *pmm_alloc_run(uint64_t pages);
uint64_t pmm_run_failures(void);    /* runs refused since boot, for want of memory */
void  pmm_free_run(const void *run, uint64_t pages);

/* Allocate 'bytes' (rounded up to whole frames) of contiguous physical memory
 * and return its direct-map (HHDM) alias, or NULL on failure.
 *
 * This is the sanctioned way to back a large kernel pool that would otherwise
 * be a static BSS array (CLAUDE.md: kmalloc() for <= 4 KB, pmm_alloc_contiguous()
 * for everything larger). It validates the FULL extent against the direct-map
 * window -- not just the base -- and frees the frames again if the alias cannot
 * be formed, so no caller has to re-derive that rollback. The memory is NOT
 * zeroed; the caller owns initialization.
 *
 * On success 'out_phys'/'out_pages' receive the physical base and frame count
 * to hand to pmm_free_contiguous() later. Both are optional (may be NULL).
 *
 * SMP: every PMM entry point takes one IRQ-safe lock over the bitmap and the
 * used count, so it may be called from any CPU and any context, including
 * after the scheduler is live. The lock is held only across the scan and the
 * bit updates, never across this function's HHDM checks. */
void *pmm_alloc_pages_hhdm(uint64_t bytes, uintptr_t *out_phys,
                           uint64_t *out_pages);

/* Mark a physical address range as used (e.g. for ELF segment reservations) */
void pmm_mark_region_used(uintptr_t base, uint64_t length);

/* Get memory statistics */
/* Is the frame containing `addr` currently ALLOCATABLE? Read-only; touches no
 * bitmap state. Returns 0 for an out-of-range address, which is the
 * conservative answer for every caller (a frame the allocator does not know
 * about is one it will never hand out).
 *
 * Exists so a reservation can be PROVEN rather than assumed: the acceptance
 * check for the loader-owned kernel boot stack (TODO-10 sec32) asks the
 * bitmap directly whether the frames the kernel is executing on are still
 * available, which is the only evidence that distinguishes a correct
 * reservation from a boot that survived on placement luck. */
int pmm_frame_is_free(uintptr_t addr);

uint64_t pmm_get_total_frames(void);
uint64_t pmm_get_used_frames(void);
uint64_t pmm_get_free_frames(void);

#ifdef KERNEL_TESTS
/* ---- Test-only PMM fault injection (mirrors the kmalloc primitives
 * in include/kernel/mm/heap.h; part of the kernel-test-harness roadmap).
 *
 * Arms a per-CPU countdown that forces the next (or Nth) subsequent
 * pmm_alloc_frame() / pmm_alloc_contiguous() on the same CPU to return
 * 0 without consuming any physical frames. Same gate set as kmalloc:
 *   - IRQL must be PASSIVE_LEVEL (IRQ/DPC callers are bypassed).
 *   - Optional task-pid filter (non-zero = only that task's calls fire).
 *   - Optional max-injections cap (0 = single-shot; N = fail at most N
 *     times since last _set before auto-disarming).
 *
 * Setters all return void. Calling _countdown_set(0), _task_filter_set(0),
 * or _max_injections_set(0) disables the respective gate. Test runner
 * clears all four state fields between suites. The release build flavor
 * (`make KERNEL_TESTS=off`) compiles the entire surface out and prunes
 * src/kernel/test/ from the build. */
void     pmm_alloc_fail_countdown_set(uint32_t n);
void     pmm_alloc_fail_countdown_clear(void);
void     pmm_alloc_fail_next(void);
uint64_t pmm_alloc_fail_injections_triggered(void);
void     pmm_alloc_fail_task_filter_set(uint32_t task_pid);
void     pmm_alloc_fail_task_filter_clear(void);
void     pmm_alloc_fail_max_injections_set(uint32_t max);
void     pmm_alloc_fail_max_injections_clear(void);
uint32_t pmm_alloc_fail_fired_counter(void);
/* Every contiguous run of at least `min_frames` frames `task` asks for fails
 * (fragmented memory), until _runs_clear; single frames and other tasks are
 * served. */
struct task;
void     pmm_alloc_fail_runs_set(const struct task *task, uint64_t min_frames);
void     pmm_alloc_fail_runs_clear(void);
#endif /* KERNEL_TESTS */
