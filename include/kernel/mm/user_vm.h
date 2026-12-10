/* ============================================================================
 * user_vm.h -- private virtual memory of one process (USER_VM_BASE..LIMIT)
 *
 * What NtAllocateVirtualMemory and its siblings act on. A page belongs to one
 * process: it is mapped only in that process's root, below a page directory no
 * other root shares, and vmm_destroy_user_pml4() frees what is left of it.
 *
 * The page tables are the only record. A leaf in the range is
 *   0                              free
 *   PAGE_OWNED, no frame           reserved
 *   PRESENT|USER|PAGE_OWNED+frame  committed
 *   PAGE_OWNED+frame               committed, PAGE_NOACCESS
 *   PAGE_OWNED|VM_GOING+frame      being freed: no CPU may still map the frame
 * and VM_START marks the first page of an allocation.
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

/* Page protection: these VMM_FLAG_* bits; 0 is PAGE_NOACCESS. */
#define USER_VM_PROT_MASK (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_NX)

/* Windows' allocation granularity: where a reservation may start. */
#define USER_VM_GRANULE  0x10000ULL

/* Reserve `pages` at *base, or where they fit when *base is 0 (*base receives
 * the address). All or nothing. */
#define USER_VM_COMMIT    1     /* back them with zeroed frames too */
#define USER_VM_TOP_DOWN  2     /* where *base is 0: the highest place */
int user_vm_reserve(uintptr_t root, uintptr_t *base, uint64_t pages, int how, uint64_t prot);
/* Back every page of a range that is already allocated; pages that are
 * already committed keep their content. All or nothing. */
int user_vm_commit(uintptr_t root, uintptr_t base, uint64_t pages, uint64_t prot);
/* Give the frames back and keep the reservation. */
int user_vm_decommit(uintptr_t root, uintptr_t base, uint64_t pages);
/* Give the range back. *pages 0: the whole allocation that starts at base
 * (USER_VM_NOT_OWNED when none does); *pages receives its size. */
int user_vm_release(uintptr_t root, uintptr_t base, uint64_t *pages);
/* Change the protection of committed pages; *old_prot is the first page's. */
int user_vm_protect(uintptr_t root, uintptr_t base, uint64_t pages, uint64_t prot, uint64_t *old_prot);

struct user_vm_info {
    uintptr_t base;         /* the page asked about */
    uintptr_t alloc_base;   /* first page of its allocation; 0 when free */
    uint64_t  pages;        /* run of pages in the same state from `base` */
    int       reserved;     /* allocated */
    int       committed;
    uint64_t  prot;         /* committed: its protection */
    uint64_t  alloc_prot;   /* allocated: the protection it was made with */
};
int user_vm_query(uintptr_t root, uintptr_t va, struct user_vm_info *out);

/* Copy every allocation of `src` into the fresh root `dst` (fork). Takes no
 * mutex, so it never yields. On failure the caller destroys `dst`. */
int user_vm_fork(uintptr_t src, uintptr_t dst);
/* Release everything (exec replaces the process image). USER_VM_STALE: a CPU
 * may still reach the old memory, so the process must not go on. */
int user_vm_release_all(uintptr_t root);
/* A frame was just made a root: forget what an earlier root in it left behind.
 * Takes no mutex. */
void user_vm_root_gone(uintptr_t root);

#ifdef KERNEL_TESTS
/* The frame request after `frames - 1` more fails; 0 clears it. */
void user_vm_test_fail_after(uint32_t frames);
#endif

#endif /* KERNEL_MM_USER_VM_H */
