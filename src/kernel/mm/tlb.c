/* tlb.c -- cross-CPU TLB shootdown (see include/kernel/mm/tlb.h).
 *
 * ARCH: x86-64 -- will move to arch/ with the rest of the paging code.
 *
 * One round is in flight at a time, serialized by s_tlb_lock. A round is a
 * GENERATION: the initiator publishes the range, then stores the generation
 * into each target's request word; a target that sees request != ack flushes
 * the published range and stores the generation it served into its ack word.
 * The initiator waits for ack == generation on every target.
 *
 * Generations, not a shared counter, because a round can time out. A target
 * that answers late must not be counted toward the NEXT round: with a counter
 * its late decrement would complete a round some other CPU never flushed. With
 * generations a late ack names the old round and is ignored, and the target
 * still sees the new request (request != ack) and serves it.
 *
 * Ordering. Range stores are published before the request store (release);
 * a target reads the range after it acquire-loads the request, so it always
 * flushes the range of the generation it acknowledges or a later one. A later
 * one can only be written after this round finished or timed out, so the ack
 * never vouches for a range the target did not flush. */

#include "kernel/mm/tlb.h"
#include "kernel/smp.h"
#include "kernel/idt.h"
#include "kernel/vectors.h"
#include "kernel/klog.h"
#include "kernel/drivers/lapic.h"
#include "kernel/sched/spinlock.h"
#include "kernel/time/mono_clock.h"

#define TLB_PAGE_SIZE 4096u

static spinlock_t s_tlb_lock = SPINLOCK_INIT;
static uintptr_t  s_tlb_va;              /* range of the current round */
static uint32_t   s_tlb_pages;
static uint64_t   s_tlb_gen;             /* last generation issued (lock-held) */
static uint64_t   s_tlb_req[MAX_CPUS];   /* generation requested of each CPU */
static uint64_t   s_tlb_ack[MAX_CPUS];   /* generation each CPU last served */
static int        s_tlb_ready;
static uint32_t   s_tlb_owed;            /* a round went unanswered: the next one flushes everything */

#ifdef KERNEL_TESTS
static uint64_t s_tlb_rounds;
static uint64_t s_tlb_served;
static void   (*s_tlb_probe_fn)(void *);   /* published last (release) */
static void    *s_tlb_probe_arg;
static uint32_t s_tlb_probe_cpu;
static uint32_t s_tlb_probe_busy;           /* set while the probe's CPU may be in it */
static uint32_t s_tlb_short_cpu;            /* CPU + 1 whose next round waits s_tlb_short_us */
static uint32_t s_tlb_short_us;
static uint32_t s_tlb_fail_next;            /* CPU + 1 whose next rounds report failure */
static uint32_t s_tlb_fail_rounds;          /* how many, that CPU's own to write */
#endif

static inline uint64_t tlb_read_cr3(void)
{
    uint64_t v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

void tlb_flush_local_all(void)
{
    __asm__ volatile("mov %0, %%cr3" : : "r"(tlb_read_cr3()) : "memory");
}

static void tlb_flush_local_range(uintptr_t va, uint32_t pages)
{
    uint32_t i;

    if (pages > TLB_SHOOTDOWN_FULL_FLUSH_PAGES) {
        tlb_flush_local_all();
        return;
    }
    /* invlpg also drops every paging-structure cache entry for the current
     * PCID, so the stale huge-page PDE a split leaves behind goes with it. */
    for (i = 0; i < pages; i++)
        __asm__ volatile("invlpg (%0)"
                         : : "r"(va + (uintptr_t)i * TLB_PAGE_SIZE) : "memory");
}

void tlb_shootdown_service(void)
{
    uint32_t me = smp_cpu_id();
    uint64_t gen;

    if (me >= MAX_CPUS)
        return;
    gen = __atomic_load_n(&s_tlb_req[me], __ATOMIC_ACQUIRE);
    if (gen == __atomic_load_n(&s_tlb_ack[me], __ATOMIC_RELAXED))
        return;
    tlb_flush_local_range(__atomic_load_n(&s_tlb_va, __ATOMIC_RELAXED),
                          __atomic_load_n(&s_tlb_pages, __ATOMIC_RELAXED));
#ifdef KERNEL_TESTS
    {
        /* The probe's CPU alone, and only while one is set. It counts itself
         * in and then reads the probe again, in one order with the clear
         * below: either the clear sees the count or this sees the clear. */
        if (__atomic_load_n(&s_tlb_probe_fn, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&s_tlb_probe_cpu, __ATOMIC_RELAXED) == me) {
            void (*fn)(void *);

            __atomic_fetch_add(&s_tlb_probe_busy, 1u, __ATOMIC_SEQ_CST);
            fn = __atomic_load_n(&s_tlb_probe_fn, __ATOMIC_SEQ_CST);
            if (fn && __atomic_load_n(&s_tlb_probe_cpu, __ATOMIC_RELAXED) == me)
                fn(s_tlb_probe_arg);
            __atomic_fetch_sub(&s_tlb_probe_busy, 1u, __ATOMIC_SEQ_CST);
        }
    }
#endif
    __atomic_store_n(&s_tlb_ack[me], gen, __ATOMIC_RELEASE);
#ifdef KERNEL_TESTS
    __atomic_fetch_add(&s_tlb_served, 1u, __ATOMIC_RELAXED);
#endif
}

static uint64_t tlb_ipi_handler(struct interrupt_frame *frame)
{
    tlb_shootdown_service();
    lapic_eoi();
    return (uint64_t)frame;
}

void tlb_shootdown_init(void)
{
    if (__atomic_load_n(&s_tlb_ready, __ATOMIC_ACQUIRE))
        return;
    idt_register_handler(VECTOR_IPI_TLB_SHOOTDOWN, tlb_ipi_handler);
    __atomic_store_n(&s_tlb_ready, 1, __ATOMIC_RELEASE);
    klog(LOG_INFO, "smp", "TLB shootdown IPI registered (vector 0x%x)",
         (uint64_t)VECTOR_IPI_TLB_SHOOTDOWN);
}

int tlb_shootdown(uintptr_t va, uint32_t pages)
{
    uint32_t self, targets, missing = 0u, i;
    uint64_t flags, start, budget, gen;
    int ok = 1;

    va &= ~((uintptr_t)TLB_PAGE_SIZE - 1u);
    if (pages == 0u)
        return 0;

    flags = local_irq_save();
    tlb_flush_local_range(va, pages);
#ifdef KERNEL_TESTS
    /* A round that cannot be acknowledged, on demand: callers' rollback
     * paths (a guard that must not be reported) are otherwise unreachable. */
    if (__atomic_load_n(&s_tlb_fail_next, __ATOMIC_ACQUIRE) == smp_cpu_id() + 1u) {
        if (--s_tlb_fail_rounds == 0)
            __atomic_store_n(&s_tlb_fail_next, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&s_tlb_owed, 1u, __ATOMIC_RELEASE);
        local_irq_restore(flags);
        return -1;
    }
#endif

    /* The caller's page-table store must be globally visible before the mask
     * is read (store-load: only a full fence orders it). See tlb.h. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    targets = smp_online_mask();
    /* At most one CPU online: that CPU is this one, flushed above. Decided
     * before smp_cpu_id(), which reads gs:0 and so must not run on the early
     * boot path where the boot stack guard is installed. */
    if ((targets & (targets - 1u)) == 0u) {
        local_irq_restore(flags);
        return 0;
    }
    self = smp_cpu_id();
    if (self < 32u)
        targets &= ~(1u << self);
    if (MAX_CPUS < 32u)
        targets &= (uint32_t)((1ull << MAX_CPUS) - 1ull);
    if (targets == 0u) {
        local_irq_restore(flags);
        return 0;
    }
    if (!__atomic_load_n(&s_tlb_ready, __ATOMIC_ACQUIRE)) {
        /* Another CPU is online but nothing can reach it: refuse rather than
         * report a flush that did not happen. Unreachable while smp_init()
         * registers the handler before starting any AP. */
        local_irq_restore(flags);
        klog(LOG_ERROR, "smp", "TLB shootdown refused: handler not registered");
        return -1;
    }

    start = mono_tsc_raw();
    budget = smp_ticks(TLB_SHOOTDOWN_TIMEOUT_MS * 1000u);
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&s_tlb_short_cpu, __ATOMIC_ACQUIRE) == self + 1u) {
        __atomic_store_n(&s_tlb_short_cpu, 0u, __ATOMIC_RELEASE);
        budget = smp_ticks(s_tlb_short_us);
    }
#endif

    /* Take the round with interrupts off, serving our own requests while we
     * wait, so two CPUs that start a shootdown together cannot deadlock. */
    while (!spin_trylock(&s_tlb_lock)) {
        tlb_shootdown_service();
        if ((uint64_t)(mono_tsc_raw() - start) >= budget) {
            __atomic_store_n(&s_tlb_owed, 1u, __ATOMIC_RELEASE);
            local_irq_restore(flags);
            klog(LOG_ERROR, "smp", "TLB shootdown timed out waiting for the round lock");
            return -1;
        }
        __asm__ volatile("pause");
    }
    /* Our own request may have been posted between the last service and the
     * acquire; serve it now so the round we start cannot be stalled by it. */
    tlb_shootdown_service();

    /* Publishing this range replaces one a CPU, this one included, may not
     * have flushed yet. */
    if (__atomic_exchange_n(&s_tlb_owed, 0u, __ATOMIC_ACQ_REL)) {
        tlb_flush_local_all();
        pages = TLB_SHOOTDOWN_FULL_FLUSH_PAGES + 1u;
    }

    gen = ++s_tlb_gen;
    __atomic_store_n(&s_tlb_va, va, __ATOMIC_RELAXED);
    __atomic_store_n(&s_tlb_pages, pages, __ATOMIC_RELAXED);
    for (i = 0; i < MAX_CPUS && i < 32u; i++) {
        struct per_cpu_data *pc;
        if (!(targets & (1u << i)))
            continue;
        __atomic_store_n(&s_tlb_req[i], gen, __ATOMIC_RELEASE);
        pc = smp_get_cpu(i);
        if (!pc)
            continue;
        while (!lapic_send_ipi_nowait((uint8_t)pc->lapic_id, VECTOR_IPI_TLB_SHOOTDOWN)) {
            if ((uint64_t)(mono_tsc_raw() - start) >= budget)
                break;
            __asm__ volatile("pause");
        }
    }

    for (;;) {
        missing = 0u;
        for (i = 0; i < MAX_CPUS && i < 32u; i++) {
            if ((targets & (1u << i)) &&
                __atomic_load_n(&s_tlb_ack[i], __ATOMIC_ACQUIRE) != gen)
                missing |= 1u << i;
        }
        if (!missing)
            break;
        if ((uint64_t)(mono_tsc_raw() - start) >= budget) {
            ok = 0;
            __atomic_store_n(&s_tlb_owed, 1u, __ATOMIC_RELEASE);
            break;
        }
        __asm__ volatile("pause");
    }
#ifdef KERNEL_TESTS
    if (ok)
        s_tlb_rounds++;
#endif
    spin_tryunlock(&s_tlb_lock);
    local_irq_restore(flags);

    if (!ok) {
        klog(LOG_ERROR, "smp",
             "TLB shootdown of %p (+%u pages) timed out: CPU mask 0x%x did not acknowledge",
             (void *)va, (uint64_t)pages, (uint64_t)missing);
        return -1;
    }
    return 0;
}

#ifdef KERNEL_TESTS
uint64_t tlb_test_rounds(void) { return __atomic_load_n(&s_tlb_rounds, __ATOMIC_RELAXED); }
uint64_t tlb_test_served(void) { return __atomic_load_n(&s_tlb_served, __ATOMIC_RELAXED); }

int tlb_test_clear_remote_probe(uint32_t us)
{
    uint64_t start = mono_tsc_raw(), budget = smp_ticks(us);

    __atomic_store_n(&s_tlb_probe_fn, (void (*)(void *))0, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&s_tlb_probe_busy, __ATOMIC_SEQ_CST)) {
        if ((uint64_t)(mono_tsc_raw() - start) >= budget)
            return -1;
        __asm__ volatile("pause");
    }
    return 0;
}

int tlb_test_set_remote_probe(uint32_t cpu, void (*fn)(void *), void *arg)
{
    if (tlb_test_clear_remote_probe(TLB_SHOOTDOWN_TIMEOUT_MS * 1000u) != 0)
        return -1;
    __atomic_store_n(&s_tlb_probe_cpu, cpu, __ATOMIC_RELAXED);
    s_tlb_probe_arg = arg;
    __atomic_store_n(&s_tlb_probe_fn, fn, __ATOMIC_SEQ_CST);
    return 0;
}

void tlb_test_short_round(uint32_t us)
{
    s_tlb_short_us = us;
    __atomic_store_n(&s_tlb_short_cpu, us ? smp_cpu_id() + 1u : 0u, __ATOMIC_RELEASE);
}

void tlb_test_fail_next(uint32_t rounds)
{
    s_tlb_fail_rounds = rounds;
    __atomic_store_n(&s_tlb_fail_next, rounds ? smp_cpu_id() + 1u : 0u, __ATOMIC_RELEASE);
}

uint32_t tlb_test_fail_none(void)
{
    __atomic_store_n(&s_tlb_fail_next, 0u, __ATOMIC_RELEASE);
    return s_tlb_fail_rounds;
}
#endif
