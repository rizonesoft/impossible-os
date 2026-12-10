/* ============================================================================
 * test_vmm.c -- VMM unit tests (map, read, unmap round-trip)
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/kstack.h"
#include "kernel/mm/tlb.h"
#include "kernel/cpu_security.h"         /* __kread_u8 */
#include "kernel/time/mono_clock.h"      /* MONO_TSC_HZ_MAX */
#include "kernel/mm/memmap.h"
#include "kernel/smp.h"
#include "kernel/cpuid.h"
#include "kernel/test/klog_suppress.h"   /* TEST_KLOG_EXPECT */

static void test_vmm_map_roundtrip(void)
{
    uintptr_t test_phys = pmm_alloc_frame();
    if (!test_phys) {
        TEST_SKIP("pmm_alloc_frame failed");
        return;
    }

    /* Use 8 GiB -- above the bootloader's 4 GiB identity-map */
    uintptr_t test_virt = 0x0000000200000000ULL;

    if (vmm_map_page(test_virt, test_phys, VMM_KERNEL_RW) != 0) {
        pmm_free_frame(test_phys);
        TEST_ASSERT(0, "vmm_map_page succeeds");
        return;
    }

    volatile uint64_t *p = (volatile uint64_t *)test_virt;
    *p = 0xDEADBEEFCAFE1234ULL;
    TEST_ASSERT(*p == 0xDEADBEEFCAFE1234ULL, "mapped page is readable/writable");

    uintptr_t resolved = vmm_get_physical(test_virt);
    TEST_ASSERT(resolved == test_phys, "vmm_get_physical returns correct frame");

    vmm_unmap_page(test_virt, 1);
}

static void test_vmm_map_mmio_wc(void)
{
    /* Map a known physical address as WC and verify the mapping works.
     * Use a PMM-allocated frame so we have a real page to write to. */
    uintptr_t phys = pmm_alloc_frame();
    if (!phys) {
        TEST_SKIP("pmm_alloc_frame failed");
        return;
    }

    /* Zero through the direct map first */
    volatile uint64_t *id = (volatile uint64_t *)mm_phys_to_hhdm(phys);
    *id = 0;

    void *wc = vmm_map_mmio_wc(phys, VMM_PAGE_SIZE);
    TEST_ASSERT(wc != (void *)0, "vmm_map_mmio_wc returns non-NULL");
    if (!wc) {
        pmm_free_frame(phys);
        return;
    }
    TEST_ASSERT((uint64_t)(uintptr_t)wc >= MM_MMIO_BASE && (uint64_t)(uintptr_t)wc < MM_MMIO_END,
                "and it lies in the device window");

    /* Write through WC mapping, verify via the direct map */
    volatile uint64_t *p = (volatile uint64_t *)wc;
    *p = 0xCAFEBABE12345678ULL;

    /* Force write out of WC buffer */
    __asm__ volatile ("sfence" ::: "memory");

    TEST_ASSERT(*id == 0xCAFEBABE12345678ULL, "WC write visible via the direct map");

    vmm_unmap_mmio(wc, VMM_PAGE_SIZE);
    pmm_free_frame(phys);
}

/* Regression: mmio_map_range() must reject invalid args without mapping.
 * Guards the uint32 page-count overflow (size near UINT32_MAX rounded up in
 * 32-bit math wrapped to 0 pages and returned a non-NULL unmapped VA) and the
 * alignment precondition. All cases reject before any PTE is installed. */
static void test_vmm_map_mmio_reject(void)
{
    TEST_ASSERT(vmm_map_mmio_uc(0xFEE00000, 0) == (void *)0,
                "UC map rejects size 0");
    TEST_ASSERT(vmm_map_mmio_uc(0xFEE00001, VMM_PAGE_SIZE) == (void *)0,
                "UC map rejects unaligned phys_base");
    TEST_ASSERT(vmm_map_mmio_uc(0xFEE00000, 0xFFFFFFFFu) == (void *)0,
                "UC map rejects size near UINT32_MAX (no overflow to 0 pages)");
    TEST_ASSERT(vmm_map_mmio_wc(0xFEE00000, 0xFFFFFFFFu) == (void *)0,
                "WC map rejects size near UINT32_MAX (no overflow to 0 pages)");
    uint64_t limit = vmm_phys_limit(cpuid_get()->phys_addr_bits);

    TEST_ASSERT(vmm_map_mmio_uc(limit, VMM_PAGE_SIZE) == (void *)0,
                "no address wider than the CPU's: it would fault when used");
    TEST_ASSERT(vmm_map_mmio_uc(limit - VMM_PAGE_SIZE, 2 * VMM_PAGE_SIZE) == (void *)0,
                "nor a range that runs past them");
    TEST_ASSERT_EQ(vmm_phys_limit(0), 1ULL << 36, "a CPU that does not say has 36 bits");
    TEST_ASSERT_EQ(vmm_phys_limit(39), 1ULL << 39, "one that does has those");
    TEST_ASSERT_EQ(vmm_phys_limit(57), 1ULL << 52, "and an entry holds no more than 52");
}

/* The direct-map address a frame is used at. */
static uintptr_t hv(uintptr_t phys)
{
    return (uintptr_t)mm_phys_to_hhdm(phys);
}

static void test_vmm_split_huge_page(void)
{
    uintptr_t frame = pmm_alloc_frame();
    uintptr_t va;

    if (!frame) {
        TEST_SKIP("pmm_alloc_frame failed");
        return;
    }
    va = hv(frame);
    TEST_ASSERT(vmm_split_huge_page(va) == 0, "vmm_split_huge_page succeeds on the direct map");
    TEST_ASSERT(vmm_split_huge_page(va) == 0, "vmm_split_huge_page is idempotent");
    TEST_ASSERT(vmm_get_physical(va) == frame, "the split keeps the mapping");
    pmm_free_frame(frame);
}

static void test_vmm_guard_page_install(void)
{
    /* Allocate 2 contiguous frames, install guard on the first */
    uintptr_t base = pmm_alloc_contiguous(2);
    uint64_t rounds0;
    uintptr_t va;
    uint32_t lvl = 9;
    int rc;

    if (!base) {
        TEST_SKIP("pmm_alloc_contiguous(2) failed");
        return;
    }
    va = hv(base);

    rounds0 = tlb_test_rounds();
    rc = vmm_install_stack_guard(va, base, "TEST: guard page");
    TEST_ASSERT_EQ(rc, VMM_GUARD_OK, "vmm_install_stack_guard succeeds");
    /* Another online CPU may hold a writable huge translation covering the
     * page: the install must run one acknowledged shootdown round for it. */
    if (rc == VMM_GUARD_OK && smp_cpu_count() > 1u)
        TEST_ASSERT(tlb_test_rounds() > rounds0, "guard install shot the page down on the other CPUs");
    if (rc != VMM_GUARD_OK) {
        /* Refused: only a capacity failure leaves this run safe to hand back. */
        if (rc == VMM_GUARD_UNAVAILABLE)
            pmm_free_contiguous(base, 2);
        return;
    }

    TEST_ASSERT(vmm_get_physical(va) == 0, "guard page resolves to 0 (not present)");
    TEST_ASSERT(vmm_get_physical(va + 4096) == base + 4096, "page after guard still mapped");

    /* The active-root walk reports no leaf for the guard (its page table
     * exists, its PTE is not present) and a 4 KiB leaf beside it. */
    (void)vmm_read_active_leaf(va, &lvl);
    TEST_ASSERT_EQ(lvl, 0u, "a non-present PTE reports level 0");
    (void)vmm_read_active_leaf(va + 4096, &lvl);
    TEST_ASSERT_EQ(lvl, 1u, "the split neighbour is a 4 KiB leaf");

    rc = vmm_uninstall_stack_guard(va, base);
    TEST_ASSERT_EQ(rc, 0, "vmm_uninstall_stack_guard succeeds");
    TEST_ASSERT(vmm_get_physical(va) == base, "uninstall restored the guard page mapping");
    if (rc == 0)
        pmm_free_contiguous(base, 2);
}

/* Uninstall is the last gate before a guarded frame goes back to the PMM. A VA
 * re-pointed at another frame is refused with the registration kept, so the
 * frame is never freed on that evidence and the retry after the repair works.
 * Frame 0 makes this sharp: vmm_get_physical() answers 0 for both "absent" and
 * "present, mapped to frame 0". */
static void test_vmm_guard_page_alias_refused(void)
{
    TEST_KLOG_EXPECT("mm", "not restored -- keeping its frames");
    uintptr_t frame = pmm_alloc_frame();
    uintptr_t va = hv(frame);
    uint32_t free_before, free_guarded;
    int rc;

    TEST_ASSERT(frame != 0, "alias test frame allocated");
    if (!frame)
        return;

    free_before = vmm_guard_pages_free();
    rc = vmm_install_stack_guard(va, frame, "TEST: alias guard");
    TEST_ASSERT_EQ(rc, VMM_GUARD_OK, "guard installed for the test");
    if (rc != VMM_GUARD_OK) {
        if (rc == VMM_GUARD_UNAVAILABLE)
            pmm_free_frame(frame);
        return;
    }
    free_guarded = vmm_guard_pages_free();
    TEST_ASSERT_EQ(free_guarded, free_before - 1, "install consumed one guard slot");

    TEST_ASSERT_EQ(vmm_map_page(va, 0, VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_NX), 0,
                   "guard VA aliased to physical frame 0");
    TEST_ASSERT_EQ(vmm_uninstall_stack_guard(va, frame), -1, "uninstall refuses a present alias");
    TEST_ASSERT(vmm_get_physical(va) == 0, "refused uninstall left the alias untouched");
    TEST_ASSERT_EQ(vmm_guard_pages_free(), free_guarded, "refused uninstall KEPT the registration for a retry");

    vmm_unmap_page(va, 0);
    rc = vmm_uninstall_stack_guard(va, frame);
    TEST_ASSERT_EQ(rc, 0, "retry after a refused uninstall succeeds");
    TEST_ASSERT_EQ(vmm_guard_pages_free(), free_before, "successful retry released the guard slot");
    TEST_ASSERT(vmm_query_flags(va) & VMM_FLAG_WRITABLE, "and the frame is writable again");
    if (rc == 0)
        pmm_free_frame(frame);
}

/* A VA the guard table has never heard of is never rewritten, whether it maps
 * its frame or nothing; and an install over a VA that maps another frame, or
 * its own read-only, is refused as not reusable and changes nothing. */
static void test_vmm_guard_page_unregistered_refused(void)
{
    TEST_KLOG_EXPECT("mm", "not restored -- keeping its frames");
    TEST_KLOG_EXPECT("mm", "writable -- refusing");
    uintptr_t frame = pmm_alloc_frame();
    uintptr_t other = pmm_alloc_frame();
    uintptr_t va = hv(frame);

    TEST_ASSERT(frame != 0 && other != 0, "test frames allocated");
    if (!frame || !other)
        return;

    TEST_ASSERT_EQ(vmm_uninstall_stack_guard(va, frame), -1, "an unregistered mapped VA is refused");
    TEST_ASSERT_EQ(vmm_split_huge_page(va), 0, "region split");
    TEST_ASSERT_EQ(vmm_map_page(va, other, VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_NX), 0,
                   "VA re-pointed at an unrelated frame");
    TEST_ASSERT_EQ(vmm_install_stack_guard(va, frame, "TEST: install over alias"), VMM_GUARD_VA_UNSAFE,
                   "install refuses a VA that does not map its own frame");
    TEST_ASSERT(vmm_get_physical(va) == other, "refused install left the unrelated mapping intact");
    TEST_ASSERT_EQ(vmm_map_page(va, frame, VMM_FLAG_PRESENT | VMM_FLAG_NX), 0, "VA remapped read-only");
    TEST_ASSERT_EQ(vmm_install_stack_guard(va, frame, "TEST: install over read-only"), VMM_GUARD_VA_UNSAFE,
                   "install refuses a read-only mapping as not reusable");
    vmm_unmap_page(va, 0);
    TEST_ASSERT_EQ(vmm_uninstall_stack_guard(va, frame), -1, "an unregistered absent VA is refused");
    TEST_ASSERT(vmm_get_physical(va) == 0, "and its leaf is left alone");

    TEST_ASSERT_EQ(vmm_map_page(va, frame, VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_NX), 0,
                   "mapping restored by the test");
    if (vmm_get_physical(va) == frame) {
        pmm_free_frame(frame);
        pmm_free_frame(other);
    }
}

/* Saturating the guard table must REFUSE the install, not silently drop the
 * entry after the PTE is already cleared: install would report success,
 * uninstall find no entry, and the caller hand a still-unmapped frame back to
 * the PMM.
 *
 * The scratch array is a file static rather than a 1 KiB stack local; the test
 * runner is single-threaded on the BSP, so it needs no locking. */
static uintptr_t s_guard_sat_frames[VMM_MAX_GUARD_PAGES];

static void test_vmm_guard_page_saturation(void)
{
    uint32_t free_slots = vmm_guard_pages_free();
    uint32_t filled = 0;
    uint32_t i;

    TEST_ASSERT(free_slots <= VMM_MAX_GUARD_PAGES, "free guard slots within table capacity");

    for (i = 0; i < free_slots; i++) {
        uintptr_t frame = pmm_alloc_frame();
        int rc;

        if (!frame)
            break;
        rc = vmm_install_stack_guard(hv(frame), frame, "TEST: saturation guard");
        if (rc != VMM_GUARD_OK) {
            if (rc == VMM_GUARD_UNAVAILABLE)
                pmm_free_frame(frame);
            break;
        }
        s_guard_sat_frames[filled++] = frame;
    }
    TEST_ASSERT(filled == free_slots, "every free guard slot accepted an install");

    /* TEST_ASSERT does not abort, so the overflow probe runs only when the
     * table really is full. */
    if (filled == free_slots) {
        uintptr_t extra = pmm_alloc_frame();

        TEST_ASSERT_EQ(vmm_guard_pages_free(), 0, "guard table is saturated");
        if (extra) {
            int rc = vmm_install_stack_guard(hv(extra), extra, "TEST: overflow guard");

            TEST_ASSERT_EQ(rc, VMM_GUARD_UNAVAILABLE, "install reports capacity failure once the table is full");
            if (rc == VMM_GUARD_UNAVAILABLE)
                TEST_ASSERT(vmm_get_physical(hv(extra)) == extra,
                            "refused install left the frame mapped (fail before clearing)");
            if (rc == VMM_GUARD_UNAVAILABLE ||
                (rc == VMM_GUARD_OK && vmm_uninstall_stack_guard(hv(extra), extra) == 0))
                pmm_free_frame(extra);
        }
    }

    /* Unwind: a frame goes back to the PMM only on a CONFIRMED restore. */
    for (i = 0; i < filled; i++) {
        uintptr_t frame = s_guard_sat_frames[i];
        int rc = vmm_uninstall_stack_guard(hv(frame), frame);

        TEST_ASSERT_EQ(rc, 0, "saturation guard uninstalled");
        TEST_ASSERT(vmm_get_physical(hv(frame)) == frame,
                    "uninstall restored the mapping before the frame is freed");
        if (rc == 0)
            pmm_free_frame(frame);
    }
    TEST_ASSERT_EQ(vmm_guard_pages_free(), free_slots, "guard table returned to its pre-test occupancy");
}

/* --- vmm_map_user_page round-trip test ---
 *
 * Allocate a PMM frame, map it at a test VA via vmm_map_user_page using
 * the kernel PML4 (safe in single-threaded test context), write a pattern
 * through the identity map (phys == VA), read back through the mapped VA,
 * assert match.  Unmap and verify the PTE is cleared.
 *
 * No live boot infrastructure calls.  Uses pmm_alloc_frame / pmm_free_frame
 * which are pure allocator operations (not in the forbidden list).
 */
static void test_vmm_map_user_page_roundtrip(void)
{
    uintptr_t cr3 = vmm_get_kernel_cr3();
    uintptr_t test_va = 0x200000000ULL;  /* 8 GiB -- unmapped region */
    uintptr_t frame = pmm_alloc_frame();

    TEST_ASSERT(frame != 0, "pmm_alloc_frame returns non-zero");

    /* vmm_map_user_page zero-fills the frame internally */
    int rc = vmm_map_user_page(cr3, test_va, frame);
    TEST_ASSERT(rc == 0, "vmm_map_user_page succeeds");

    /* Write a pattern through the frame's direct-map address */
    volatile uint64_t *id_ptr = (volatile uint64_t *)mm_phys_to_hhdm(frame);
    *id_ptr = 0xDEADBEEF12345678ULL;

    /* Read back through the mapped user VA */
    volatile uint64_t *user_ptr = (volatile uint64_t *)test_va;
    TEST_ASSERT_EQ(*user_ptr, 0xDEADBEEF12345678ULL,
                   "user VA reads pattern written through the direct map");

    /* Verify the mapping resolves to our frame */
    uintptr_t resolved = vmm_get_physical(test_va);
    TEST_ASSERT_EQ(resolved, frame,
                   "vmm_get_physical returns the mapped frame");

    /* Unmap and verify PTE is cleared */
    vmm_unmap_user_page(cr3, test_va);
    uintptr_t after = vmm_get_physical(test_va);
    TEST_ASSERT_EQ(after, 0,
                   "vmm_get_physical returns 0 after unmap");
}

/* VMM map fault injection: arming vmm_map_fail_next() forces the
 * next vmm_map_page() to return -1 without touching page tables.
 * Subsequent calls succeed normally. */
static void test_vmm_map_fault_inject(void)
{
    uintptr_t frame = pmm_alloc_frame();
    if (!frame) {
        TEST_SKIP("pmm_alloc_frame failed");
        return;
    }

    uint64_t pre = vmm_map_fail_injections_triggered();
    uintptr_t test_virt = 0x0000000200010000ULL;  /* above 4 GiB ID map */

    vmm_map_fail_next();
    int r1 = vmm_map_page(test_virt, frame, VMM_KERNEL_RW);
    TEST_ASSERT_EQ(r1, -1,
                   "armed vmm_map_fail_next forces vmm_map_page to return -1");

    /* Second call (countdown now cleared) should succeed. */
    int r2 = vmm_map_page(test_virt, frame, VMM_KERNEL_RW);
    TEST_ASSERT_EQ(r2, 0, "auto-cleared after fire -- next vmm_map_page succeeds");

    TEST_ASSERT_EQ(vmm_map_fail_injections_triggered() - pre, 1u,
                   "vmm_map injection counter advanced by exactly 1");

    vmm_unmap_page(test_virt, 1);
}

/* Task-filter mirror test -- foreign-PID arm must skip without
 * consuming the countdown. */
static void test_vmm_map_fault_inject_task_filter(void)
{
    uintptr_t frame = pmm_alloc_frame();
    if (!frame) { TEST_SKIP("pmm_alloc_frame failed"); return; }

    uint64_t pre = vmm_map_fail_injections_triggered();
    uintptr_t va = 0x0000000200020000ULL;

    vmm_map_fail_next();
    vmm_map_fail_task_filter_set(0xFFFFFFFFu);
    int r1 = vmm_map_page(va, frame, VMM_KERNEL_RW);
    TEST_ASSERT_EQ(r1, 0, "task-filter skips non-matching task -- vmm_map_page succeeds");
    TEST_ASSERT_EQ(vmm_map_fail_injections_triggered(), pre,
                   "vmm_map injection counter unchanged when filter blocks");
    vmm_unmap_page(va, 1);

    vmm_map_fail_task_filter_clear();
    /* Re-allocate a frame since the first one was freed via unmap_page. */
    uintptr_t frame2 = pmm_alloc_frame();
    if (!frame2) return;
    int r2 = vmm_map_page(va, frame2, VMM_KERNEL_RW);
    TEST_ASSERT_EQ(r2, -1, "countdown preserved -- fires after filter clear");
    /* r2 == -1 means vmm_map_page rejected; free the frame we allocated. */
    pmm_free_frame(frame2);
    TEST_ASSERT_EQ(vmm_map_fail_injections_triggered() - pre, 1u,
                   "exactly 1 vmm_map fire after filter clear");
}

/* Max-injections auto-reload for vmm_map. */
static void test_vmm_map_fault_inject_max_cap(void)
{
    uint64_t pre = vmm_map_fail_injections_triggered();
    vmm_map_fail_max_injections_set(3);
    vmm_map_fail_next();

    /* Allocate 10 dummy frames and try to map each. First 3 fail,
     * last 7 succeed. */
    uintptr_t va_base = 0x0000000200030000ULL;
    int fail_hits = 0;
    int mapped_count = 0;
    uintptr_t mapped_vas[10] = {0};

    for (int i = 0; i < 10; i++) {
        uintptr_t frame = pmm_alloc_frame();
        if (!frame) continue;
        uintptr_t va = va_base + (uintptr_t)i * 0x1000;
        int r = vmm_map_page(va, frame, VMM_KERNEL_RW);
        if (r < 0) {
            fail_hits++;
            pmm_free_frame(frame);  /* vmm_map failed; free the frame */
        } else {
            mapped_vas[mapped_count++] = va;
        }
    }

    TEST_ASSERT_EQ(fail_hits, 3, "vmm_map max_injections=3 produces 3 fails");
    TEST_ASSERT_EQ(vmm_map_fail_fired_counter(), 3u,
                   "vmm_map fired_counter equals cap");
    TEST_ASSERT_EQ(vmm_map_fail_injections_triggered() - pre, 3u,
                   "vmm_map injection counter advanced by exactly 3");

    /* Cleanup: unmap + free-frame for each successful mapping. */
    for (int i = 0; i < mapped_count; i++)
        vmm_unmap_page(mapped_vas[i], 1);

    vmm_map_fail_max_injections_clear();
}

/* Per-process page tables (minimal base). Build a THROWAWAY user PML4 in
 * freshly allocated frames, inspect its U/S bits via the identity map,
 * then tear it down. The PML4 is never installed into CR3, so this is a
 * pure page-table-construction test with no effect on the running address
 * space. PTE phys field is bits 12-51. */
#define TEST_PTE_ADDR_MASK 0x000FFFFFFFFFF000ULL

/* User-accessible leaves under `table` that map the address they stand at: at level 3
 * an entry covers 1 GiB, at 2 it covers 2 MiB, at 1 a page. A mapping of another frame
 * (KUSER_SHARED_DATA's) is a user page and is not counted. */
static uint64_t user_identity_leaves(uint64_t table, uint64_t va, int level, int entries)
{
    const uint64_t *t = (const uint64_t *)mm_phys_to_hhdm(table);
    uint64_t found = 0;

    for (int i = 0; t != (void *)0 && i < entries; i++, va += 1ULL << (12 + 9 * (level - 1))) {
        if ((t[i] & (VMM_FLAG_PRESENT | VMM_FLAG_USER)) != (VMM_FLAG_PRESENT | VMM_FLAG_USER))
            continue;
        if (level > 1 && !(t[i] & VMM_FLAG_HUGE))
            found += user_identity_leaves(t[i] & TEST_PTE_ADDR_MASK, va, level - 1, 512);
        else if ((t[i] & TEST_PTE_ADDR_MASK) == va)
            found++;
    }
    return found;
}

/* A process reaches physical memory only through pages mapped for it: the frame
 * bitmap, the heap and every other frame below 4 GiB stand in its address space too. */
static void test_vmm_user_pml4_identity_is_supervisor(void)
{
    uintptr_t cr3 = vmm_create_user_pml4();
    TEST_ASSERT(cr3 != 0, "vmm_create_user_pml4 returns non-zero PML4 phys");
    const uint64_t *pml4 = (const uint64_t *)mm_phys_to_hhdm(cr3);
    uint64_t found = pml4 == (void *)0 ? 1 : user_identity_leaves(pml4[0] & TEST_PTE_ADDR_MASK, 0, 3, 4);
    vmm_destroy_user_pml4(cr3);
    TEST_ASSERT_EQ(found, 0ULL, "no identity mapping below 4 GiB is open to ring 3");
}

static void test_vmm_user_pml4_create_destroy(void)
{
    uint64_t free0 = pmm_get_free_frames();

    uintptr_t cr3 = vmm_create_user_pml4();
    TEST_ASSERT(cr3 != 0, "vmm_create_user_pml4 returns non-zero PML4 phys");

    /* Walk the freshly created PML4 through the HHDM (section 9), the same
     * translation the production walkers now use. Tests use mm_phys_to_hhdm()
     * directly rather than pt_walk() because pt_walk() hard-errors via
     * KeBugCheckEx on a bad frame, which test code must never invoke; a NULL
     * alias is caught by an explicit TEST_ASSERT instead. */
    uint64_t *pml4 = (uint64_t *)mm_phys_to_hhdm(cr3);
    TEST_ASSERT(pml4 != (void *)0, "PML4 phys has an HHDM alias");
    /* PML4[0] and PDPT[0] are on the ring-3 path -- User bit required. */
    TEST_ASSERT((pml4[0] & (VMM_FLAG_PRESENT | VMM_FLAG_USER)) ==
                (VMM_FLAG_PRESENT | VMM_FLAG_USER),
                "PML4[0] is Present + User");
    uint64_t *pdpt = (uint64_t *)mm_phys_to_hhdm(pml4[0] & TEST_PTE_ADDR_MASK);
    TEST_ASSERT(pdpt != (void *)0, "PDPT phys has an HHDM alias");
    TEST_ASSERT((pdpt[0] & (VMM_FLAG_PRESENT | VMM_FLAG_USER)) ==
                (VMM_FLAG_PRESENT | VMM_FLAG_USER),
                "PDPT[0] is Present + User");
    uint64_t *pd = (uint64_t *)mm_phys_to_hhdm(pdpt[0] & TEST_PTE_ADDR_MASK);
    TEST_ASSERT(pd != (void *)0, "PD phys has an HHDM alias");

    /* The kernel has no low mapping to clone: a new process starts with
     * nothing at the bottom of its address space, page 0 included. */
    TEST_ASSERT_EQ(pd[0], 0, "a process root maps nothing below its image window");

    /* PD[USER_PD_INDEX] was split from a huge page into a 4 KiB PT. */
    TEST_ASSERT((pd[USER_PD_INDEX] & VMM_FLAG_PRESENT) != 0,
                "user PD entry Present");
    TEST_ASSERT((pd[USER_PD_INDEX] & VMM_FLAG_HUGE) == 0,
                "user PD entry split into 4 KiB PT (not huge)");
    uint64_t *pt = (uint64_t *)mm_phys_to_hhdm(pd[USER_PD_INDEX] & TEST_PTE_ADDR_MASK);
    TEST_ASSERT(pt != (void *)0, "PT phys has an HHDM alias");
    /* User-range pages default to kernel-only until set_user_page. */
    TEST_ASSERT((pt[0] & VMM_FLAG_PRESENT) != 0, "user PT[0] Present");
    TEST_ASSERT((pt[0] & VMM_FLAG_USER) == 0,
                "user PT[0] kernel-only until set_user_page");

    vmm_destroy_user_pml4(cr3);

    /* create allocates 4 frames (PML4/PDPT/PD/PT); destroy frees exactly
     * those 4 -- no PAGE_OWNED data frames were installed. Net zero proves
     * destroy reclaims the whole tree (catches the leak class where the
     * destroy path is unwired or misses a level). */
    TEST_ASSERT_EQ(pmm_get_free_frames(), free0,
                   "create+destroy is frame-neutral (no PML4 tree leak)");
}

static void test_vmm_set_user_page_sets_bit(void)
{
    uintptr_t cr3 = vmm_create_user_pml4();
    TEST_ASSERT(cr3 != 0, "vmm_create_user_pml4 returns non-zero PML4 phys");

    uintptr_t va = USER_ELF_BASE;  /* 0x800000, inside the split user PT */
    /* HHDM walk (section 9); mm_phys_to_hhdm not pt_walk -- see the note in
     * test_vmm_user_pml4_create_destroy. */
    uint64_t *pml4 = (uint64_t *)mm_phys_to_hhdm(cr3);
    TEST_ASSERT(pml4 != (void *)0, "PML4 phys has an HHDM alias");
    uint64_t *pdpt = (uint64_t *)mm_phys_to_hhdm(pml4[0] & TEST_PTE_ADDR_MASK);
    TEST_ASSERT(pdpt != (void *)0, "PDPT phys has an HHDM alias");
    uint64_t *pd   = (uint64_t *)mm_phys_to_hhdm(pdpt[0] & TEST_PTE_ADDR_MASK);
    TEST_ASSERT(pd != (void *)0, "PD phys has an HHDM alias");
    uint64_t *pt   = (uint64_t *)mm_phys_to_hhdm(pd[USER_PD_INDEX] & TEST_PTE_ADDR_MASK);
    TEST_ASSERT(pt != (void *)0, "PT phys has an HHDM alias");
    uint64_t pti = (va >> 12) & 0x1FF;

    TEST_ASSERT((pt[pti] & VMM_FLAG_USER) == 0, "page starts kernel-only");
    vmm_set_user_page(cr3, va);
    TEST_ASSERT((pt[pti] & VMM_FLAG_USER) != 0,
                "vmm_set_user_page sets User on the 4 KiB PTE");

    vmm_destroy_user_pml4(cr3);
}

/* A user root copies the kernel's low PD by value, so where the kernel has a
 * table (a split or a guard) the user PD entry points at the KERNEL's page
 * table. set_user_page must give the user root a private copy before setting
 * User, and must set User at the PD level too: before the fix it set User in
 * the shared table (visible in the kernel root and every other user root) and
 * left the PD entry kernel-only, so the first ring-3 touch faulted (code 7, a
 * forked child's stack, 2026-12-09). */
static void test_vmm_set_user_page_shared_table(void)
{
    const uintptr_t va = 0x20000000u;   /* a low address the kernel root maps nothing at */
    uintptr_t frame = pmm_alloc_frame();
    uintptr_t cr3, cr3b;
    uint64_t *kpd, *pd, *pdb, *pml4, *pdpt, *upt, *kpt;
    uint64_t kroot = vmm_get_kernel_cr3() & TEST_PTE_ADDR_MASK;
    uint64_t pdi, pti;

    if (!frame) { TEST_SKIP("pmm_alloc_frame failed"); return; }
    pdi = (va >> 21) & 0x1FF;
    pti = (va >> 12) & 0x1FF;
    /* Make the kernel's PD entry for this 2 MiB a table. */
    TEST_ASSERT_EQ(vmm_map_page(va, frame, VMM_KERNEL_RW), 0, "kernel PD entry is a table");
    pml4 = (uint64_t *)mm_phys_to_hhdm(kroot);
    pdpt = (uint64_t *)mm_phys_to_hhdm(pml4[0] & TEST_PTE_ADDR_MASK);
    kpd  = (uint64_t *)mm_phys_to_hhdm(pdpt[0] & TEST_PTE_ADDR_MASK);
    TEST_ASSERT_EQ(kpd[pdi] & VMM_FLAG_HUGE, 0ull, "kernel PD entry is a table");
    kpt = (uint64_t *)mm_phys_to_hhdm(kpd[pdi] & TEST_PTE_ADDR_MASK);

    cr3 = vmm_create_user_pml4();
    cr3b = vmm_create_user_pml4();
    if (!cr3 || !cr3b) {
        if (cr3) vmm_destroy_user_pml4(cr3);
        if (cr3b) vmm_destroy_user_pml4(cr3b);
        vmm_unmap_page(va, 1);
        TEST_SKIP("no frames for two user roots");
        return;
    }
    pml4 = (uint64_t *)mm_phys_to_hhdm(cr3);
    pd   = (uint64_t *)mm_phys_to_hhdm(((uint64_t *)mm_phys_to_hhdm(pml4[0] & TEST_PTE_ADDR_MASK))[0]
                                       & TEST_PTE_ADDR_MASK);
    pml4 = (uint64_t *)mm_phys_to_hhdm(cr3b);
    pdb  = (uint64_t *)mm_phys_to_hhdm(((uint64_t *)mm_phys_to_hhdm(pml4[0] & TEST_PTE_ADDR_MASK))[0]
                                       & TEST_PTE_ADDR_MASK);
    TEST_ASSERT_EQ(pd[pdi] & TEST_PTE_ADDR_MASK, kpd[pdi] & TEST_PTE_ADDR_MASK,
                   "fresh user root shares the kernel's table");

    vmm_set_user_page(cr3, va);
    TEST_ASSERT((pd[pdi] & TEST_PTE_ADDR_MASK) != (kpd[pdi] & TEST_PTE_ADDR_MASK),
                "user root got a private copy of the table");
    TEST_ASSERT((pd[pdi] & VMM_FLAG_USER) != 0, "PD entry carries User");
    TEST_ASSERT((pd[pdi] & VMM_FLAG_PT_OWNED) != 0, "private copy is owned by the user root");
    upt = (uint64_t *)mm_phys_to_hhdm(pd[pdi] & TEST_PTE_ADDR_MASK);
    TEST_ASSERT((upt[pti] & VMM_FLAG_USER) != 0, "PTE carries User in the private copy");
    TEST_ASSERT_EQ(upt[pti] & TEST_PTE_ADDR_MASK, (uint64_t)frame, "private copy maps the same frame");
    TEST_ASSERT_EQ(kpt[pti] & VMM_FLAG_USER, 0ull, "kernel's table is untouched");
    TEST_ASSERT_EQ(pdb[pdi] & TEST_PTE_ADDR_MASK, kpd[pdi] & TEST_PTE_ADDR_MASK,
                   "another user root still shares the untouched kernel table");

    vmm_destroy_user_pml4(cr3b);
    vmm_destroy_user_pml4(cr3);
    vmm_unmap_page(va, 1);
}

/* ---- Stack guards and the cross-CPU shootdown (higher-half startup) ---- */

static volatile uintptr_t s_shoot_va;
static volatile uint64_t  s_shoot_seen;

static void shoot_probe_read(void *arg)
{
    (void)arg;
    s_shoot_seen = *(volatile const uint64_t *)s_shoot_va;
}

/* A translation another CPU has already cached is gone once tlb_shootdown()
 * returns. CPU T reads the page (its TLB now holds frame A), this CPU points
 * the leaf at frame B with a LOCAL flush only, then shoots the page down: T's
 * read inside the same round must see B. Without the remote flush T keeps
 * reading A from its stale entry. This is the guarantee every stack guard
 * install relies on before it hands the stack out. Fault-free by design: a
 * guard hit is terminal, so the probe compares contents instead. */
static void test_tlb_shootdown_remote_stale(void)
{
    uint32_t me = smp_cpu_id(), t, target = MAX_CPUS;
    uintptr_t va, fa, fb;
    uint64_t flags, rounds0;
    volatile uint64_t *pb;

    for (t = 0; t < MAX_CPUS; t++)
        if (t != me && smp_cpu_is_online(t)) { target = t; break; }
    if (target == MAX_CPUS) { TEST_SKIP("one CPU online: no remote TLB to shoot down"); return; }
    va = kstack_alloc(1, "GUARD: tlb shootdown test stack");
    fb = pmm_alloc_frame();
    if (!va || !fb) {
        if (va) (void)kstack_free(va, 1);
        if (fb) pmm_free_frame(fb);
        TEST_SKIP("no frames for the shootdown test");
        return;
    }
    /* The guard below split its own 2 MiB mapping; this page may be the first
     * of the next one, still huge, which vmm_map_page refuses. */
    if (vmm_split_huge_page(va) != 0) {
        (void)kstack_free(va, 1);
        pmm_free_frame(fb);
        TEST_SKIP("no frame to split the test page's mapping");
        return;
    }
    fa = mm_hhdm_to_phys((const void *)va);
    flags = vmm_query_flags(va) & ~PTE_ADDR_MASK;
    pb = (volatile uint64_t *)mm_phys_to_hhdm(fb);
    *(volatile uint64_t *)va = 0xA11CE0000000AAAAull;
    *pb = 0xB0B0000000000BBBull;
    s_shoot_va = va;
    s_shoot_seen = 0;
    rounds0 = tlb_test_rounds();

    tlb_test_set_remote_probe(target, shoot_probe_read, (void *)0);
    TEST_ASSERT_EQ(tlb_shootdown((uintptr_t)&s_shoot_seen, 1), 0, "warm-up round acknowledged");
    TEST_ASSERT_EQ(s_shoot_seen, 0xA11CE0000000AAAAull, "remote CPU cached the translation to frame A");

    TEST_ASSERT_EQ(vmm_map_page(va, fb, flags), 0, "leaf re-pointed at frame B (local flush only)");
    s_shoot_seen = 0;
    TEST_ASSERT_EQ(tlb_shootdown(va, 1), 0, "shootdown of the page acknowledged");
    TEST_ASSERT_EQ(s_shoot_seen, 0xB0B0000000000BBBull, "remote CPU resolves the new frame after the round");
    TEST_ASSERT(tlb_test_rounds() >= rounds0 + 2u, "both rounds completed with a remote target");

    TEST_ASSERT_EQ(vmm_map_page(va, fa, flags), 0, "leaf restored to frame A");
    s_shoot_seen = 0;
    TEST_ASSERT_EQ(tlb_shootdown(va, 1), 0, "restore round acknowledged");
    TEST_ASSERT_EQ(s_shoot_seen, 0xA11CE0000000AAAAull, "remote CPU back on frame A");

    /* A round nobody answered: the next, of another page, makes good for it. */
    TEST_ASSERT_EQ(vmm_map_page(va, fb, flags), 0, "leaf at frame B again");
    tlb_test_fail_next(1);
    TEST_ASSERT_EQ(tlb_shootdown(va, 1), -1, "a round that is not acknowledged");
    (void)tlb_test_fail_none();
    s_shoot_seen = 0;
    TEST_ASSERT_EQ(tlb_shootdown((uintptr_t)&s_shoot_seen, 1), 0, "the next one, of another page, is");
    TEST_ASSERT_EQ(s_shoot_seen, 0xB0B0000000000BBBull, "and leaves no CPU with the old translation");
    TEST_ASSERT_EQ(vmm_map_page(va, fa, flags), 0, "leaf restored to frame A");
    TEST_ASSERT_EQ(tlb_shootdown(va, 1), 0, "on every CPU");
    tlb_test_set_remote_probe(0, (void (*)(void *))0, (void *)0);

    TEST_ASSERT_EQ(kstack_free(va, 1), 0, "test stack released");
    pmm_free_frame(fb);
}

static volatile int s_guard_probe_rc, s_guard_next_rc;

/* Fault-recoverable reads (never a guard panic): the page at s_shoot_va, then
 * the one above it. */
static void guard_probe_read(void *arg)
{
    uint8_t b;

    (void)arg;
    s_guard_probe_rc = __kread_u8(&b, (const void *)s_shoot_va);
    s_guard_next_rc = __kread_u8(&b, (const void *)(s_shoot_va + 4096u));
}

/* A CPU that has the future guard page's translation cached is refused there
 * once the install returns, while the stack above it stays usable; after the
 * release it reaches the page again. */
static void test_stack_guard_refused_remotely(void)
{
    uint32_t me = smp_cpu_id(), t, target = MAX_CPUS;
    uintptr_t phys, va;

    for (t = 0; t < MAX_CPUS; t++)
        if (t != me && smp_cpu_is_online(t)) { target = t; break; }
    if (target == MAX_CPUS) { TEST_SKIP("one CPU online: no remote TLB"); return; }
    phys = pmm_alloc_contiguous(2);
    if (!phys) { TEST_SKIP("pmm_alloc_contiguous(2) failed"); return; }
    va = (uintptr_t)mm_phys_to_hhdm(phys);
    s_shoot_va = va;

    /* Warm it on the target. The round flushes an unrelated page. */
    tlb_test_set_remote_probe(target, guard_probe_read, (void *)0);
    s_guard_probe_rc = s_guard_next_rc = -2;
    TEST_ASSERT_EQ(tlb_shootdown((uintptr_t)&s_shoot_seen, 1), 0, "warm-up round acknowledged");
    TEST_ASSERT_EQ(s_guard_probe_rc, 0, "target reads the page before the guard exists");

    /* The probe runs inside the install's own round, after its flush. */
    s_guard_probe_rc = s_guard_next_rc = -2;
    TEST_ASSERT_EQ(vmm_install_stack_guard(va, phys, "TEST: remote guard"), VMM_GUARD_OK, "guard installed");
    TEST_ASSERT_EQ(s_guard_probe_rc, -1, "target is refused at the guard");
    TEST_ASSERT_EQ(s_guard_next_rc, 0, "target still reads the page above it");

    TEST_ASSERT_EQ(vmm_uninstall_stack_guard(va, phys), 0, "guard released");
    s_guard_probe_rc = -2;
    TEST_ASSERT_EQ(tlb_shootdown((uintptr_t)&s_shoot_seen, 1), 0, "last round acknowledged");
    TEST_ASSERT_EQ(s_guard_probe_rc, 0, "target reads the released page");
    tlb_test_set_remote_probe(0, (void (*)(void *))0, (void *)0);
    pmm_free_contiguous(phys, 2);
}

/* kstack_alloc: the stack is a direct-map address, its bottom page is a
 * labelled guard with no HHDM leaf, the install ran a shootdown round when
 * another CPU was online, and kstack_free restores the leaf and retires the
 * registration before the frames go back. */
/* A stack guard whose shootdown round fails is never reported: with the leaf
 * restorable the install withdraws it (UNAVAILABLE, frame reusable); with the
 * restore failing too it keeps the guard and says the frame is NOT reusable
 * (VA_UNSAFE), because a freed frame with no direct-map leaf faults its next
 * owner. */
/* A user root may replace entries only in a directory it owns: its first-GiB
 * PD (vmm_create_user_pml4) is its own; the direct map's directory and the
 * kernel root's own are shared, and a table copied into one of those would
 * have replaced the kernel's entry for every process. */
static void test_user_root_pd_ownership(void)
{
    uintptr_t root = vmm_create_user_pml4();
    uintptr_t hhdm_va = (uintptr_t)mm_phys_to_hhdm(0x200000u);

    if (!root) {
        TEST_SKIP("vmm_create_user_pml4 failed");
        return;
    }
    TEST_ASSERT_EQ(vmm_test_root_owns_pd(root, USER_ELF_BASE), 1, "user root owns its first-GiB directory");
    TEST_ASSERT_EQ(vmm_test_root_owns_pd(root, hhdm_va), 0, "direct-map directory is the kernel's, shared");
    TEST_ASSERT_EQ(vmm_test_root_owns_pd(vmm_get_kernel_cr3() & PTE_ADDR_MASK, USER_ELF_BASE), 0,
                   "the kernel root owns nothing on a user root's behalf");
    vmm_destroy_user_pml4(root);
}

/* vmm_remap_user_page writes only a root-owned table, and hands back the
 * private frame it replaces so the caller frees it (exec freeing a fork
 * child's stack frames) instead of leaving it reachable or leaked. */
static void test_remap_user_page_ownership(void)
{
    uintptr_t root = vmm_create_user_pml4();
    uintptr_t f1 = pmm_alloc_frame(), f2 = pmm_alloc_frame(), old = 1;
    uintptr_t hhdm_va = (uintptr_t)mm_phys_to_hhdm(0x200000u);

    if (!root || !f1 || !f2) {
        if (root) vmm_destroy_user_pml4(root);
        if (f1) pmm_free_frame(f1);
        if (f2) pmm_free_frame(f2);
        TEST_SKIP("allocation failed");
        return;
    }
    TEST_ASSERT_EQ(vmm_remap_user_page(root, USER_ELF_BASE, f1, VMM_FLAG_WRITABLE, &old), 0,
                   "remap in the root's image PT");
    TEST_ASSERT_EQ((uint64_t)old, 0ull, "identity frame replaced: nothing private to free");
    TEST_ASSERT_EQ(vmm_remap_user_page(root, USER_ELF_BASE, f2, VMM_FLAG_WRITABLE, &old), 0, "second remap");
    TEST_ASSERT_EQ((uint64_t)old, (uint64_t)f1, "private frame replaced is handed back");
    pmm_free_frame(f1);
    old = 1;
    TEST_ASSERT_EQ(vmm_remap_user_page(root, hhdm_va, f1, VMM_FLAG_WRITABLE, &old), -1, "shared kernel table refused");
    TEST_ASSERT_EQ((uint64_t)old, 0ull, "refused remap hands back nothing");
    TEST_ASSERT_EQ(vmm_get_physical(hhdm_va), 0x200000ull, "kernel direct map untouched");
    vmm_destroy_user_pml4(root);   /* frees f2 with the root (PAGE_OWNED) */
}

static void test_stack_guard_failed_shootdown(void)
{
    uintptr_t phys = pmm_alloc_contiguous(2);
    uintptr_t va;
    int rc;

    if (!phys) {
        TEST_SKIP("pmm_alloc_contiguous(2) failed");
        return;
    }
    va = (uintptr_t)mm_phys_to_hhdm(phys);
    /* Split first, so the next vmm_map_page() on this CPU is the rollback's. */
    TEST_ASSERT_EQ(vmm_split_huge_page(va), 0, "direct-map page split ahead of the install");

    tlb_test_fail_next(1);
    rc = vmm_install_stack_guard(va, phys, "TEST: failed-round guard");
    (void)tlb_test_fail_none();
    TEST_ASSERT_EQ(rc, VMM_GUARD_UNAVAILABLE, "failed round: guard withdrawn, frame reusable");
    TEST_ASSERT_EQ(vmm_get_physical(va), (uint64_t)phys, "withdrawn guard: leaf restored");
    TEST_ASSERT(vmm_guard_page_label(va) == (const char *)0, "withdrawn guard: registration retired");

    tlb_test_fail_next(1);
    vmm_test_stack_guard_restore_fail_next();
    TEST_KLOG_EXPECT("mm", "could not be restored -- keeping frame");
    rc = vmm_install_stack_guard(va, phys, "TEST: failed-round guard");
    (void)tlb_test_fail_none();
    TEST_ASSERT_EQ(rc, VMM_GUARD_VA_UNSAFE, "failed round and failed restore: frame NOT reusable");
    TEST_ASSERT_EQ(vmm_get_physical(va), 0ull, "unrestored guard: leaf still absent");
    TEST_ASSERT(vmm_guard_page_label(va) != (const char *)0, "unrestored guard: still registered");

    /* Clean up through the normal release, which restores and retires it. */
    TEST_ASSERT_EQ(vmm_uninstall_stack_guard(va, phys), 0, "release restores the kept guard");
    TEST_ASSERT_EQ(vmm_get_physical(va), (uint64_t)phys, "released: leaf back");
    pmm_free_contiguous(phys, 2);
}

static void test_kstack_guard_lifecycle(void)
{
    static const char label[] = "GUARD: kstack lifecycle test";
    uint32_t c, others = 0u;
    uint64_t rounds0 = tlb_test_rounds();
    uintptr_t base, guard, gphys;
    const char *got;

    for (c = 0; c < MAX_CPUS; c++)
        others += (c != smp_cpu_id() && smp_cpu_is_online(c)) ? 1u : 0u;
    base = kstack_alloc(2, label);
    if (!base) { TEST_SKIP("no frames for a guarded stack"); return; }
    guard = base - KSTACK_PAGE_SIZE;
    gphys = mm_hhdm_to_phys((const void *)guard);
    TEST_ASSERT(kstack_is_direct_map(base), "stack is a direct-map address");
    TEST_ASSERT(base >= MM_HHDM_BASE, "stack lies in the HHDM window");
    TEST_ASSERT_EQ(vmm_get_physical(guard), 0ull, "guard page has no HHDM leaf");
    got = vmm_guard_page_label(guard);
    TEST_ASSERT(got == label, "guard page carries its label");
    TEST_ASSERT_EQ(vmm_get_physical(base), gphys + KSTACK_PAGE_SIZE, "usable pages stay mapped");
    if (others)
        TEST_ASSERT(tlb_test_rounds() > rounds0, "install shot the guard down on the other CPUs");

    TEST_ASSERT_EQ(kstack_free(base, 2), 0, "release succeeds");
    TEST_ASSERT_EQ(vmm_get_physical(guard), (uint64_t)gphys, "release restored the guard's HHDM leaf");
    TEST_ASSERT(vmm_query_flags(guard) & VMM_FLAG_WRITABLE, "restored leaf is writable");
    TEST_ASSERT(vmm_guard_page_label(guard) == (const char *)0, "registration retired");
    TEST_KLOG_EXPECT("mm", "not restored -- keeping its frames");
    TEST_ASSERT_EQ(kstack_free(base, 2), -1, "a second release is refused, nothing freed twice");
}

static void test_vmm_set_ro(void)
{
    /* W^X (TODO-27 sec3): vmm_set_ro clears WRITABLE, keeps PRESENT + phys. */
    const uintptr_t base = 0xFFFFFFFF70000000ULL;   /* unused by the kernel */
    uintptr_t frame = pmm_alloc_frame();
    if (!frame) { TEST_SKIP("pmm_alloc_frame failed"); return; }
    TEST_ASSERT_EQ(vmm_map_page(base, frame, VMM_KERNEL_RW), 0, "mapped writable");
    int rc = vmm_set_ro(base, 4096);
    TEST_ASSERT(rc == 0, "vmm_set_ro succeeds on a mapped page");
    uint64_t f = vmm_query_flags(base);
    TEST_ASSERT((f & VMM_FLAG_PRESENT) != 0, "vmm_set_ro keeps the page present");
    TEST_ASSERT((f & VMM_FLAG_WRITABLE) == 0, "vmm_set_ro clears the WRITABLE bit");
    TEST_ASSERT(vmm_get_physical(base) == frame, "vmm_set_ro preserves the mapping");
    /* overflow / size rejection */
    TEST_ASSERT(vmm_set_ro(base, 0x800000000000ULL) == -1, "vmm_set_ro rejects oversized range");
    vmm_unmap_page(base, 1);
}

/* A read-only leaf, or a read-only table above a writable leaf, both refuse a
 * store, so both must read as not writable. */
static void test_vmm_page_writable(void)
{
    const uintptr_t va = 0xFFFFFFFF70000000ULL;   /* unused by the kernel; restored below */
    uintptr_t frame = pmm_alloc_frame();
    uint64_t root, saved, *t;
    uint32_t shift;

    if (!frame) { TEST_SKIP("pmm_alloc_frame failed"); return; }
    TEST_ASSERT_EQ(vmm_page_writable(va), 0, "unmapped: not writable");
    if (vmm_map_page(va, frame, VMM_KERNEL_RO) != 0) {   /* no frame for a table: nothing to walk */
        pmm_free_frame(frame);
        TEST_SKIP("no frame for the test page's tables");
        return;
    }
    TEST_ASSERT_EQ(vmm_page_writable(va), 0, "read-only leaf: not writable");
    vmm_unmap_page(va, 0);
    /* The tables stay, so this map allocates nothing and the walk below finds every level. */
    TEST_ASSERT_EQ(vmm_map_page(va, frame, VMM_KERNEL_RW), 0, "mapped writable");
    TEST_ASSERT(vmm_page_writable(va), "writable at every level");

    __asm__ volatile("mov %%cr3, %0" : "=r"(root));
    t = (uint64_t *)mm_phys_to_hhdm(root & PTE_ADDR_MASK);
    for (shift = 39; shift > 21; shift -= 9)
        t = (uint64_t *)mm_phys_to_hhdm(t[(va >> shift) & 511u] & PTE_ADDR_MASK);
    /* t is the page directory: only this test's page lies under this entry. */
    saved = t[(va >> 21) & 511u];
    t[(va >> 21) & 511u] = saved & ~VMM_FLAG_WRITABLE;
    TEST_ASSERT_EQ(vmm_page_writable(va), 0, "read-only table above a writable leaf: not writable");
    t[(va >> 21) & 511u] = saved;
    TEST_ASSERT(vmm_page_writable(va), "restored");
    vmm_unmap_page(va, 1);
}

static void test_vmm_set_nx(void)
{
    /* W^X (TODO-27 sec3): vmm_set_nx sets NX (when the CPU supports it), keeps
     * WRITABLE + PRESENT + phys. */
    const uintptr_t base = 0xFFFFFFFF70000000ULL;   /* unused by the kernel */
    uintptr_t frame = pmm_alloc_frame();
    if (!frame) { TEST_SKIP("pmm_alloc_frame failed"); return; }
    TEST_ASSERT_EQ(vmm_map_page(base, frame, VMM_KERNEL_RW), 0, "mapped writable");
    int rc = vmm_set_nx(base, 4096);
    TEST_ASSERT(rc == 0, "vmm_set_nx succeeds on a mapped page");
    uint64_t f = vmm_query_flags(base);
    TEST_ASSERT((f & VMM_FLAG_PRESENT) != 0, "vmm_set_nx keeps the page present");
    TEST_ASSERT((f & VMM_FLAG_WRITABLE) != 0, "vmm_set_nx preserves WRITABLE");
    if (cpu_has(CPU_FEATURE_NX))
        TEST_ASSERT((f & VMM_FLAG_NX) != 0, "vmm_set_nx sets the NX bit");
    else
        TEST_ASSERT((f & VMM_FLAG_NX) == 0, "vmm_set_nx no-ops NX when CPU lacks it");
    TEST_ASSERT(vmm_get_physical(base) == frame, "vmm_set_nx preserves the mapping");
    vmm_unmap_page(base, 1);
}

/* Kernel-image W^X (TODO-10 S17): kernel_wx_protect/kernel_rodata_protect ran
 * at boot (Phase 1). These read the LIVE PTE state (read-only -- they do NOT
 * call the protect functions). */
extern char __text_start[];
extern char __rodata_start[];

static void test_wx_text_ro(void)
{
    uint64_t f = vmm_query_flags((uintptr_t)__text_start);
    TEST_ASSERT((f & VMM_FLAG_PRESENT) != 0, ".text page is present");
    TEST_ASSERT((f & VMM_FLAG_WRITABLE) == 0, ".text is read-only (WRITABLE clear) after W^X");
    TEST_ASSERT((f & VMM_FLAG_NX) == 0, ".text stays executable (NX clear)");
}

static void test_wx_rodata_ro(void)
{
    uint64_t f = vmm_query_flags((uintptr_t)__rodata_start);
    TEST_ASSERT((f & VMM_FLAG_PRESENT) != 0, ".rodata page is present");
    TEST_ASSERT((f & VMM_FLAG_WRITABLE) == 0, ".rodata is read-only after W^X");
    if (cpu_has(CPU_FEATURE_NX))
        TEST_ASSERT((f & VMM_FLAG_NX) != 0, ".rodata is NX (already set by nx_policy)");
}

static void test_wx_rodata_str_covered(void)
{
    /* A string literal lands in an ORPHAN .rodata.str1.* section. The linker
     * collects *(.rodata .rodata.*) into [__rodata_start,__rodata_end), so it
     * must also be read-only -- this proves the orphan sections are covered
     * (the design-review gap where only *(.rodata) was protected). */
    volatile const char *lit = "wx-rodata-orphan-coverage-marker";
    uint64_t f = vmm_query_flags((uintptr_t)lit);
    TEST_ASSERT((f & VMM_FLAG_PRESENT) != 0, "string-literal page is present");
    TEST_ASSERT((f & VMM_FLAG_WRITABLE) == 0, "rodata string literal is read-only (orphan .rodata.* section covered)");
}

/* Const refusal sentinel in .firmware_capsule_refused -- an allocated,
 * non-writable section the linker places between .rodata and .data.
 * __rodata_end is pinned to the .data start so the W^X read-only span
 * brackets these immutable sections too; this proves that coverage. */
extern const uint8_t firmware_capsule_refusal_sentinel;

static void test_wx_immutable_alloc_covered(void)
{
    uint64_t f = vmm_query_flags((uintptr_t)&firmware_capsule_refusal_sentinel);
    TEST_ASSERT((f & VMM_FLAG_PRESENT) != 0, "immutable alloc section page is present");
    TEST_ASSERT((f & VMM_FLAG_WRITABLE) == 0,
                ".firmware_capsule_refused is read-only (immutable section between .rodata and .data covered)");
}

void test_register_vmm(void)
{
    test_suite_register_cat("VMM: W^X .text RO", test_wx_text_ro, TEST_CAT_MM);
    test_suite_register_cat("VMM: W^X .rodata RO", test_wx_rodata_ro, TEST_CAT_MM);
    test_suite_register_cat("VMM: W^X rodata orphan-section covered", test_wx_rodata_str_covered, TEST_CAT_MM);
    test_suite_register_cat("VMM: W^X immutable alloc section covered", test_wx_immutable_alloc_covered, TEST_CAT_MM);
    test_suite_register_cat("VMM: map/read/unmap", test_vmm_map_roundtrip, TEST_CAT_MM);
    test_suite_register_cat("VMM: mmio_wc map/write", test_vmm_map_mmio_wc, TEST_CAT_MM);
    test_suite_register_cat("VMM: mmio map arg reject", test_vmm_map_mmio_reject, TEST_CAT_MM);
    test_suite_register_cat("VMM: split huge page", test_vmm_split_huge_page, TEST_CAT_MM);
    test_suite_register_cat("VMM: set_ro clears WRITABLE", test_vmm_set_ro, TEST_CAT_MM);
    test_suite_register_cat("VMM: a store needs write at every level", test_vmm_page_writable, TEST_CAT_MM);
    test_suite_register_cat("VMM: set_nx sets NX", test_vmm_set_nx, TEST_CAT_MM);
    test_suite_register_cat("VMM: guard page install", test_vmm_guard_page_install, TEST_CAT_MM);
    test_suite_register_cat("VMM: guard table saturation refuses install",
                            test_vmm_guard_page_saturation, TEST_CAT_MM);
    test_suite_register_cat("VMM: guard uninstall refuses aliased mapping",
                            test_vmm_guard_page_alias_refused, TEST_CAT_MM);
    test_suite_register_cat("VMM: a guard never touches a VA it does not own",
                            test_vmm_guard_page_unregistered_refused, TEST_CAT_MM);
    test_suite_register_cat("VMM: map_user_page roundtrip",
                            test_vmm_map_user_page_roundtrip, TEST_CAT_MM);
    test_suite_register_cat("VMM: fault-inject vmm_map_fail_next",
                            test_vmm_map_fault_inject, TEST_CAT_MM);
    test_suite_register_cat("VMM: fault-inject task-filter",
                            test_vmm_map_fault_inject_task_filter, TEST_CAT_MM);
    test_suite_register_cat("VMM: fault-inject max-injections cap",
                            test_vmm_map_fault_inject_max_cap, TEST_CAT_MM);
    test_suite_register_cat("VMM: user PML4 create/destroy U-S bits",
                            test_vmm_user_pml4_create_destroy, TEST_CAT_MM);
    test_suite_register_cat("VMM: user PML4 identity map is supervisor-only",
                            test_vmm_user_pml4_identity_is_supervisor, TEST_CAT_MM);
    test_suite_register_cat("VMM: set_user_page sets User bit",
                            test_vmm_set_user_page_sets_bit, TEST_CAT_MM);
    test_suite_register_cat("VMM: set_user_page copies a shared kernel table",
                            test_vmm_set_user_page_shared_table, TEST_CAT_MM);
    test_suite_register_cat("VMM: shootdown clears a remote cached translation",
                            test_tlb_shootdown_remote_stale, TEST_CAT_MM);
    test_suite_register_cat("VMM: stack guard refused on a remote CPU",
                            test_stack_guard_refused_remotely, TEST_CAT_MM);
    test_suite_register_cat("VMM: kstack guard install and release",
                            test_kstack_guard_lifecycle, TEST_CAT_MM);
    test_suite_register_cat("VMM: a user root replaces entries only in its own directory",
                            test_user_root_pd_ownership, TEST_CAT_MM);
    test_suite_register_cat("VMM: user remap writes only root-owned tables",
                            test_remap_user_page_ownership, TEST_CAT_MM);
    test_suite_register_cat("VMM: stack guard with a failed shootdown is never reported",
                            test_stack_guard_failed_shootdown, TEST_CAT_MM);
}

#endif /* KERNEL_TESTS */
