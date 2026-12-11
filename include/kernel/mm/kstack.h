/* kstack.h -- guarded kernel stacks at their direct-map address.
 *
 * Every kernel stack (task and thread kernel stacks, the BSP entry stack, the
 * IST stacks, each AP's kernel stack) comes from here. A stack is a physically
 * contiguous run of `pages` usable pages with one guard page below it, used
 * ONLY through the direct map (MM_HHDM_BASE + phys): its RSP, its TSS slot and
 * every saved frame hold that address, so nothing depends on the boot identity
 * map the identity teardown retires.
 *
 * The guard is the direct-map leaf of the lowest page, cleared and made
 * coherent on every online CPU before the stack is returned
 * (vmm_install_stack_guard). A downward overflow faults there, and the #PF and
 * #DF paths name it by its label.
 *
 * Callers hold no spinlock across kstack_alloc()/kstack_free(): both may run a
 * TLB shootdown (tlb.h). */
#ifndef KERNEL_MM_KSTACK_H
#define KERNEL_MM_KSTACK_H

#include "kernel/types.h"

#define KSTACK_PAGE_SIZE 4096u

/* Allocate `pages` usable pages plus the guard. Returns the direct-map address
 * of the LOWEST usable byte (the guard is the page below it), or 0 when no run
 * or no guard is available (logged). `label` names the guard in a fault report
 * and must outlive the stack (a string literal). */
uintptr_t kstack_alloc(uint32_t pages, const char *label);

/* Return a stack kstack_alloc() produced, with the same `pages`. Either way the
 * stack is no longer the caller's:
 *   KSTACK_FREED     every frame went back to the PMM (also for base == 0);
 *   KSTACK_DEFERRED  the guard's leaf could not be restored. The stack is kept
 *                    here, and each later kstack_alloc() tries one such stack.
 * -1: `base` is no stack to release (no guard, or already deferred). */
#define KSTACK_FREED    0
#define KSTACK_DEFERRED 1
int kstack_free(uintptr_t base, uint32_t pages);

/* Try the longest-waiting deferred stack again, if there is one. */
void kstack_retry_deferred(void);

#ifdef KERNEL_TESTS
int kstack_test_deferred(uintptr_t base);      /* 1 while `base` waits for a retry */
uintptr_t kstack_test_first_deferred(void);    /* the next to be tried, or 0 */
/* Between these the calling thread alone retries deferred stacks, and is recorded:
 * the last stack it took, the last it released (freed or deferred), and the
 * frames that went back to the PMM since they were last asked for. */
void kstack_test_begin(void);
void kstack_test_end(void);
uintptr_t kstack_test_taken(void);
uintptr_t kstack_test_released(void);
uint64_t kstack_test_frames(void);
#endif

/* One past the highest usable byte: the initial RSP. */
static inline uintptr_t kstack_top(uintptr_t base, uint32_t pages)
{
    return base + (uintptr_t)pages * KSTACK_PAGE_SIZE;
}

/* Is `addr` inside a direct-map stack's guard page or usable run? True for
 * any direct-map address, so it answers "was this stack made by kstack_alloc"
 * for a base the caller already knows is a stack base. */
int kstack_is_direct_map(uintptr_t addr);

#endif /* KERNEL_MM_KSTACK_H */
