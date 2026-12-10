/* kstack.c -- guarded kernel stacks at their direct-map address (kstack.h). */

#include "kernel/mm/kstack.h"
#include "kernel/mm/memmap.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/klog.h"

uintptr_t kstack_alloc(uint32_t pages, const char *label)
{
    uintptr_t phys, va;
    uint32_t total = pages + 1u;
    uint32_t i;
    int rc;

    if (pages == 0u || total < pages)
        return 0;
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
        if (rc == VMM_GUARD_VA_UNSAFE) {
            /* The direct map does not map this run writable: nothing about the
             * frames can be trusted, so they stay out of the PMM (logged by
             * the installer). */
            return 0;
        }
        /* Install changed nothing (vmm.h), so every frame is reusable. */
        for (i = 0; i < total; i++)
            pmm_free_frame(phys + (uintptr_t)i * KSTACK_PAGE_SIZE);
        return 0;
    }
    return va + KSTACK_PAGE_SIZE;
}

int kstack_free(uintptr_t base, uint32_t pages)
{
    uintptr_t guard_va, phys;
    uint32_t i;

    if (!base)
        return 0;
    guard_va = base - KSTACK_PAGE_SIZE;
    phys = (uintptr_t)mm_hhdm_to_phys((const void *)guard_va);
    if (!phys || !mm_virt_in_hhdm(guard_va)) {
        klog(LOG_ERROR, "mm", "kstack: %p is not a direct-map stack -- not freed",
             (void *)base);
        return -1;
    }
    if (vmm_uninstall_stack_guard(guard_va, phys) != 0)
        return -1;
    for (i = 0; i < pages + 1u; i++)
        pmm_free_frame(phys + (uintptr_t)i * KSTACK_PAGE_SIZE);
    return 0;
}

int kstack_is_direct_map(uintptr_t addr)
{
    return mm_virt_in_hhdm(addr);
}
