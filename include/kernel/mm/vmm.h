/* ============================================================================
 * vmm.h -- Virtual Memory Manager (x86-64 4-level paging)
 *
 * Manages the kernel's PML4 page tables. Provides fine-grained 4 KiB
 * page mapping on top of the loader's kernel and direct-map tables.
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
/* OS-available bit 9: a page table user_vm.c made for a process's private
 * memory, so a table something else put in that range is told apart. */
#define VMM_FLAG_PT_OWNED   (1ULL << 9)
/* OS-available bit 10: the process's own frame. It is freed with the root and
 * copied by a fork; a page without it (a section view, KUSER_SHARED_DATA) is
 * neither. */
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
 * a pointer, so the walks need no identity map. HARD-ERRORS on a translation failure (mm_phys_to_hhdm() returns
 * NULL for phys 0 or phys >= 64 TiB): until Phase 0 retires the identity map a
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
/* The calling thread's next restore of a guard's leaf fails: vmm_uninstall_stack_guard(), or the
 * failed-round rollback of vmm_install_stack_guard(). Both hold a spinlock, so
 * vmm_map_fail_next() is inert there. */
void     vmm_test_stack_guard_restore_fail_next(void);
int      vmm_test_stack_guard_restore_fail_none(void);  /* disarm: 1 when it had not fired */
uint64_t vmm_map_fail_injections_triggered(void);
void     vmm_map_fail_task_filter_set(uint32_t task_pid);
void     vmm_map_fail_task_filter_clear(void);
void     vmm_map_fail_max_injections_set(uint32_t max);
void     vmm_map_fail_max_injections_clear(void);
uint32_t vmm_map_fail_fired_counter(void);
#endif /* KERNEL_TESTS */

/* Map a single 4 KiB page: virtual address to physical address with flags. A
 * user address (below MM_USER_END) is mapped in the root this CPU runs on, as
 * in every function here that takes no root; any other in the kernel's upper
 * half, which every root shares. -1: no memory for a table, a huge page in the
 * way, VMM_FLAG_USER in the kernel half, or a kernel address outside the
 * windows vmm_init() made. The leaf's old frame, if any, is the caller's. */
int vmm_map_page(uintptr_t virt, uintptr_t phys, uint64_t flags);

/* Unmap a single 4 KiB page. If free_frame is non-zero, returns the frame to PMM */
void vmm_unmap_page(uintptr_t virt, int free_frame);

/* Free the page tables above `virt` that are empty now. Nothing below 4 GiB or
 * in the kernel half. */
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

/* Flush the entire TLB by reloading CR3 */
void vmm_flush_tlb_all(void);

/* A process's page-table root: the kernel's upper half, shared and for ring 0
 * only, and an empty lower half. Returns its physical address, or 0. */
uintptr_t vmm_create_user_pml4(void);

/* 1 if any page of [start, start + size) is mapped or holds a frame (its VA in
 * *first_va_out when non-NULL), 0 if none. */
int  vmm_range_has_any_pte(uintptr_t start, uint64_t size, uintptr_t *first_va_out);

/* The highest `size` bytes of [low, high) in the root's lower half with nothing
 * mapped in them, or 0. All are page-aligned. Each page table is found once. */
uintptr_t vmm_user_free_below(uintptr_t root, uintptr_t low, uintptr_t high, uint64_t size);
/* Unmap [start, start + size), skipping what no table covers. */
void vmm_unmap_range_sparse(uintptr_t start, uint64_t size, int free_frames);

/* Map `phys` at the user address `virt` of `root`, with the leaf bits `bits`:
 * VMM_FLAG_USER and the protection, with VMM_FLAG_PAGE_OWNED when the frame
 * becomes the process's. 0, or -1: no memory for a table, not a user address,
 * or something is mapped there; the frame is then still the caller's. */
int vmm_map_user_leaf(uintptr_t root, uintptr_t virt, uintptr_t phys, uint64_t bits);

/* The same for `pages` pages whose frames follow one another: all of them, or
 * none and -1. */
int vmm_map_user_range(uintptr_t root, uintptr_t va, uintptr_t phys, uint64_t pages, uint64_t bits);

/* Make the tables down to the page directory of `virt` in `root`. 0 or -1. */
int vmm_make_user_pd(uintptr_t root, uintptr_t virt);

/* Map pages of the root's own over [va, end), with `bits`: zeroed, or each
 * written whole by `fill`. 0, or -1 for no memory or a page already there: what
 * was mapped is the root's, freed with it. No one else may map in the root. */
int vmm_fill_user_pages(uintptr_t root, uintptr_t va, uintptr_t end, uint64_t bits,
                        void (*fill)(void *page, uint64_t index, void *arg), void *arg);

/* Give `dst` a copy of every page `src` owns, at the same address and with the
 * same protection, but none in [skip, skip_end). 0, or -1 for no memory: what
 * was copied is `dst`'s, freed with it. Nothing may run in either root. */
int vmm_copy_user_pages(uintptr_t src, uintptr_t dst, uintptr_t skip, uintptr_t skip_end);

/* Zero `phys` and map it at `virt` as the process's own read-write page, no
 * execute. Fails as vmm_map_user_leaf() does. */
int vmm_map_user_page(uintptr_t cr3, uintptr_t virt, uintptr_t phys);

/* Unmap a user page of `cr3`. Frees its frame when the process owns it; a
 * shared one (a section's) only loses this view. */
void vmm_unmap_user_page(uintptr_t cr3, uintptr_t virt);

/* The same for `pages` pages from `va`, some of which may not be there. */
void vmm_unmap_user_range(uintptr_t root, uintptr_t va, uint64_t pages);

/* What ring 3 reaches at `virt` in the root `pml4_phys`: 1 with the 4 KiB
 * frame in *phys and the leaf's VMM_FLAG_WRITABLE / VMM_FLAG_NX bits in *prot,
 * or 0 when the page is absent, huge, or supervisor-only at any level. Reads
 * the tables through the direct map; the root need not be the loaded one. */
int vmm_user_leaf(uintptr_t pml4_phys, uintptr_t virt, uintptr_t *phys, uint64_t *prot);

/* Whether ring 3 could be let at [va, va + len) in the root pml4_phys: every
 * page that is present carries the User bit at all levels. An absent page is
 * allowed, since the access itself faults and the fault decides. The kernel
 * asks before it reads or writes for a caller: ring 0 is not stopped by the
 * User bit. */
int vmm_user_range_ok(uintptr_t pml4_phys, uintptr_t va, uint64_t len);
/* The same, in the root this CPU runs on. */
int vmm_caller_range_ok(uintptr_t va, uint64_t len);

/* Free a process's root: its tables and every page it owns. No CPU may run on
 * it. */
void vmm_destroy_user_pml4(uintptr_t pml4_phys);

/* The root this CPU runs on. */
uintptr_t vmm_active_root(void);

/* Return the kernel PML4 physical address (for kernel tasks). */
uintptr_t vmm_get_kernel_cr3(void);

/* Map device MMIO as Uncacheable (PCD=1 + PWT=1).
 * phys_base must be page-aligned.  Returns UC-mapped virtual address,
 * or NULL on failure.  Uses a bump allocator in the MMIO window (MM_MMIO_BASE). */
void *vmm_map_mmio_uc(uint64_t phys_base, uint32_t size);

/* Map device MMIO as Write-Combining (PWT=1, PCD=0 -> PAT entry 1 = WC).
 * Requires PAT MSR to have WC at entry 1 (programmed in boot_phase0).
 * phys_base must be page-aligned.  Returns WC-mapped virtual address,
 * or NULL on failure.  Uses same bump allocator as vmm_map_mmio_uc(). */
void *vmm_map_mmio_wc(uint64_t phys_base, uint32_t size);

/* Unmap a previous vmm_map_mmio_uc()/wc() mapping. Does NOT free physical frames. */
void vmm_unmap_mmio(void *virt, uint32_t size);

/* Split a 2 MiB huge page into 512 x 4 KiB pages mapping the same frames.
 * Idempotent: returns 0 if already split. Required before unmapping an
 * individual 4 KiB page of the direct map. */
int vmm_split_huge_page(uintptr_t virt);

/* 1 until vmm_retire_identity_map(): the loader's identity map of the first
 * 4 GiB is still in the kernel root. */
int vmm_identity_live(void);

/* Take the loader's identity map of the first 4 GiB out of the kernel root.
 * Once, on the BSP, at the end of Phase 0: after it every kernel access goes
 * through the direct map, the MMIO window or the image. The 2 MiB user image
 * window keeps its entry, which processes fill at its physical address. */
void vmm_retire_identity_map(void);

/* The kernel pointer to [phys, phys + len) of RAM the loader handed over (a
 * payload, the TPM event log): the identity map while it lives, the direct map
 * after it, or NULL when neither maps every byte. Not for device registers. */
void *vmm_ram_ptr(uint64_t phys, uint64_t len);

/* The first physical address past what a CPU with `bits` address bits reaches.
 * 0 (the CPU does not say) is 36, the architectural fallback. */
uint64_t vmm_phys_limit(uint32_t bits);

/* A mapping of physical memory the direct map does not hold (a firmware table
 * in reserved memory, a fixed low page), in the MMIO window, no-execute and
 * kept for the life of the boot; a repeated request returns the same one.
 * Needs vmm_init(). NULL on failure. */
const void *vmm_phys_view_ro(uint64_t phys, uint64_t len);
void *vmm_phys_view_rw(uint64_t phys, uint64_t len);

/* The firmware root: the page table UEFI runtime services run on. The kernel's
 * upper half, plus `phys` pages mapped at their own addresses below it.
 * create: the root's physical address, or 0. map: 0 or -1 (no memory).
 * restrict: add and remove leaf flags over a mapped range; -1 when a page of
 * it is not mapped (pages before it are already changed). query: the leaf at
 * `va`, or 0. Nothing here flushes: change a root only while no CPU runs on
 * it. destroy frees the root and its low tables. */
uintptr_t vmm_fw_root_create(void);
int vmm_fw_root_map(uintptr_t root, uint64_t phys, uint64_t pages, uint64_t flags);
int vmm_fw_root_restrict(uintptr_t root, uint64_t phys, uint64_t bytes, uint64_t set, uint64_t clear);
uint64_t vmm_fw_root_query(uintptr_t root, uint64_t va);
void vmm_fw_root_destroy(uintptr_t root);

/* Capacity of the guard-page table. Sized for the worst case a running system
 * can demand, because an install that cannot be recorded is an install that
 * must be REFUSED (see vmm_install_stack_guard): every task holds a guard under
 * its live kernel stack, a task mid-exec holds a SECOND under the parked stack
 * it has not released yet, and every user thread holds one under its own
 * per-thread kernel stack -- so the ceiling is TASK_MAX * (THREAD_MAX + 2),
 * plus headroom for the fixed guards (heap end, IST stacks, AP stacks, user
 * ELF range). task.c pins that relation with a _Static_assert, so growing
 * TASK_MAX or THREAD_MAX without resizing the table fails the build. */
#define VMM_MAX_GUARD_PAGES 672

/* vmm_install_stack_guard() results. Every failure leaves the mapping INTACT,
 * the checks running before any PTE is touched, but they differ in whether the
 * underlying frame is still USABLE, which the caller's rollback depends on. */
#define VMM_GUARD_OK           0    /* guarded */
#define VMM_GUARD_UNAVAILABLE (-1)  /* table full or split failed; frame is fine */
#define VMM_GUARD_VA_UNSAFE   (-2)  /* frame is NOT PMM-safe -- see below */
#define VMM_GUARD_KEPT        (-3)  /* guard stays registered, frame NOT PMM-safe until released */

/* Install a guard page: reserve a table slot, split the huge page holding `va`
 * and clear that one leaf, so the page fault handler can name the region on a
 * hit (panic_screen shows the label instead of a generic "PAGE_FAULT"). It
 * guards a kernel stack or the heap end, both used at direct-map addresses.
 *
 * `va` must map `frame` writable: VMM_GUARD_VA_UNSAFE otherwise, and the frame
 * must then be kept out of the PMM, because its next owner would write through
 * a direct-map address that maps nothing, another frame, or a read-only page.
 * An acknowledged TLB shootdown makes the clear coherent on every online CPU
 * before this returns; VMM_GUARD_UNAVAILABLE covers a full table, a failed
 * split and a shootdown that timed out, each leaving the mapping as it was.
 * VMM_GUARD_KEPT: the shootdown failed and so did putting the leaf back, so
 * the guard stands; vmm_uninstall_stack_guard() releases it later.
 * The cleared leaf is recorded so vmm_uninstall_stack_guard() can rewrite it
 * exactly. */
int vmm_install_stack_guard(uintptr_t va, uintptr_t frame, const char *label);

/* Reverse of vmm_install_stack_guard(): rewrite the recorded leaf mapping `va`
 * to `frame` and retire the registration. 0 only when the leaf reads back
 * present and writable at `frame`. VMM_GUARD_KEPT: the guard is still registered
 * and a later call may release it. -1: no such guard. On either the frame must
 * not go back to the PMM. */
int vmm_uninstall_stack_guard(uintptr_t va, uintptr_t frame);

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
 * vmm_install_stack_guard() and check its return instead of pre-testing. */
uint32_t vmm_guard_pages_free(void);

/* POSIX-compatible memory protection flags (token-identical to mmap.h). */
#ifndef PROT_NONE
#define PROT_NONE   0x00
#define PROT_READ   0x01
#define PROT_WRITE  0x02
#define PROT_EXEC   0x04
#endif

/* Translate POSIX PROT_* mask to VMM_FLAG_* bits for user mappings.
 * Returns 0 on success, -1 if unknown protection bits are set. */
int vmm_prot_to_flags(uint32_t prot, uint64_t *out_flags);

/* Change protection flags on an already-mapped page.
 * Updates the PTE flags without changing the physical address, flushes the
 * local TLB and executes an SMP TLB shootdown (rolling back on failure).
 * Returns 0 on success, -1 if page not mapped or shootdown failed. */
int vmm_protect(uintptr_t virt, uint64_t new_flags);

/* Change protection on a range of pages (page-aligned addr, byte count).
 * Validates every page before mutating any PTE, executes one batched SMP
 * TLB shootdown, and rolls back all modified PTEs if shootdown fails.
 * Returns 0 on success, -1 if any page is unmapped/swapped or shootdown failed. */
int vmm_protect_range(uintptr_t addr, uint64_t size, uint64_t new_flags);

/* Like vmm_protect_range(), but skips unmapped (zero) leaf PTEs instead of
 * failing. Used by PE image protection to update all already-backed pages in a
 * range atomically with one batched SMP TLB shootdown and bounded rollback. */
int vmm_protect_present_range(uintptr_t addr, uint64_t size, uint64_t new_flags);

/* W^X primitives (TODO-27 sec3): split-aware read-modify-write that preserves
 * other PTE flags. vmm_set_nx sets PTE.NX (range stays R/W but non-exec);
 * vmm_set_ro clears PTE.WRITABLE (range stays executable but read-only). Local
 * TLB flush only -- caller must be single-CPU. Return 0 / -1. */
int vmm_set_nx(uintptr_t virt, uint64_t size);
int vmm_set_ro(uintptr_t virt, uint64_t size);

/* PTE flag bits for the page at virt (0 if absent / unsplit huge). Read-only. */
uint64_t vmm_query_flags(uintptr_t virt);

/* Raw 4 KiB leaf PTE of virt (0 if absent/unmapped/huge). Serialized
 * under the VMM page-table lock so callers can distinguish an untouched
 * zero PTE from a non-present PAGE_NOACCESS / swapped PTE with a frame. */
uint64_t vmm_query_pte_raw(uintptr_t virt);

/* Root-aware raw leaf PTE query: walks `pml4_phys` under s_vmm_pt_lock and
 * returns the leaf PTE (including non-present PAGE_NOACCESS leaves with a
 * retained physical frame) or 0 if no leaf exists. */
uint64_t vmm_query_pte_raw_in(uintptr_t pml4_phys, uintptr_t virt);

/* Advance from `start` up to `end` across pages whose effective protection
 * matches `want_prot` (using `absent_prot` for absent/unbacked leaf PTEs).
 * Walks page-table chunks and skips absent subtrees in O(1) when
 * `absent_prot == want_prot`. Returns the first page VA < end that mismatches,
 * or `end` if the entire range matches. */
uintptr_t vmm_scan_prot_match_in(uintptr_t pml4_phys, uintptr_t start,
                                 uintptr_t end, uint64_t want_prot,
                                 uint64_t absent_prot);

/* The first page in [start, end) of `pml4_phys` whose leaf entry is not zero
 * (mapped, PAGE_NOACCESS with a frame kept, or swapped out), or `end` when
 * there is none. Absent tables are skipped whole, so a free extent of any size
 * is found in time proportional to the tables that exist. */
uintptr_t vmm_next_used_in(uintptr_t pml4_phys, uintptr_t start, uintptr_t end);

/* Whether a user fault at fault_addr is in the guard page of the faulting
 * thread's stack: the page below its own stack (thread_stack, 0 for the main
 * thread), else below the process's main stack (task_stack). The page fault
 * handler raises EXCEPTION_STACK_OVERFLOW for it. */
int pf_hits_user_stack_guard(uintptr_t thread_stack, uintptr_t task_stack, uintptr_t fault_addr);

/* How many page-table levels are missing to hold a 4 KiB leaf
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

/* #PF triage helper -- build a STATUS_ACCESS_VIOLATION EXCEPTION_RECORD plus a
 * CONTROL/INTEGER CONTEXT describing a page fault. Pure and side-effect-free
 * (no logging, no locks, no allocation) so it is safe in fault context and
 * directly unit-testable: `ctx` is zeroed then filled from `frame`; `rec` gets
 * ExceptionCode = STATUS_ACCESS_VIOLATION, NumberParameters = 2, and the winnt.h
 * access-type / faulting-address pair decoded from `err_code`. */
void pf_build_access_violation(EXCEPTION_RECORD *rec, CONTEXT *ctx,
                               const struct interrupt_frame *frame,
                               uintptr_t fault_addr, uint64_t err_code);
