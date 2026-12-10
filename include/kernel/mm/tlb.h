/* tlb.h -- cross-CPU TLB shootdown.
 *
 * A change to a kernel mapping that removes or narrows a translation (a leaf
 * cleared, a huge page split, a permission dropped) is only complete once no
 * CPU can still use the old translation. A local invlpg covers this CPU only;
 * tlb_shootdown() covers every online CPU and returns only when each one has
 * acknowledged the flush.
 *
 * Contract for callers:
 *   - Call AFTER the page-table store, never before: a CPU that flushes before
 *     the store can reload the old translation.
 *   - Hold no spinlock that another CPU might spin on with interrupts off. A
 *     target only acknowledges from its interrupt handler (or while it waits
 *     for the shootdown lock itself), so a target spinning on a lock the caller
 *     holds would never acknowledge and the round would time out.
 *   - A widening change (not-present to present) needs no shootdown: x86 does
 *     not cache not-present translations.
 *
 * Target set. The online mask, read once AFTER a full barrier that follows the
 * caller's page-table store. An AP flushes its whole TLB right after it
 * observes its ONLINE verdict (ap_entry), and the BSP sets the mask bit before
 * that verdict, so for any CPU missing from the snapshot the flush happens after
 * the store: it cannot hold the old translation. Only the panic path ever
 * clears a mask bit, and nothing shoots down after a panic.
 *
 * PCID is enabled but every root uses PCID 0, and no mapping carries the
 * global bit, so invlpg and a CR3 reload reach every cached translation.
 *
 * Owner: 03-memory-concurrency/TODO-07-smp-phase2 section 2 (the primitive);
 * first consumer: the kernel stack guards. */
#ifndef KERNEL_MM_TLB_H
#define KERNEL_MM_TLB_H

#include "kernel/types.h"

/* How long an initiator waits for every target to acknowledge. Generous on
 * purpose: a target masks interrupts for whole serial lines (klog busy-waits on
 * the UART), and a refused shootdown fails the caller's allocation. */
#define TLB_SHOOTDOWN_TIMEOUT_MS  2000u

/* Ranges longer than this many pages are flushed with a CR3 reload instead of
 * one invlpg per page. */
#define TLB_SHOOTDOWN_FULL_FLUSH_PAGES  32u

/* Register the IPI handler. Called once on the BSP from smp_init(), before any
 * AP can come online; idempotent. */
void tlb_shootdown_init(void);

/* Invalidate [va, va + pages * 4 KiB) on this CPU and on every other online
 * CPU. 0 on success; -1 when a target did not acknowledge within
 * TLB_SHOOTDOWN_TIMEOUT_MS (logged). On -1 the caller must treat the change as
 * not yet coherent: undo it or keep the resource it protects out of use. */
int tlb_shootdown(uintptr_t va, uint32_t pages);

/* A round's deadline in TSC ticks: `mono_hz` when it is known, else the
 * loader's plausible calibration, else the slowest supported. Pure. */
uint64_t tlb_timeout_ticks(uint64_t mono_hz, uint64_t loader_hz);

/* Serve any request pending for this CPU. The IPI handler calls it; so does a
 * CPU waiting for the shootdown lock with interrupts off. Safe in any context. */
void tlb_shootdown_service(void);

/* Flush every non-global translation on this CPU (CR3 reload). */
void tlb_flush_local_all(void);

#ifdef KERNEL_TESTS
/* Rounds completed and IPI-served requests, for the unit test. */
uint64_t tlb_test_rounds(void);
uint64_t tlb_test_served(void);
/* Run fn(arg) on CPU `cpu` inside its shootdown service, after the flush and
 * before the acknowledgement, so the initiator's tlb_shootdown() returns only
 * once it has run there. fn NULL clears it. Lets a test read a VA on another
 * CPU to warm its translation and to see what that CPU now resolves. */
void tlb_test_set_remote_probe(uint32_t cpu, void (*fn)(void *), void *arg);
/* The next tlb_shootdown() this CPU starts flushes locally and then
 * returns -1, as a round no CPU acknowledged would. */
void tlb_test_fail_next(void);
#endif

#endif /* KERNEL_MM_TLB_H */
