/* kstack.c -- guarded kernel stacks at their direct-map address (kstack.h). */

#include "kernel/mm/kstack.h"
#include "kernel/mm/memmap.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/task.h"
#include "kernel/klog.h"

/* Stacks whose guard could not be restored, oldest first. The node is in the
 * stack's lowest usable page, which nothing runs on any more, so the list needs
 * no storage of its own and cannot fill. */
struct kstack_deferred {
    struct kstack_deferred *next;
    uint64_t pages;
};

static struct kstack_deferred *s_deferred_head, *s_deferred_tail;
static spinlock_t s_deferred_lock = SPINLOCK_INIT;

static void deferred_push(uintptr_t base, uint32_t pages)
{
    struct kstack_deferred *n = (struct kstack_deferred *)base;
    uint64_t flags;

    n->next = (struct kstack_deferred *)0;
    n->pages = pages;
    spin_lock_irqsave(&s_deferred_lock, &flags);
    if (s_deferred_tail)
        s_deferred_tail->next = n;
    else
        __atomic_store_n(&s_deferred_head, n, __ATOMIC_RELAXED);
    s_deferred_tail = n;
    spin_unlock_irqrestore(&s_deferred_lock, flags);
}

static int deferred_holds(uintptr_t base)
{
    struct kstack_deferred *n;
    uint64_t flags;

    if (!__atomic_load_n(&s_deferred_head, __ATOMIC_RELAXED))
        return 0;
    spin_lock_irqsave(&s_deferred_lock, &flags);
    for (n = s_deferred_head; n && (uintptr_t)n != base; n = n->next)
        ;
    spin_unlock_irqrestore(&s_deferred_lock, flags);
    return n != (struct kstack_deferred *)0;
}

#ifdef KERNEL_TESTS
static uintptr_t s_watch_base;                  /* a stack whose release counts its frames */
static uint32_t s_watch_frees;
static const struct thread *s_count_thread;     /* whose stacks are counted */
static int s_count_taken, s_count_given;        /* pages */

void kstack_test_watch(uintptr_t base)
{
    __atomic_store_n(&s_watch_frees, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s_watch_base, base, __ATOMIC_RELEASE);
}

uint32_t kstack_test_watch_frees(void)
{
    return __atomic_load_n(&s_watch_frees, __ATOMIC_ACQUIRE);
}

void kstack_test_count_begin(void)
{
    s_count_taken = s_count_given = 0;
    __atomic_store_n(&s_count_thread, thread_current(), __ATOMIC_RELEASE);
}

int kstack_test_count_end(int *taken)
{
    __atomic_store_n(&s_count_thread, (const struct thread *)0, __ATOMIC_RELEASE);
    *taken = s_count_taken;
    return s_count_given;
}

static int counted(void)
{
    const struct thread *t = __atomic_load_n(&s_count_thread, __ATOMIC_ACQUIRE);

    return t && t == thread_current();
}

int kstack_test_deferred(uintptr_t base)
{
    return deferred_holds(base);
}

uintptr_t kstack_test_first_deferred(void)
{
    return (uintptr_t)__atomic_load_n(&s_deferred_head, __ATOMIC_RELAXED);
}
#endif

/* Restore the guard's leaf, then return the frames: nothing reaches the PMM
 * while its direct-map address maps nothing. */
static int kstack_release(uintptr_t base, uint32_t pages)
{
    uintptr_t guard_va = base - KSTACK_PAGE_SIZE;
    uintptr_t phys = (uintptr_t)mm_hhdm_to_phys((const void *)guard_va);
    int rc = vmm_uninstall_stack_guard(guard_va, phys);
    uint64_t freed;
#ifdef KERNEL_TESTS
    uintptr_t watched;
#endif

    if (rc == VMM_GUARD_KEPT) {
        deferred_push(base, pages);
        return KSTACK_DEFERRED;
    }
    if (rc != 0)
        return -1;
#ifdef KERNEL_TESTS
    /* This release alone: once the frames are back, another stack may be here. */
    watched = base;
    watched = base == __atomic_load_n(&s_watch_base, __ATOMIC_RELAXED) &&
              __atomic_compare_exchange_n(&s_watch_base, &watched, (uintptr_t)0, 0,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
#endif
    freed = pmm_free_contiguous(phys, pages + 1u);
#ifdef KERNEL_TESTS
    if (watched)
        __atomic_store_n(&s_watch_frees, (uint32_t)freed, __ATOMIC_RELEASE);
#endif
    (void)freed;
    return KSTACK_FREED;
}

void kstack_retry_deferred(void)
{
    struct kstack_deferred *n;
    uint32_t pages = 0;
    uint64_t flags;

    if (!__atomic_load_n(&s_deferred_head, __ATOMIC_RELAXED))
        return;
    spin_lock_irqsave(&s_deferred_lock, &flags);
    n = s_deferred_head;
    if (n) {
        pages = (uint32_t)n->pages;
        __atomic_store_n(&s_deferred_head, n->next, __ATOMIC_RELAXED);
        if (!n->next)
            s_deferred_tail = (struct kstack_deferred *)0;
    }
    spin_unlock_irqrestore(&s_deferred_lock, flags);
    if (n)
        (void)kstack_release((uintptr_t)n, pages);
}

uintptr_t kstack_alloc(uint32_t pages, const char *label)
{
    uintptr_t phys, va;
    uint32_t total = pages + 1u;
    int rc;

    if (pages == 0u || total < pages)
        return 0;
    kstack_retry_deferred();
    phys = pmm_alloc_contiguous(total);
    if (!phys) {
        /* Out of memory is a refusal the caller handles and reports; the
         * stack is not damaged, so this is a warning, not an error. */
        klog(LOG_WARN, "mm", "kstack: no run of %u pages for %s",
             (uint64_t)total, label);
        return 0;
    }
    if (!mm_phys_extent_in_hhdm(phys, (uint64_t)total * KSTACK_PAGE_SIZE)) {
        /* The PMM never hands out a frame the direct map cannot alias; if it
         * did, nothing here could reach the stack. Keep the run: returning a
         * frame nobody can address is no better than holding it. */
        klog(LOG_ERROR, "mm", "kstack: run %p is outside the direct map (%s)",
             (void *)phys, label);
        return 0;
    }
    va = (uintptr_t)mm_phys_to_hhdm(phys);

    rc = vmm_install_stack_guard(va, phys, label);
    if (rc != VMM_GUARD_OK) {
        if (rc == VMM_GUARD_KEPT) {
            deferred_push(va + KSTACK_PAGE_SIZE, pages);
            return 0;
        }
        if (rc == VMM_GUARD_VA_UNSAFE) {
            /* The direct map does not map this run writable: nothing about the
             * frames can be trusted, so they stay out of the PMM (logged by
             * the installer). */
            return 0;
        }
        /* Install changed nothing (vmm.h), so every frame is reusable. */
        pmm_free_contiguous(phys, total);
        return 0;
    }
#ifdef KERNEL_TESTS
    if (counted())
        s_count_taken += (int)pages;
#endif
    return va + KSTACK_PAGE_SIZE;
}

int kstack_free(uintptr_t base, uint32_t pages)
{
    uintptr_t guard_va, phys;
    int rc;

    if (!base)
        return 0;
    guard_va = base - KSTACK_PAGE_SIZE;
    phys = (uintptr_t)mm_hhdm_to_phys((const void *)guard_va);
    if (!phys || !mm_virt_in_hhdm(guard_va)) {
        klog(LOG_ERROR, "mm", "kstack: %p is not a direct-map stack -- not freed",
             (void *)base);
        return -1;
    }
    if (deferred_holds(base)) {
        klog(LOG_ERROR, "mm", "kstack: %p is already released -- not freed again", (void *)base);
        return -1;
    }
    rc = kstack_release(base, pages);
#ifdef KERNEL_TESTS
    if (rc >= 0 && counted())
        s_count_given += (int)pages;
#endif
    return rc;
}

int kstack_is_direct_map(uintptr_t addr)
{
    return mm_virt_in_hhdm(addr);
}
