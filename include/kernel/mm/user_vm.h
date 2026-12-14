/* ============================================================================
 * user_vm.h -- private virtual memory of one process (USER_VM_BASE..LIMIT)
 *
 * What NtAllocateVirtualMemory and its siblings act on. A page belongs to one
 * process: it is mapped only in that process's root, and vmm_destroy_user_pml4() frees what is left of it.
 *
 * A list of allocations per root says what is taken. A leaf in one is
 *   0                              reserved
 *   PRESENT|USER|PAGE_OWNED+frame  committed
 *   PAGE_OWNED+frame               committed, PAGE_NOACCESS
 *
 * Every function takes the root's physical address; 0 and the kernel root are
 * refused (USER_VM_RANGE). Thread context only: they take a mutex.
 * ============================================================================ */

#ifndef KERNEL_MM_USER_VM_H
#define KERNEL_MM_USER_VM_H

#include "kernel/types.h"

#define USER_VM_OK             0
#define USER_VM_NOMEM        (-1)
#define USER_VM_RANGE        (-2)   /* outside the range, or not a process root */
#define USER_VM_CONFLICT     (-3)   /* a page is already taken */
#define USER_VM_NOT_OWNED    (-4)   /* not allocated, or not an allocation's base */
#define USER_VM_NOT_COMMITTED (-5)
#define USER_VM_STALE        (-6)   /* a CPU did not acknowledge the flush */
#define USER_VM_UNTOLD       (-7)   /* the caller could not be told the old protection */

/* Page protection: these VMM_FLAG_* bits; 0 is PAGE_NOACCESS. */
#define USER_VM_PROT_MASK (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_NX)

/* Windows' allocation granularity: where a reservation may start. */
#define USER_VM_GRANULE  0x10000ULL

/* Reserve `pages` at *base, or where they fit when *base is 0 (*base receives
 * the address); `commit` backs them with zeroed frames too. All or nothing.
 * `alloc_protect` is the caller's own code for the protection it asked for (the
 * NT layer's PAGE_* value, which `prot` cannot hold: PAGE_EXECUTE and
 * PAGE_EXECUTE_READ map to the same bits), kept with the allocation and given
 * back by user_vm_query(); 0 when the caller has none. */
int user_vm_reserve(uintptr_t root, uintptr_t *base, uint64_t pages, int commit, uint64_t prot,
                    uint32_t alloc_protect);
/* This and the calls below take a range inside one allocation. Back every page
 * of it; pages that are already committed stay as they are. All or nothing. */
int user_vm_commit(uintptr_t root, uintptr_t base, uint64_t pages, uint64_t prot);
/* Give the frames back and keep the reservation, or give the range back. *pages
 * 0: the whole allocation that starts at base (USER_VM_NOT_OWNED when none
 * does); *pages receives its size. */
int user_vm_decommit(uintptr_t root, uintptr_t base, uint64_t *pages);
int user_vm_release(uintptr_t root, uintptr_t base, uint64_t *pages);
/* Change the protection of committed pages; *old_prot is the first page's. */
int user_vm_protect(uintptr_t root, uintptr_t base, uint64_t pages, uint64_t prot, uint64_t *old_prot);
/* The same, and `tell` hands the old protection on once the change is known to
 * be allowed and before it is made: non-zero stops it. Called with the mutex
 * held, so it may not act on this root's memory. */
int user_vm_protect_tell(uintptr_t root, uintptr_t base, uint64_t pages, uint64_t prot,
                         int (*tell)(void *ctx, uint64_t old_prot), void *ctx);

struct user_vm_info {
    uintptr_t base;         /* the page asked about */
    uintptr_t alloc_base;   /* first page of its allocation; 0 when free */
    uint64_t  pages;        /* run of pages in the same state from `base` */
    int       reserved;     /* allocated */
    int       committed;
    uint64_t  prot;         /* committed: its protection */
    uint32_t  alloc_protect; /* reserved: user_vm_reserve()'s alloc_protect, kept as it was */
};
int user_vm_query(uintptr_t root, uintptr_t va, struct user_vm_info *out);

/* Keep root's memory as it is until user_vm_drop(): its mutex, taken. NULL for
 * a root that has none. A fork holds its own from before it owns anything,
 * since this may yield. */
struct vm_space;
struct vm_space *user_vm_hold(uintptr_t root);
void user_vm_drop(struct vm_space *s);
/* Copy every allocation of the held `from` into the fresh root `dst`. Does not
 * yield. On failure the caller destroys `dst`. */
int user_vm_fork(const struct vm_space *from, uintptr_t dst);
/* The root is being destroyed, and no thread of its process is left: drop its
 * list. The pages go with the tables. */
void user_vm_root_gone(uintptr_t root);

#ifdef KERNEL_TESTS
/* The frame request after `frames - 1` more fails; 0 clears it. */
/* The page-table entry of va. */
uint64_t *user_vm_test_leaf(uintptr_t root, uintptr_t va);
/* How many regions one frame of a process's list holds. */
uint32_t user_vm_test_capacity(uint32_t frames); /* regions `frames` frames hold */
void user_vm_test_fail_after(uint32_t frames);
#endif

#endif /* KERNEL_MM_USER_VM_H */
