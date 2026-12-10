/* ============================================================================
 * vmm.h -- Virtual Memory Manager (x86-64 4-level paging)
 *
 * Manages the kernel's PML4 page tables. Provides fine-grained 4 KiB
 * page mapping on top of the boot-time 2 MiB identity mapping.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/mm/memmap.h"   /* mm_phys_to_hhdm: HHDM walk-pointer translation */
#include "kernel/except.h"      /* #PF triage builds EXCEPTION_RECORD/CONTEXT from the fault frame */

struct interrupt_frame;         /* fwd decl -- #PF triage builder takes the live frame */

/* Page flags (bits in page table entries) */
#define VMM_FLAG_PRESENT    (1ULL << 0)
#define VMM_FLAG_WRITABLE   (1ULL << 1)
#define VMM_FLAG_USER       (1ULL << 2)
#define VMM_FLAG_WRITETHROUGH (1ULL << 3)
#define VMM_FLAG_NOCACHE    (1ULL << 4)
#define VMM_FLAG_ACCESSED   (1ULL << 5)
#define VMM_FLAG_DIRTY      (1ULL << 6)
#define VMM_FLAG_HUGE       (1ULL << 7)   /* 2 MiB page (PD level) */
#define VMM_FLAG_GLOBAL     (1ULL << 8)
/* OS-available bit 9 (AVL). Tags PD entries whose PT frame was allocated
 * by vmm_create_user_pml4 / vmm_set_user_page / vmm_map_user_page on
 * BEHALF of a per-process PML4. vmm_destroy_user_pml4 only frees PT
 * frames whose PD entry carries this flag, so PD entries cloned as-is
 * from kernel_pml4 (which may reference kernel-allocated PTs -- e.g.
 * heap guard pages) are NOT freed from under the kernel. */
#define VMM_FLAG_PT_OWNED   (1ULL << 9)
/* OS-available bit 10 (AVL). Tags PTEs whose physical frame was allocated
 * as a PER-PROCESS private page (not the kernel identity map). Set by
 * vmm_remap_user_page on fork+exec isolation. vmm_destroy_user_pml4 walks
 * every owned PT and frees any PTE carrying this flag, so private user
 * pages don't leak when the process exits. Kernel identity-mapped pages
 * (PAGE_OWNED=0) are left alone. */
#define VMM_FLAG_PAGE_OWNED (1ULL << 10)
#define VMM_FLAG_NX         (1ULL << 63)  /* No-Execute */

/* Protection Key (PKU): 4-bit key in PTE bits 62:59.
 * Key 0 = default (full access). Keys 1-15 are controlled by PKRU.
 * Only effective when CR4.PKE=1 and access is from ring 3. */
#define VMM_PKU_KEY(k)      ((uint64_t)((k) & 0xF) << 59)
#define VMM_PKU_KEY_GET(pte) (((pte) >> 59) & 0xF)

/* Common flag combinations */
#define VMM_KERNEL_RW  (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE)
#define VMM_KERNEL_RO  (VMM_FLAG_PRESENT)
#define VMM_USER_RW    (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_USER)
#define VMM_USER_RO    (VMM_FLAG_PRESENT | VMM_FLAG_USER)

/* Page size */
#define VMM_PAGE_SIZE  4096

/* A page-table entry: a 64-bit physical frame address ORed with flag bits. */
typedef uint64_t pte_t;

/* Mask for extracting the physical frame address from a PTE (bits 12-51).
 * Shared between vmm.c and swap.c so both walkers strip exactly the same bits
 * -- a walker that leaves high bits (e.g. NX bit 63) set would hand pt_walk a
 * phys >= 64 TiB and trip its hard-error. */
#define PTE_ADDR_MASK  0x000FFFFFFFFFF000ULL

/* Convert a physical page-table frame address to the HHDM virtual pointer the
 * kernel WALKS through. This is the single sanctioned page-table dereference
 * primitive (section 9 walker conversion): every walker derives its next-level
 * pointer through pt_walk() rather than casting a physical address straight to
 * a pointer, so the walks keep working once section 5 retires the bring-up
 * identity map. HARD-ERRORS on a translation failure (mm_phys_to_hhdm() returns
 * NULL for phys 0 or phys >= 64 TiB): while the identity map is still live a
 * NULL deref silently reads/writes physical page 0 instead of faulting, so a
 * NULL here is a corrupt PTE / walk-vs-load mix-up, routed to KeBugCheckEx.
 * Deliberately NON-inline (one body, not one per ~30 call sites): the inlined
 * form pushed the kernel image past the pre-section-7 user-base ceiling.
 * NOTE: tests must NOT call this (KeBugCheckEx is forbidden in test code); a
 * test that needs a walk pointer uses mm_phys_to_hhdm() + TEST_ASSERT instead. */
pte_t *pt_walk(uintptr_t phys);

/* Initialize the VMM (takes over the boot page tables, registers page fault handler).
 * Returns BOOT_OK on success, BOOT_FATAL on failure. */
#include "kernel/boot_init.h"
boot_result_t vmm_init(void);

/* (Re)install the #PF handler (ISR 14) into the live IDT handlers[] table.
 * MUST be called in boot phase 1 AFTER idt_init(), which zeroes handlers[]:
 * the phase-0 vmm_init() registration is erased by that clear, so without the
 * phase-1 call handlers[14] is NULL and every live #PF hits the generic
 * unhandled-vector panic instead of the triage handler. */
void vmm_register_page_fault_handler(void);

#ifdef KERNEL_TESTS
/* ---- Test-only VMM mapping fault injection (kernel-test-harness
 * roadmap; see include/kernel/mm/heap.h for the canonical API shape).
 *
 * Mirrors the kmalloc + pmm fault-inject API shape. Arms a per-CPU
 * countdown that forces the next (or Nth) `vmm_map_page()` call to
 * return -1 WITHOUT touching page tables. Tests use this to exercise
 * partial-map rollback: mid-operation failure must unwind any pages
 * that were already mapped before the failed call.
 *
 * Same gates as the other hooks: PASSIVE_LEVEL only, optional task-pid
 * filter, optional max-injections cap. Released builds compile out. */
void     vmm_map_fail_countdown_set(uint32_t n);
void     vmm_map_fail_countdown_clear(void);
void     vmm_map_fail_next(void);
/* The next failed-round rollback of vmm_install_stack_guard() fails its leaf
 * rewrite (that rollback holds a spinlock, so vmm_map_fail_next() is inert). */
void     vmm_test_stack_guard_restore_fail_next(void);
/* 1 when `pml4_phys` owns the page directory it walks for `virt`, 0 when the
 * directory is the kernel's (shared by value), -1 when nothing maps there. */
int      vmm_test_root_owns_pd(uintptr_t pml4_phys, uintptr_t virt);
uint64_t vmm_map_fail_injections_triggered(void);
void     vmm_map_fail_task_filter_set(uint32_t task_pid);
void     vmm_map_fail_task_filter_clear(void);
void     vmm_map_fail_max_injections_set(uint32_t max);
void     vmm_map_fail_max_injections_clear(void);
uint32_t vmm_map_fail_fired_counter(void);
#endif /* KERNEL_TESTS */

/* Map a single 4 KiB page: virtual address → physical address with flags */
int vmm_map_page(uintptr_t virt, uintptr_t phys, uint64_t flags);

/* Unmap a single 4 KiB page. If free_frame is non-zero, returns the frame to PMM */
void vmm_unmap_page(uintptr_t virt, int free_frame);

/* Reclaim any now-empty intermediate page tables (PT -> PD -> PDPT) covering
 * `virt` above the low 4 GiB identity map, also clearing matching mirrored
 * top-level slots in the active user CR3 if one is loaded. */
void vmm_reclaim_empty_tables(uintptr_t virt);

/* Get the physical address mapped to a virtual address. Returns 0 if not mapped */
uintptr_t vmm_get_physical(uintptr_t virt);

/* Does the direct map cover every byte of [phys, phys + bytes)? The window's size does
 * not say: it holds RAM only, without ACPI and firmware ranges. From vmm_init() on. */
int vmm_hhdm_maps(uint64_t phys, uint64_t bytes);

/* Would a kernel store to virt succeed? Mapped, and writable at every level. */
int vmm_page_writable(uintptr_t virt);

/* Flush a single TLB entry */
void vmm_flush_tlb(uintptr_t virt);

/* Mirror a newly-populated kernel_pml4 PML4/PDPT slot for `virt` into the
 * currently-active CR3 (no-op when running on kernel_cr3 or below 1 GiB).
 * Used when kernel code maps high user VAs (e.g. PE images at >= 0x140000000)
 * while a per-process CR3 is active so immediate reads/execution do not fault
 * on a stale top-level slot. */
void vmm_sync_kernel_slot(uintptr_t virt);

/* Flush the entire TLB by reloading CR3 */
void vmm_flush_tlb_all(void);

/* Create a per-process PML4 cloned from the kernel.  The user ELF region
 * (0x800000–0x9FFFFF) is split from a 2 MiB huge page into 4 KiB pages
 * so individual pages can have the User bit set.  Returns physical address
 * of the new PML4, or 0 on failure. */
uintptr_t vmm_create_user_pml4(void);

/* Set User bit on a specific 4 KiB page in a per-process PML4.
 * Auto-splits 2 MiB huge pages on demand and propagates User bit
 * at all 4 levels (PML4, PDPT, PD, PT).  Works for ANY address.  A table
 * a user root shares with the kernel is copied into the root first.
 * Returns 0, or -1 when a split or that copy could not get a frame: the
 * page is then NOT user-accessible, and a caller that needs it must fail. */
int vmm_set_user_page(uintptr_t pml4_phys, uintptr_t virt);
/* Sparse range walker: sets VMM_FLAG_USER on present 4 KiB leaves in
 * [start, start + size), skipping absent PML4/PDPT/PD subtrees in O(1).
 * Returns 0, or -1 on a bad range or when a page could not be granted. */
int vmm_set_user_range(uintptr_t pml4_phys, uintptr_t start, uint64_t size);
/* Sparse collision probe over kernel_pml4 [start, start + size): returns 1 if
 * any huge entry or nonzero leaf PTE (present, PAGE_NOACCESS, or swapped) is
 * found (writing its VA to first_va_out when non-NULL), 0 if completely empty. */
int  vmm_range_has_any_pte(uintptr_t start, uint64_t size, uintptr_t *first_va_out);
/* Sparse unmap over kernel_pml4 [start, start + size): skips absent
 * PML4/PDPT/PD subtrees in O(1) and unmaps only nonzero leaves. */
void vmm_unmap_range_sparse(uintptr_t start, uint64_t size, int free_frames);

/* Map a PMM-allocated physical frame at an arbitrary user VA in a per-process
 * PML4.  Creates intermediate tables as needed with User+Writable flags.
 * Zero-fills the frame before mapping to prevent kernel data leaking.
 * Auto-splits 2 MiB huge pages at the PD level.
 * Returns 0 on success, -1 on allocation failure. */
int vmm_map_user_page(uintptr_t cr3, uintptr_t virt, uintptr_t phys);

/* Map an EXISTING physical frame at a user VA in a per-process PML4.
 * Same as vmm_map_user_page but does NOT zero-fill the frame -- used for
 * MapViewOfSection / sys_shmem_map where the backing frame may already
 * contain shared-memory data from another process or a named section.
 * Creates intermediate tables as needed with User+Writable flags; auto-
 * splits huge pages.  Returns 0 on success, -1 on allocation failure. */
int vmm_share_user_page(uintptr_t cr3, uintptr_t virt, uintptr_t phys);

/* Unmap a user page from a per-process PML4.  Clears the PTE, frees the
 * physical frame via pmm_free_frame().  Does NOT free intermediate tables. */
void vmm_unmap_user_page(uintptr_t cr3, uintptr_t virt);

/* Clear a user PTE WITHOUT freeing the backing physical frame.  Used by
 * sys_unmapview / ObUnmapViewOfSection to tear down a section view
 * that vmm_share_user_page installed -- the phys frame is owned by the
 * SECTION_OBJECT and must stay alive for other mappers; only this
 * task's PTE goes away. Flushes the TLB for `virt`. */
void vmm_unshare_user_page(uintptr_t cr3, uintptr_t virt);

/* Replace an existing user PTE with a fresh physical frame, tagging it
 * as private (PAGE_OWNED). Used by task_exec to isolate a forked child's
 * image range from the shared identity-mapped physical frames so the
 * child's ELF loader writes don't corrupt the parent's code. Caller must
 * have already ensured the PT exists (e.g. via vmm_create_user_pml4 for
 * the default USER_ELF range). Overwrites whatever PTE is there. Returns 0,
 * or -1 (nothing written) when the PT is absent, a huge page, or not owned by
 * this root (writing a shared kernel table would remap every process). When
 * `old_private` is non-NULL it receives the previous frame if that PTE was a
 * private one (PAGE_OWNED), else 0: the caller frees it once no CPU can still
 * translate `virt` to it. `prot` is the leaf's protection: VMM_FLAG_WRITABLE
 * and VMM_FLAG_NX, nothing else is taken from it. The caller flushes the
 * translation. */
int vmm_remap_user_page(uintptr_t pml4_phys, uintptr_t virt,
                        uintptr_t new_phys, uint64_t prot, uintptr_t *old_private);

/* What ring 3 reaches at `virt` in the root `pml4_phys`: 1 with the 4 KiB
 * frame in *phys and the leaf's VMM_FLAG_WRITABLE / VMM_FLAG_NX bits in *prot,
 * or 0 when the page is absent, huge, or supervisor-only at any level. Reads
 * the tables through the direct map; the root need not be the loaded one. */
int vmm_user_leaf(uintptr_t pml4_phys, uintptr_t virt, uintptr_t *phys, uint64_t *prot);

/* Free a per-process PML4 and all intermediate tables (not physical data pages). */
void vmm_destroy_user_pml4(uintptr_t pml4_phys);

/* Return the kernel PML4 physical address (for kernel tasks). */
uintptr_t vmm_get_kernel_cr3(void);

/* Map device MMIO as Uncacheable (PCD=1 + PWT=1).
 * phys_base must be page-aligned.  Returns UC-mapped virtual address,
 * or NULL on failure.  Uses a bump allocator above the 4 GiB identity map. */
void *vmm_map_mmio_uc(uint64_t phys_base, uint32_t size);

/* Map device MMIO as Write-Combining (PWT=1, PCD=0 -> PAT entry 1 = WC).
 * Requires PAT MSR to have WC at entry 1 (programmed in boot_phase0).
 * phys_base must be page-aligned.  Returns WC-mapped virtual address,
 * or NULL on failure.  Uses same bump allocator as vmm_map_mmio_uc(). */
void *vmm_map_mmio_wc(uint64_t phys_base, uint32_t size);

/* Unmap a previous vmm_map_mmio_uc()/wc() mapping. Does NOT free physical frames. */
void vmm_unmap_mmio(void *virt, uint32_t size);

/* Split a 2 MiB huge page into 512 x 4 KiB pages (identity-preserving).
 * Idempotent -- returns 0 if already split.  Required before unmapping
 * individual 4 KiB pages within the boot-time identity map. */
int vmm_split_huge_page(uintptr_t virt);

/* Capacity of the guard-page table. Sized for the worst case a running system
 * can demand, because an install that cannot be recorded is an install that
 * must be REFUSED (see vmm_install_guard_page): every task holds a guard under
 * its live kernel stack, a task mid-exec holds a SECOND under the parked stack
 * it has not released yet, and every user thread holds one under its own
 * per-thread kernel stack -- so the ceiling is TASK_MAX * (THREAD_MAX + 2),
 * plus headroom for the fixed guards (heap end, IST stacks, AP stacks, user
 * ELF range). task.c pins that relation with a _Static_assert, so growing
 * TASK_MAX or THREAD_MAX without resizing the table fails the build. */
#define VMM_MAX_GUARD_PAGES 672

/* vmm_install_guard_page() results. Every failure leaves the mapping INTACT --
 * the checks run before any PTE is touched -- but they differ in whether the
 * underlying frame is still USABLE, which the caller's rollback depends on. */
#define VMM_GUARD_OK           0    /* guarded */
#define VMM_GUARD_UNAVAILABLE (-1)  /* table full or split failed; frame is fine */
#define VMM_GUARD_VA_UNSAFE   (-2)  /* frame is NOT PMM-safe -- see below */

/* Install a guard page: reserve a table slot, split the containing huge page,
 * clear the PTE, so the page fault handler can name the region on a hit
 * (panic_screen shows the label instead of a generic "PAGE_FAULT").
 *
 * A FAILED install touches no PTE, so the caller may keep using the run
 * unguarded -- but only VMM_GUARD_UNAVAILABLE means the frame may go back to
 * the PMM. VMM_GUARD_VA_UNSAFE is returned whenever `virt` is not confirmed
 * REUSABLE -- absent, present but pointing at a different frame, or present at
 * its own frame without Writable. No consumer can take such a frame: the next
 * owner would write through its identity address into nothing, into somebody
 * else's frame, or into a read-only page. Quarantine the whole run instead of
 * freeing it. The check runs FIRST, so a non-reusable frame is never reported
 * as merely unavailable, whatever else would have failed after it.
 *
 * User being set is NOT a refusal: SMEP is disabled globally and the boot PML4
 * carries User on every 2 MiB page, so every PMM frame starts under a User
 * mapping. vmm_uninstall_guard_page() is where kernel-only is enforced, because
 * that is where the leaf is rewritten. Callers also depend on the
 * fail-before-clearing contract (see heap.c's heap-end guard). */
int vmm_install_guard_page(uintptr_t virt, const char *label);

/* Guard under a kernel stack used at an address other than its frame's
 * identity (the direct-map stacks of kstack.h and the loader's boot stack).
 * `va` must map `frame` writable. Only the leaf at `va` is cleared, after the
 * huge page holding it is split, and an acknowledged TLB shootdown makes that
 * coherent on every online CPU before this returns; the frame's other aliases
 * are left alone, since no stack is used through them. The cleared leaf is
 * recorded so vmm_uninstall_stack_guard() can rewrite it exactly. Same results
 * as vmm_install_guard_page(); VMM_GUARD_UNAVAILABLE also covers a shootdown
 * that timed out, which leaves the mapping as it was. */
int vmm_install_stack_guard(uintptr_t va, uintptr_t frame, const char *label);

/* Reverse of vmm_install_stack_guard(): rewrite the recorded leaf mapping `va`
 * to `frame` and retire the registration. 0 only when the leaf reads back
 * present and writable at `frame`; on -1 the registration stays and the frame
 * must not go back to the PMM. */
int vmm_uninstall_stack_guard(uintptr_t va, uintptr_t frame);

/* Reverse of vmm_install_guard_page: restore the identity mapping at
 * `virt` (Present + Writable, kernel-only) and remove the entry from
 * the guard-page table. MUST be called before returning the underlying
 * physical frame to PMM -- otherwise the next pmm_alloc that hands out
 * the same frame will fault when its zero/init writer dereferences the
 * (still-not-present) virtual address.
 *
 * Returns 0 only when `virt` is CONFIRMED to map ITSELF, Present + Writable
 * with User clear, so a caller may treat 0 as "safe to hand the frame back to
 * the PMM". -1 covers every other state -- still not present, present but
 * pointing at another frame, or present with permissions a reused frame cannot
 * carry -- and the frame must NOT be freed on any of them. A VA that was never
 * guarded is a no-op success when it already satisfies that predicate; unlike
 * the original implementation, the answer comes from reading the PTE rather
 * than from the mere absence of a table entry, and an unregistered VA is only
 * ever INSPECTED, never rewritten. */
int vmm_uninstall_guard_page(uintptr_t virt);

/* Name the registered guard page containing `fault_addr`, or NULL if that
 * address is not inside one. Non-blocking (try-lock): a failed acquire reports
 * NULL rather than a label that might belong to a different guard, so this is
 * safe from any fault context.
 *
 * Two callers. The #PF handler names the region on an ordinary guard hit. The
 * second is idt.c's #DF classifier, and it exists because a DOWNWARD kernel
 * stack overflow does not surface as #PF at all: crossing the guard faults at
 * an RSP that can no longer accept an exception frame, so #PF delivery
 * escalates to #DF, which runs on IST1 and reaches the generic abort path.
 * That path queries this function with CR2 -- the address of the #PF that
 * escalated -- rather than with the saved RSP, whose #DF value is not
 * architecturally reliable.
 *
 * WHAT THIS FUNCTION CANNOT ANSWER, because it bounds what the #DF classifier
 * may claim: a guard entry records an ADDRESS and a LABEL, not the extent of
 * the run it protects. So a hit says "this address is a guard", never "the
 * fault came from an overflow of that run" -- and CR2 can hold a residue from
 * an earlier RECOVERED #PF (the guarded kernel reads below). The classifier
 * therefore names a specific stack only where it can corroborate the hit
 * against a known run extent, which today is the BSP entry stack alone.
 * Extending the entry with the run extent is filed with the guard-entry
 * metadata work in the kernel-security-hardening TODO.
 *
 * Also keyed strictly on the address given: a frame large enough to move RSP
 * clear past the 4 KiB guard in one `sub` lands below it and is not matched.
 * Recursion and ordinary frame growth -- the shapes a guard page exists to
 * catch -- always land in it. */
const char *vmm_guard_page_label(uintptr_t fault_addr);

/* 1 when `virt` lies in a registered guard page that nothing maps. */
int vmm_guard_installed(uintptr_t virt);

/* Guard-table slots still available. Diagnostics + the saturation unit test;
 * a caller that merely wants to install a guard should call
 * vmm_install_guard_page() and check its return instead of pre-testing. */
uint32_t vmm_guard_pages_free(void);

/* Change protection flags on an already-mapped page.
 * Updates the PTE flags without changing the physical address.
 * Flushes the TLB entry. Returns 0 on success, -1 if page not mapped. */
int vmm_protect(uintptr_t virt, uint64_t new_flags);

/* Change protection on a range of pages (page-aligned addr, byte count).
 * Calls vmm_protect() for each page in the range.
 * Returns 0 on success, -1 if any page is not mapped. */
int vmm_protect_range(uintptr_t addr, uint64_t size, uint64_t new_flags);

/* W^X primitives (TODO-27 sec3): split-aware read-modify-write that preserves
 * other PTE flags. vmm_set_nx sets PTE.NX (range stays R/W but non-exec);
 * vmm_set_ro clears PTE.WRITABLE (range stays executable but read-only). Local
 * TLB flush only -- caller must be single-CPU. Return 0 / -1. */
int vmm_set_nx(uintptr_t virt, uint64_t size);
int vmm_set_ro(uintptr_t virt, uint64_t size);

/* PTE flag bits for the page at virt (0 if absent / unsplit huge). Read-only. */
uint64_t vmm_query_flags(uintptr_t virt);

/* Raw 4 KiB leaf PTE in kernel_pml4 (0 if absent/unmapped/huge). Serialized
 * under the VMM page-table lock so callers can distinguish an untouched
 * zero PTE from a non-present PAGE_NOACCESS / swapped PTE with a frame. */
uint64_t vmm_query_pte_raw(uintptr_t virt);

/* How many page-table levels kernel_pml4 still lacks to hold a 4 KiB leaf
 * at virt: 3 when no PDPT is there, 2 when no PD, 1 when no PT, 0 when the
 * PT exists. Read-only, under the VMM page-table lock. */
unsigned int vmm_missing_table_levels(uintptr_t virt);

/* Read raw PTE from the active CR3 under the VMM page-table lock (handles
 * 1 GiB / 2 MiB huge leaves identically to swap_read_pte). */
uint64_t vmm_read_active_pte(uintptr_t virt);

/* The same walk, also reporting the leaf's level: 1 for a 4 KiB PTE, 2 for a
 * 2 MiB and 3 for a 1 GiB leaf, 0 when nothing is mapped. Bit 7 is PAT in a
 * 4 KiB leaf and PS in a large one, so only the level tells them apart. */
uint64_t vmm_read_active_leaf(uintptr_t virt, uint32_t *level);

/* Conditionally replace a 4 KiB leaf PTE in the active CR3 under the VMM
 * page-table lock if it is present and maps `expected_phys`. Returns 0 on
 * success, -1 if absent, huge, or physical frame changed. */
int vmm_cas_active_pte(uintptr_t virt, uint64_t pte_val, uintptr_t expected_phys);

/* Conditionally replace an exact raw 4 KiB leaf PTE in the active CR3 under
 * the VMM page-table lock (e.g., swap-in replacing SWAP_ENCODE_PTE(slot) only
 * if unmap did not clear the marker concurrently). Returns 0 on match, -1
 * otherwise. */
int vmm_cas_active_pte_exact(uintptr_t virt, uint64_t expected_pte, uint64_t new_pte);

/* Conditionally replace a 4 KiB leaf PTE in the active CR3 under the VMM
 * page-table lock if all software-controlled bits (ignoring hardware Accessed
 * and Dirty bits) match `expected_pte`. When `actual_out` is non-NULL and the
 * compare fails, stores the observed raw PTE in `*actual_out`. Returns 0 on
 * match, -1 otherwise. */
int vmm_cas_active_pte_sw(uintptr_t virt, uint64_t expected_pte,
                          uint64_t new_pte, uint64_t *actual_out);

/* Atomically clear ONLY the hardware Accessed bit on the 4 KiB leaf for `virt`
 * in the active CR3 when it still maps `expected_phys`, preserving concurrent
 * hardware Dirty and software permission updates. */
void vmm_clear_active_accessed(uintptr_t virt, uintptr_t expected_phys);

/* Copy `len` bytes from virtual address `va` in the currently active CR3 into
 * `dst` without taking a page fault. Walks PML4/PDPT/PD/PT under the VMM
 * page-table lock (resolving 1 GiB / 2 MiB / 4 KiB leaves at their actual
 * page size) and copies through HHDM while holding the lock so concurrent
 * unmap cannot free or recycle a backing frame mid-copy.
 * Returns 0 on success, -1 if any byte in [va, va + len) is unmapped or
 * wraps the address space. */
int vmm_copy_active_nofault(uintptr_t va, void *dst, size_t len);

/* Apply NX policy: mark all non-text kernel pages as non-executable.
 * Call after vmm_init() and cpu_enable_nx(). */
void vmm_apply_nx_policy(void);

/* Map a single 1 GiB huge page at PDPT level (PS=1 on PDPTE).
 * Both virt and phys must be 1 GiB aligned. Requires CPU_FEATURE_PAGE1GB.
 * Returns 0 on success, -1 if not supported or misaligned.
 * Intel SDM Vol. 3A Section 4.5: PDPTE with PS=1 maps 1 GiB directly.
 *
 * WARNING: Only safe to call before SMP bringup (no IPI TLB shootdown).
 * Overwrites any existing PDPT entry; caller must ensure no dynamic
 * mappings (MMIO, guard pages, user pages) exist in the target GiB. */
int vmm_map_huge_1g(uintptr_t virt, uintptr_t phys, uint64_t flags);

/* Promote identity-mapped 2 MiB ranges to 1 GiB pages where possible.
 * Skips the first GiB (PDPT[0]) to preserve NX granularity for kernel text.
 * Falls back silently if CPU_FEATURE_PAGE1GB is not supported.
 * Call after vmm_init() and vmm_apply_nx_policy(). */
void vmm_promote_to_1g(void);

/* #PF triage helper -- build a STATUS_ACCESS_VIOLATION EXCEPTION_RECORD plus a
 * CONTROL/INTEGER CONTEXT describing a page fault. Pure and side-effect-free
 * (no logging, no locks, no allocation) so it is safe in fault context and
 * directly unit-testable: `ctx` is zeroed then filled from `frame`; `rec` gets
 * ExceptionCode = STATUS_ACCESS_VIOLATION, NumberParameters = 2, and the winnt.h
 * access-type / faulting-address pair decoded from `err_code`. */
void pf_build_access_violation(EXCEPTION_RECORD *rec, CONTEXT *ctx,
                               const struct interrupt_frame *frame,
                               uintptr_t fault_addr, uint64_t err_code);
