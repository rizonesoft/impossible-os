/* ============================================================================
 * test_vmm.c -- VMM unit tests (map, read, unmap round-trip)
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/mm/pmm.h"
#include "libc/string.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/mmap.h"
#include "kernel/mm/user_vm.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/kstack.h"
#include "kernel/mm/tlb.h"
#include "kernel/pe_loader.h"
#include "kernel/nt/nt_memory.h"
#include "kernel/nt/ssdt.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/nt/pledge.h"
#include "kernel/sched/syscall.h"
#include "kernel/sched/task.h"           /* task_fork */
#include "kernel/idt.h"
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
    TEST_ASSERT_EQ(vmm_uninstall_stack_guard(va, frame), VMM_GUARD_KEPT, "uninstall refuses a present alias");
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

/* A page mapped for a process: zeroed, its own, gone with the unmap. */
static void test_vmm_map_user_page_roundtrip(void)
{
    uintptr_t root = vmm_create_user_pml4(), frame = pmm_alloc_frame(), phys = 0;
    uint64_t free0, prot = 0;
    const uintptr_t va = 0x200000000ULL;

    if (!root || !frame) {
        vmm_destroy_user_pml4(root);
        if (frame)
            pmm_free_frame(frame);
        TEST_SKIP("no memory");
        return;
    }
    free0 = pmm_get_free_frames();
    *(volatile uint64_t *)mm_phys_to_hhdm(frame) = 0xDEADBEEF12345678ULL;
    TEST_ASSERT_EQ(vmm_map_user_page(root, va, frame), 0, "mapped");
    TEST_ASSERT_EQ(*(volatile uint64_t *)mm_phys_to_hhdm(frame), 0ULL, "zeroed");
    TEST_ASSERT_EQ(vmm_user_leaf(root, va, &phys, &prot), 1, "ring 3 reaches it");
    TEST_ASSERT_EQ((uint64_t)phys, (uint64_t)frame, "the frame given");
    TEST_ASSERT_EQ(prot, (uint64_t)(VMM_FLAG_WRITABLE | VMM_FLAG_NX), "writable data");
    TEST_ASSERT_EQ(vmm_map_user_page(root, va, frame), -1, "an occupied address is refused");
    TEST_ASSERT_EQ(vmm_get_physical(va), 0ULL, "the kernel root has no such page");
    vmm_unmap_user_page(root, va);
    TEST_ASSERT_EQ(vmm_user_leaf(root, va, &phys, &prot), 0, "unmapped");
    TEST_ASSERT_EQ(vmm_map_user_leaf(root, MM_USER_END, frame, VMM_USER_RW), -1, "no user page past the user half");
    TEST_ASSERT_EQ(vmm_map_user_leaf(root, MM_HHDM_BASE, frame, VMM_USER_RW), -1, "nor among the kernel's");
    vmm_destroy_user_pml4(root);
    TEST_ASSERT_EQ(pmm_get_free_frames(), free0 + 2u, "the frame and the root went back once each");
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

/* Two processes: an address means something else in each, or nothing. */
static void test_vmm_user_roots_are_apart(void)
{
    static const uintptr_t va[2] = { USER_ELF_BASE, 0x6000000000ULL };
    uint64_t free0 = pmm_get_free_frames(), prot;
    uintptr_t a = vmm_create_user_pml4(), b = vmm_create_user_pml4(), phys;
    uintptr_t f[4] = { pmm_alloc_frame(), pmm_alloc_frame(), pmm_alloc_frame(), pmm_alloc_frame() };
    uint32_t i;

    if (!a || !b || !f[0] || !f[1] || !f[2] || !f[3]) {
        vmm_destroy_user_pml4(a);
        vmm_destroy_user_pml4(b);
        for (i = 0; i < 4; i++)
            if (f[i]) pmm_free_frame(f[i]);
        TEST_SKIP("no memory");
        return;
    }
    for (i = 0; i < 2; i++) {
        TEST_ASSERT_EQ(vmm_map_user_page(a, va[i], f[i]), 0, "mapped in one process");
        TEST_ASSERT_EQ(vmm_user_leaf(b, va[i], &phys, &prot), 0, "the other has nothing there");
        TEST_ASSERT_EQ(vmm_map_user_page(b, va[i], f[2 + i]), 0, "and maps its own");
        TEST_ASSERT(vmm_user_leaf(a, va[i], &phys, &prot) && phys == f[i], "the first keeps its page");
        TEST_ASSERT(vmm_user_leaf(b, va[i], &phys, &prot) && phys == f[2 + i], "the second has another");
    }
    vmm_destroy_user_pml4(a);
    TEST_ASSERT(vmm_user_leaf(b, va[0], &phys, &prot) && phys == f[2], "the end of one leaves the other");
    vmm_destroy_user_pml4(b);
    TEST_ASSERT_EQ(pmm_get_free_frames(), free0, "both give every page and table back");
}

/* A copy has the source's own pages, with their content and protection, and
 * nothing it only shares; refused memory at any step, it leaves nothing. */
static void fill_with_index(void *page, uint64_t index, void *arg)
{
    memset(page, (int)(index + *(const uint32_t *)arg), 4096u);
}

/* The highest free range below an address, around mapped pages. */
static void test_vmm_user_free_below(void)
{
    const uintptr_t high = 0x10400000u, low = high - 0x600000u;
    uintptr_t root = vmm_create_user_pml4(), frame = pmm_alloc_frame();

    if (!root || !frame) {
        vmm_destroy_user_pml4(root);
        if (frame)
            pmm_free_frame(frame);
        TEST_SKIP("no memory");
        return;
    }
    TEST_ASSERT_EQ(vmm_user_free_below(root, low, high, 0x4000), high - 0x4000u, "an empty window");
    TEST_ASSERT_EQ(vmm_user_free_below(root, low, high, high - low), low, "all of it");
    TEST_ASSERT_EQ(vmm_user_free_below(root, low, high, high - low + 0x1000u), 0u, "but no more");
    TEST_ASSERT_EQ(vmm_map_user_leaf(root, high - 0x3000u, frame, VMM_USER_RO), 0, "a page near the top");
    TEST_ASSERT_EQ(vmm_user_free_below(root, low, high, 0x2000), high - 0x2000u, "above it");
    TEST_ASSERT_EQ(vmm_user_free_below(root, low, high, 0x3000), high - 0x6000u, "below it");
    /* A page shut off (no Present bit) is taken too; the run crosses tables. */
    TEST_ASSERT_EQ(vmm_map_user_leaf(root, high - 0x1FF000u, frame, 0), 0, "a page shut off");
    TEST_ASSERT_EQ(vmm_user_free_below(root, low, high, 0x200000u), high - 0x3FF000u, "a range over two tables");
    TEST_ASSERT_EQ(vmm_map_user_leaf(root, low, frame, VMM_USER_RO), 0, "the lowest page");
    TEST_ASSERT_EQ(vmm_user_free_below(root, low, high, 0x400000u), low + 0x1000u, "the last place");
    TEST_ASSERT_EQ(vmm_user_free_below(root, low, high, 0x401000u), 0u, "none");
    vmm_destroy_user_pml4(root);
    pmm_free_frame(frame);
}

/* Frames that follow one another, over two page tables: all of them or none. */
static void test_vmm_map_user_range(void)
{
    enum { PAGES = 40 };
    const uintptr_t base = 0x10000000u + 0x200000u - 3u * 4096u;
    uint64_t free0 = pmm_get_free_frames(), prot;
    uintptr_t root = vmm_create_user_pml4(), run = pmm_alloc_contiguous(PAGES), phys;
    uint32_t i, n, bad = 0, seed = 5;

    if (!root || !run) {
        vmm_destroy_user_pml4(root);
        for (i = 0; run && i < PAGES; i++)
            pmm_free_frame(run + i * 4096u);
        TEST_SKIP("no memory");
        return;
    }
    /* Page 20, in the second table, is taken; then the map is refused at it. */
    TEST_ASSERT_EQ(vmm_map_user_leaf(root, base + 20u * 4096u, run, VMM_USER_RO), 0, "one page there");
    for (n = 0; n < 2; n++) {
        if (n) {
            vmm_unmap_user_page(root, base + 20u * 4096u);
            vmm_map_fail_countdown_set(21);
        }
        TEST_ASSERT_EQ(vmm_map_user_range(root, base, run, PAGES, VMM_USER_RW | VMM_FLAG_PAGE_OWNED), -1,
                       "a page that cannot be mapped refuses the range");
        vmm_map_fail_countdown_clear();
        for (i = 0; i < PAGES; i++)
            bad += vmm_user_leaf(root, base + i * 4096u, &phys, &prot) != (n == 0 && i == 20);
        TEST_ASSERT_EQ(bad, 0u, "and nothing of it is left");
    }
    TEST_ASSERT_EQ(vmm_map_user_range(root, MM_USER_END - 4096u, run, 2, VMM_USER_RW), -1, "past the user half");

    TEST_ASSERT_EQ(vmm_map_user_range(root, base, run, PAGES, VMM_USER_RW | VMM_FLAG_PAGE_OWNED), 0, "mapped");
    for (i = 0; i < PAGES; i++)
        bad += vmm_user_leaf(root, base + i * 4096u, &phys, &prot) != 1 || phys != run + i * 4096u;
    TEST_ASSERT_EQ(bad, 0u, "each address has its own frame");
    vmm_unmap_user_range(root, base, PAGES);
    for (i = 0; i < PAGES; i++)
        bad += vmm_user_leaf(root, base + i * 4096u, &phys, &prot) != 0;
    TEST_ASSERT_EQ(bad, 0u, "a long range is unmapped whole");

    TEST_ASSERT_EQ(vmm_fill_user_pages(root, base, base + 4u * 4096u, VMM_USER_RW, fill_with_index, &seed), 0,
                   "filled by the caller");
    for (i = 0; i < 4; i++) {
        if (vmm_user_leaf(root, base + i * 4096u, &phys, &prot) != 1 ||
            ((const uint8_t *)mm_phys_to_hhdm(phys))[4095] != 5u + i)
            bad++;
    }
    TEST_ASSERT_EQ(bad, 0u, "each page with its own index");
    vmm_destroy_user_pml4(root);
    TEST_ASSERT_EQ(pmm_get_free_frames(), free0, "every frame went back");
}

static void test_vmm_fill_user_pages(void)
{
    const uintptr_t base = 0x10000000u + 0x200000u - 2u * 4096u;   /* across two tables */
    const uintptr_t end = base + 4u * 4096u;
    uint64_t free0 = pmm_get_free_frames(), prot;
    uintptr_t root, phys, last = 0;
    uint32_t n;

    /* Each page refused in turn, as no frame and as no mapping. */
    for (n = 0; n < 8; n++) {
        root = vmm_create_user_pml4();
        if (!root) {
            TEST_SKIP("no memory");
            return;
        }
        if (n & 1u)
            vmm_map_fail_countdown_set(n / 2u + 1u);
        else
            pmm_alloc_fail_countdown_set(n / 2u + 1u);
        TEST_ASSERT_EQ(vmm_fill_user_pages(root, base, end, VMM_USER_RW, NULL, NULL), -1, "a page that cannot be made");
        pmm_alloc_fail_countdown_clear();
        vmm_map_fail_countdown_clear();
        vmm_destroy_user_pml4(root);
        TEST_ASSERT_EQ(pmm_get_free_frames(), free0, "the rest went back");
    }

    root = vmm_create_user_pml4();
    if (!root) {
        TEST_SKIP("no memory");
        return;
    }
    if (vmm_fill_user_pages(root, base, end, VMM_USER_RW, NULL, NULL) != 0) {
        TEST_ASSERT(0, "filled");
        vmm_destroy_user_pml4(root);
        return;
    }
    for (n = 0; n < 4; n++) {
        if (!vmm_user_leaf(root, base + n * 4096u, &phys, &prot)) {
            TEST_ASSERT(0, "a page each");
            break;
        }
        TEST_ASSERT(phys != last, "in its own frame");
        TEST_ASSERT_EQ(*(const uint64_t *)mm_phys_to_hhdm(phys), 0ull, "of zeros");
        last = phys;
    }
    TEST_ASSERT_EQ(vmm_user_leaf(root, end, &phys, &prot), 0, "and none after");
    TEST_ASSERT_EQ(vmm_fill_user_pages(root, base, end, VMM_USER_RW, NULL, NULL), -1, "not over pages already there");

    /* A range that starts before them and ends after them. */
    vmm_unmap_user_range(root, base + 4096u, 2);
    TEST_ASSERT_EQ(vmm_user_leaf(root, base, &phys, &prot), 1, "the page before stays");
    TEST_ASSERT_EQ(vmm_user_leaf(root, base + 4096u, &phys, &prot), 0, "the last of one table goes");
    TEST_ASSERT_EQ(vmm_user_leaf(root, base + 2u * 4096u, &phys, &prot), 0, "and the first of the next");
    TEST_ASSERT_EQ(vmm_user_leaf(root, base + 3u * 4096u, &phys, &prot), 1, "the page after stays");
    vmm_unmap_user_range(root, base - 0x400000u, 4096u);
    TEST_ASSERT_EQ(vmm_user_leaf(root, base, &phys, &prot), 0, "a range over absent tables takes the rest");
    TEST_ASSERT_EQ(vmm_user_leaf(root, base + 3u * 4096u, &phys, &prot), 0, "in both tables");
    vmm_destroy_user_pml4(root);
    TEST_ASSERT_EQ(pmm_get_free_frames(), free0, "all its own");
}

static void test_vmm_copy_user_pages(void)
{
    enum { RW = 0, RO = 1, SHARED = 2, SKIPPED = 3, PAGES = 4 };
    const uintptr_t base = USER_ELF_BASE;
    uint64_t free0 = pmm_get_free_frames(), prot;
    uintptr_t src = vmm_create_user_pml4(), dst, phys, f[PAGES];
    uint32_t i, j, n, bad = 0, made = 0;

    for (i = 0; i < PAGES; i++) {
        f[i] = pmm_alloc_frame();
        made += f[i] != 0;
    }
    if (!src || made != PAGES) {
        vmm_destroy_user_pml4(src);
        for (i = 0; i < PAGES; i++)
            if (f[i]) pmm_free_frame(f[i]);
        TEST_SKIP("no memory");
        return;
    }
    for (i = 0; i < PAGES; i++) {
        uint64_t bits = i == SHARED ? VMM_USER_RW
                      : i == RO ? VMM_FLAG_PRESENT | VMM_FLAG_USER | VMM_FLAG_NX | VMM_FLAG_PAGE_OWNED
                      : VMM_USER_RW | VMM_FLAG_PAGE_OWNED;

        for (j = 0; j < 4096; j++)
            ((uint8_t *)mm_phys_to_hhdm(f[i]))[j] = (uint8_t)(j * 7u + 3u + i);
        TEST_ASSERT_EQ(vmm_map_user_leaf(src, base + i * 4096u, f[i], bits), 0, "source page");
    }

    /* Two pages: the frame, then the mapping, refused for each in turn. */
    for (n = 0; n < 4; n++) {
        uint64_t before = pmm_get_free_frames();

        dst = vmm_create_user_pml4();
        if (n & 1u)
            vmm_map_fail_countdown_set(n / 2u + 1u);
        else
            pmm_alloc_fail_countdown_set(n / 2u + 1u);
        TEST_ASSERT_EQ(vmm_copy_user_pages(src, dst, base + SKIPPED * 4096u, base + PAGES * 4096u), -1,
                       "a page that cannot be copied");
        pmm_alloc_fail_countdown_clear();
        vmm_map_fail_countdown_clear();
        vmm_destroy_user_pml4(dst);
        TEST_ASSERT_EQ(pmm_get_free_frames(), before, "the rest went back");
    }

    dst = vmm_create_user_pml4();
    TEST_ASSERT_EQ(vmm_copy_user_pages(src, dst, base + SKIPPED * 4096u, base + PAGES * 4096u), 0, "copied");
    for (i = RW; i <= RO; i++) {
        TEST_ASSERT_EQ(vmm_user_leaf(dst, base + i * 4096u, &phys, &prot), 1, "a page of the source's own");
        TEST_ASSERT(phys != f[i], "in another frame");
        for (j = 0; j < 4096; j++)
            bad += ((const uint8_t *)mm_phys_to_hhdm(phys))[j] != (uint8_t)(j * 7u + 3u + i);
        TEST_ASSERT_EQ(prot, (uint64_t)(i == RO ? VMM_FLAG_NX : VMM_FLAG_WRITABLE), "protected alike");
    }
    TEST_ASSERT_EQ(bad, 0u, "with its content");
    TEST_ASSERT_EQ(vmm_user_leaf(dst, base + SHARED * 4096u, &phys, &prot), 0, "not a shared page");
    TEST_ASSERT_EQ(vmm_user_leaf(dst, base + SKIPPED * 4096u, &phys, &prot), 0, "nor one to skip");
    vmm_destroy_user_pml4(dst);
    vmm_destroy_user_pml4(src);
    pmm_free_frame(f[SHARED]);
    TEST_ASSERT_EQ(pmm_get_free_frames(), free0, "and every frame comes back");
}

/* ---- Stack guards and the cross-CPU shootdown (higher-half startup) ---- */

static volatile uintptr_t s_shoot_va;
static volatile uint64_t  s_shoot_seen;

static int probe_off(void)
{
    return tlb_test_clear_remote_probe(TLB_SHOOTDOWN_TIMEOUT_MS * 1000u);
}

static void shoot_probe_read(void *arg)
{
    uint8_t b[8];
    uint64_t v = 0;
    uint32_t i;

    (void)arg;
    /* A read that cannot fault: a CPU that comes to this late finds any page. */
    for (i = 0; i < sizeof(b); i++) {
        if (__kread_u8(&b[i], (const void *)(s_shoot_va + i)) != 0)
            return;
        v |= (uint64_t)b[i] << (8u * i);
    }
    s_shoot_seen = v;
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
    int rc;

    for (t = 0; t < MAX_CPUS; t++)
        if (t != me && smp_cpu_is_online(t)) { target = t; break; }
    if (target == MAX_CPUS) { TEST_SKIP("one CPU online: no remote TLB to shoot down"); return; }
    if (probe_off() != 0) { TEST_ASSERT(0, "a probe of another test is still running"); return; }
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
    rc = vmm_map_page(va, fa, flags);
    if (rc == 0)
        rc = tlb_shootdown(va, 1);
    TEST_ASSERT_EQ(rc, 0, "leaf restored to frame A on every CPU");
    if (probe_off() != 0)
        rc = -1;
    TEST_ASSERT_EQ(rc, 0, "and no probe is left running");
    if (rc != 0)
        return;         /* a CPU may still reach frame B here: both stay */

    TEST_ASSERT_EQ(kstack_free(va, 1), 0, "test stack released");
    pmm_free_frame(fb);
}

/* The TSC has stopped and a CPU does not answer: the round still ends, as a
 * failure, and the next one makes good for it. */
static void test_tlb_shootdown_ends_on_a_stopped_tsc(void)
{
    uint64_t flags;
    uint32_t me;
    int lost, next;

    if ((smp_online_mask() & (smp_online_mask() - 1u)) == 0u) {
        TEST_SKIP("one CPU online: no CPU to leave a round unanswered");
        return;
    }
    TEST_KLOG_SUPPRESS("smp");
    flags = local_irq_save();
    me = smp_cpu_id();
    tlb_test_lose(me, 1);
    smp_wait_test_freeze(me, 1000u);
    lost = tlb_shootdown((uintptr_t)&s_shoot_seen, 1);
    smp_wait_test_freeze(me, 0);
    tlb_test_lose(me, 0);
    local_irq_restore(flags);
    next = tlb_shootdown((uintptr_t)&s_shoot_seen, 1);
    TEST_ASSERT_EQ((uint64_t)(int64_t)lost, (uint64_t)(int64_t)-1, "an unanswered round fails without a counter");
    TEST_ASSERT_EQ((uint64_t)(int64_t)next, 0ull, "and the next is answered");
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
    int rc;
    uint32_t me = smp_cpu_id(), t, target = MAX_CPUS;
    uintptr_t phys, va;

    for (t = 0; t < MAX_CPUS; t++)
        if (t != me && smp_cpu_is_online(t)) { target = t; break; }
    if (target == MAX_CPUS) { TEST_SKIP("one CPU online: no remote TLB"); return; }
    if (probe_off() != 0) { TEST_ASSERT(0, "a probe of another test is still running"); return; }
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
    rc = vmm_install_stack_guard(va, phys, "TEST: remote guard");
    TEST_ASSERT_EQ(rc, VMM_GUARD_OK, "guard installed");
    if (rc != VMM_GUARD_OK) {
        if (probe_off() != 0)
            return;     /* a CPU may still read the run: it stays */
        if (rc == VMM_GUARD_UNAVAILABLE)
            pmm_free_contiguous(phys, 2);
        else if (rc == VMM_GUARD_KEPT)
            (void)kstack_free(va + 4096u, 1);
        return;
    }
    TEST_ASSERT_EQ(s_guard_probe_rc, -1, "target is refused at the guard");
    TEST_ASSERT_EQ(s_guard_next_rc, 0, "target still reads the page above it");

    rc = vmm_uninstall_stack_guard(va, phys);
    TEST_ASSERT_EQ(rc, 0, "guard released");
    s_guard_probe_rc = -2;
    TEST_ASSERT_EQ(tlb_shootdown((uintptr_t)&s_shoot_seen, 1), 0, "last round acknowledged");
    TEST_ASSERT_EQ(s_guard_probe_rc, 0, "target reads the released page");
    if (probe_off() != 0) {
        TEST_ASSERT(0, "no probe is left running");
        return;
    }
    if (rc == 0)
        pmm_free_contiguous(phys, 2);
    else
        (void)kstack_free(va + 4096u, 1);   /* retried with the stacks */
}

/* A stack guard whose shootdown round fails is never reported: with the leaf
 * restorable the install withdraws it (UNAVAILABLE, frame reusable); with the
 * restore failing too it keeps the guard and says the frame is NOT reusable
 * (KEPT), because a freed frame with no direct-map leaf faults its next
 * owner. */
static void test_stack_guard_failed_shootdown(void)
{
    uintptr_t phys = pmm_alloc_contiguous(2);
    uintptr_t va;
    uint32_t unused;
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
    unused = tlb_test_fail_none();
    TEST_ASSERT_EQ(unused, 0, "the install's round failed");
    TEST_ASSERT_EQ(rc, VMM_GUARD_UNAVAILABLE, "failed round: guard withdrawn, frame reusable");
    TEST_ASSERT(vmm_query_flags(va) & VMM_FLAG_WRITABLE, "its page writable again");
    if (rc != VMM_GUARD_UNAVAILABLE || unused) {
        if (rc == VMM_GUARD_UNAVAILABLE)
            pmm_free_contiguous(phys, 2);
        else if (rc != VMM_GUARD_VA_UNSAFE)
            (void)kstack_free(va + 4096u, 1);   /* it owns the run from here */
        return;
    }
    TEST_ASSERT_EQ(vmm_get_physical(va), (uint64_t)phys, "withdrawn guard: leaf restored");
    TEST_ASSERT(vmm_guard_page_label(va) == (const char *)0, "withdrawn guard: registration retired");

    tlb_test_fail_next(1);
    vmm_test_stack_guard_restore_fail_next();
    TEST_KLOG_EXPECT("mm", "could not be restored -- keeping frame");
    rc = vmm_install_stack_guard(va, phys, "TEST: failed-round guard");
    (void)tlb_test_fail_none();
    TEST_ASSERT_EQ(vmm_test_stack_guard_restore_fail_none(), 0, "the restore was refused");
    TEST_ASSERT_EQ(rc, VMM_GUARD_KEPT, "failed round and failed restore: frame NOT reusable");
    if (rc == VMM_GUARD_UNAVAILABLE)
        pmm_free_contiguous(phys, 2);
    if (rc != VMM_GUARD_KEPT)
        return;
    TEST_ASSERT_EQ(vmm_get_physical(va), 0ull, "unrestored guard: leaf still absent");
    TEST_ASSERT(vmm_guard_page_label(va) != (const char *)0, "unrestored guard: still registered");

    /* Clean up through the normal release, which restores and retires it. */
    rc = vmm_uninstall_stack_guard(va, phys);
    TEST_ASSERT_EQ(rc, 0, "release restores the kept guard");
    TEST_ASSERT_EQ(vmm_get_physical(va), (uint64_t)phys, "released: leaf back");
    TEST_ASSERT(vmm_query_flags(va) & VMM_FLAG_WRITABLE, "and writable");
    TEST_ASSERT(vmm_guard_page_label(va) == (const char *)0, "released: registration retired");
    if (rc == 0)
        pmm_free_contiguous(phys, 2);
    else
        (void)kstack_free(va + 4096u, 1);
}

/* kstack_alloc: the stack is a direct-map address, its bottom page is a
 * labelled guard with no HHDM leaf, the install ran a shootdown round when
 * another CPU was online, and kstack_free gives the frames back. */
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

    /* The answer says its frames went back; another CPU may have them now. */
    __builtin_memset((void *)base, 0x5A, 2 * KSTACK_PAGE_SIZE);
    TEST_ASSERT_EQ(kstack_free(base, 2), KSTACK_FREED, "release succeeds");
    base = kstack_alloc(2, label);
    if (!base) { TEST_SKIP("no frames for a second guarded stack"); return; }
    for (c = 0u; c < 2u * KSTACK_PAGE_SIZE && *(const uint8_t *)(base + c) == 0u; c++)
        ;
    TEST_ASSERT_EQ(c, 2u * KSTACK_PAGE_SIZE, "a new stack holds nothing of what its frames held");
    TEST_ASSERT_EQ(kstack_free(base, 2), KSTACK_FREED, "and is released");
}

static void deferred_release_steps(void)
{
    static const char label[] = "GUARD: test deferred stack";
    uintptr_t base, guard, next;
    int armed;

    base = kstack_alloc(2, label);
    TEST_ASSERT(base != 0, "a guarded stack");
    if (!base)
        return;
    guard = base - KSTACK_PAGE_SIZE;
    vmm_test_stack_guard_restore_fail_next();
    TEST_KLOG_EXPECT("mm", "not restored -- keeping its frames");
    TEST_ASSERT_EQ(kstack_free(base, 2), KSTACK_DEFERRED, "refused restore: the stack is deferred");
    armed = vmm_test_stack_guard_restore_fail_none();
    TEST_ASSERT_EQ(armed, 0, "this release was the refused one");
    TEST_ASSERT(kstack_test_deferred(base), "deferred stack waits for a retry");
    if (armed || !kstack_test_deferred(base))
        return;
    TEST_ASSERT_EQ(vmm_get_physical(guard), 0ull, "its guard still stands");
    TEST_KLOG_EXPECT("mm", "is already released -- not freed again");
    TEST_ASSERT_EQ(kstack_free(base, 2), -1, "a waiting stack is not released twice");

    vmm_test_stack_guard_restore_fail_next();
    kstack_retry_deferred();
    TEST_ASSERT_EQ(vmm_test_stack_guard_restore_fail_none(), 0, "the retry was refused");
    TEST_ASSERT(kstack_test_deferred(base), "and leaves it waiting");
    TEST_ASSERT_EQ(kstack_test_frames(), 0, "none of its frames went back");

    /* The next stack anyone takes tries it, unasked. */
    next = kstack_alloc(2, label);
    TEST_ASSERT(!kstack_test_deferred(base), "taking a stack released the waiting one");
    TEST_ASSERT_EQ(kstack_test_frames(), 3, "its frames went back, once");
    TEST_ASSERT(next != 0, "and gave a stack");
    if (next)
        TEST_ASSERT_EQ(kstack_free(next, 2), KSTACK_FREED, "which is freed");
    (void)kstack_test_frames();

    /* An install that can neither finish nor undo itself defers its own run. */
    tlb_test_fail_next(1);
    vmm_test_stack_guard_restore_fail_next();
    TEST_KLOG_EXPECT("mm", "could not be restored -- keeping frame");
    next = kstack_alloc(2, label);
    armed = vmm_test_stack_guard_restore_fail_none();
    TEST_ASSERT_EQ(tlb_test_fail_none(), 0, "the install's shootdown was refused");
    TEST_ASSERT_EQ(armed, 0, "and so was its undo");
    TEST_ASSERT_EQ(next, 0ull, "no stack without its guard");
    if (next) { (void)kstack_free(next, 2); return; }
    TEST_ASSERT(kstack_test_first_deferred() != 0, "its run waits for a retry");
    kstack_retry_deferred();
    TEST_ASSERT_EQ(kstack_test_first_deferred(), 0ull, "which releases it");
    TEST_ASSERT_EQ(kstack_test_frames(), 3, "with all its frames");
}

/* A stack whose guard cannot be restored is kept for a later try, and its
 * frames go back once. */
static void test_kstack_deferred_release(void)
{
    kstack_test_begin();
    TEST_ASSERT_EQ(kstack_test_first_deferred(), 0ull, "no stack waits before the test");
    if (!kstack_test_first_deferred())
        deferred_release_steps();
    kstack_test_end();
}

/* A fork that fails after it took its child's stack gives that stack back. */
static void test_fork_failure_frees_stack(void)
{
    static struct interrupt_frame frame;
    struct task *self = task_current();
    uintptr_t root = vmm_create_user_pml4();
    int fired;

    TEST_ASSERT(root != 0, "a user root");
    if (!root)
        return;
    task_exec_test_replace_root(root);
    TEST_ASSERT_EQ(fault_site_arm_set(FI_ALLOC_PMM, FAULT_SITE_FORK_CHILD_PML4), 0, "fork's allocation armed");
    TEST_KLOG_EXPECT("sched", "task_fork: cannot copy PID");
    kstack_test_begin();
    TEST_ASSERT_EQ(task_fork(&frame), -1, "a fork with no memory for its child's root");
    kstack_test_end();
    fired = fault_site_arm_peek(FI_ALLOC_PMM) == 0;
    fault_site_arm_clear(FI_ALLOC_PMM);
    TEST_ASSERT_EQ(self->cr3, root, "the parent keeps its own root");
    task_exec_test_replace_root(0);
    TEST_ASSERT(fired, "it failed at that allocation");
    TEST_ASSERT_EQ(kstack_test_frames(), TASK_STACK_SIZE / 4096u + 1u, "the child's whole stack went back");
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

static void test_vmm_prot_flags_and_range_rollback(void)
{
    const uintptr_t base = 0xFFFFFFFF70010000ULL;
    uintptr_t f0, f1;
    uint64_t fl = 0;

    TEST_ASSERT_EQ(vmm_prot_to_flags(PROT_NONE, &fl), 0, "PROT_NONE translates");
    TEST_ASSERT_EQ(fl, 0ULL, "PROT_NONE clears PRESENT");
    TEST_ASSERT_EQ(vmm_prot_to_flags(PROT_READ, &fl), 0, "PROT_READ translates");
    TEST_ASSERT_EQ(fl, VMM_FLAG_PRESENT | VMM_FLAG_USER | VMM_FLAG_NX,
                   "PROT_READ sets PRESENT|USER|NX");
    TEST_ASSERT_EQ(vmm_prot_to_flags(PROT_READ | PROT_WRITE, &fl), 0, "PROT_RW translates");
    TEST_ASSERT_EQ(fl, VMM_FLAG_PRESENT | VMM_FLAG_USER | VMM_FLAG_WRITABLE | VMM_FLAG_NX,
                   "PROT_RW sets PRESENT|USER|WRITABLE|NX");
    TEST_ASSERT_EQ(vmm_prot_to_flags(PROT_READ | PROT_EXEC, &fl), 0, "PROT_RX translates");
    TEST_ASSERT_EQ(fl, VMM_FLAG_PRESENT | VMM_FLAG_USER,
                   "PROT_RX clears NX and WRITABLE");
    TEST_ASSERT_EQ(vmm_prot_to_flags(0x08u, &fl), -1, "unknown PROT bit rejected");

    f0 = pmm_alloc_frame();
    f1 = pmm_alloc_frame();
    if (!f0 || !f1) {
        if (f0) pmm_free_frame(f0);
        if (f1) pmm_free_frame(f1);
        TEST_SKIP("pmm_alloc_frame failed");
        return;
    }

    TEST_ASSERT_EQ(vmm_map_page(base, f0, VMM_KERNEL_RW), 0, "mapped page 0");
    /* Partial range (page 1 unmapped) must refuse with ZERO mutation to page 0. */
    TEST_ASSERT_EQ(vmm_protect_range(base, 2u * VMM_PAGE_SIZE, VMM_KERNEL_RO), -1,
                   "vmm_protect_range rejects range with unmapped tail page");
    TEST_ASSERT((vmm_query_flags(base) & VMM_FLAG_WRITABLE) != 0,
                "rejected partial range left page 0 writable");

    TEST_ASSERT_EQ(vmm_map_page(base + VMM_PAGE_SIZE, f1, VMM_KERNEL_RW), 0, "mapped page 1");
    /* Successful range transition: RW -> RO -> PROT_NONE (Present=0, phys kept) -> RW. */
    TEST_ASSERT_EQ(vmm_protect_range(base, 2u * VMM_PAGE_SIZE, VMM_KERNEL_RO), 0,
                   "vmm_protect_range RW -> RO succeeded");
    TEST_ASSERT((vmm_query_flags(base) & VMM_FLAG_WRITABLE) == 0 &&
                (vmm_query_flags(base + VMM_PAGE_SIZE) & VMM_FLAG_WRITABLE) == 0,
                "both pages read-only");
    TEST_ASSERT_EQ(vmm_protect_range(base, 2u * VMM_PAGE_SIZE, 0ULL), 0,
                   "vmm_protect_range RO -> PROT_NONE succeeded");
    TEST_ASSERT_EQ(vmm_query_flags(base) & VMM_FLAG_PRESENT, 0ULL,
                   "PROT_NONE cleared PRESENT on page 0");
    TEST_ASSERT_EQ(vmm_protect_range(base, 2u * VMM_PAGE_SIZE, VMM_KERNEL_RW), 0,
                   "vmm_protect_range PROT_NONE -> RW restored both pages");
    TEST_ASSERT_EQ(vmm_get_physical(base), f0, "page 0 physical frame preserved");
    TEST_ASSERT_EQ(vmm_get_physical(base + VMM_PAGE_SIZE), f1, "page 1 physical frame preserved");

    /* Consecutive forward + first recovery shootdown failure must retry
     * recovery (VMM_UNDO_TRIES=3) and restore every page coherently. */
    tlb_test_fail_next(2u);
    TEST_ASSERT_EQ(vmm_protect_range(base, 2u * VMM_PAGE_SIZE, VMM_KERNEL_RO), -1,
                   "vmm_protect_range fails on consecutive forward+recovery fault");
    TEST_ASSERT_EQ(tlb_test_fail_none(), 0u,
                   "both forward and first recovery shootdown faults were consumed");
    TEST_ASSERT((vmm_query_flags(base) & VMM_FLAG_WRITABLE) != 0 &&
                (vmm_query_flags(base + VMM_PAGE_SIZE) & VMM_FLAG_WRITABLE) != 0,
                "bounded recovery restored both pages to writable");

    /* Same consecutive forward+recovery guarantee on single-page vmm_protect(). */
    tlb_test_fail_next(2u);
    TEST_ASSERT_EQ(vmm_protect(base, VMM_KERNEL_RO), -1,
                   "vmm_protect fails when TLB shootdown fails");
    TEST_ASSERT_EQ(tlb_test_fail_none(), 0u,
                   "single-page forward and recovery shootdown faults consumed");
    TEST_ASSERT((vmm_query_flags(base) & VMM_FLAG_WRITABLE) != 0,
                "single-page bounded recovery restored page 0 to writable");

    /* Backed PROT_NONE -> RW and PROT_NONE -> RX rollback must restore Present=0
     * (all-zero prior protection bits tracked via VMM_WAS_VALID). */
    {
        const uint64_t pmask = VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE |
                               VMM_FLAG_USER | VMM_FLAG_NX;
        TEST_ASSERT_EQ(vmm_protect_range(base, 2u * VMM_PAGE_SIZE, 0ULL), 0,
                       "set both pages to PROT_NONE before rollback test");
        tlb_test_fail_next(1u);
        TEST_ASSERT_EQ(vmm_protect_range(base, 2u * VMM_PAGE_SIZE, VMM_KERNEL_RW), -1,
                       "PROT_NONE -> RW fails when shootdown fails");
        TEST_ASSERT_EQ(tlb_test_fail_none(), 0u, "PROT_NONE -> RW shootdown fault consumed");
        TEST_ASSERT_EQ(vmm_query_pte_raw(base) & pmask, 0ULL,
                       "rollback restored page 0 raw prot to PROT_NONE after RW failure");
        TEST_ASSERT_EQ(vmm_query_pte_raw(base + VMM_PAGE_SIZE) & pmask, 0ULL,
                       "rollback restored page 1 raw prot to PROT_NONE after RW failure");
        TEST_ASSERT_EQ(vmm_query_pte_raw(base) & PTE_ADDR_MASK, f0,
                       "page 0 raw frame preserved after PROT_NONE -> RW rollback");
        TEST_ASSERT_EQ(vmm_query_pte_raw(base + VMM_PAGE_SIZE) & PTE_ADDR_MASK, f1,
                       "page 1 raw frame preserved after PROT_NONE -> RW rollback");
        tlb_test_fail_next(1u);
        TEST_ASSERT_EQ(vmm_protect_range(base, 2u * VMM_PAGE_SIZE, VMM_FLAG_PRESENT), -1,
                       "PROT_NONE -> RX fails when shootdown fails");
        TEST_ASSERT_EQ(tlb_test_fail_none(), 0u, "PROT_NONE -> RX shootdown fault consumed");
        TEST_ASSERT_EQ(vmm_query_pte_raw(base) & pmask, 0ULL,
                       "rollback restored page 0 raw prot to PROT_NONE after RX failure");
        TEST_ASSERT_EQ(vmm_query_pte_raw(base + VMM_PAGE_SIZE) & pmask, 0ULL,
                       "rollback restored page 1 raw prot to PROT_NONE after RX failure");
        TEST_ASSERT_EQ(vmm_query_pte_raw(base) & PTE_ADDR_MASK, f0,
                       "page 0 raw frame preserved after PROT_NONE -> RX rollback");
        TEST_ASSERT_EQ(vmm_query_pte_raw(base + VMM_PAGE_SIZE) & PTE_ADDR_MASK, f1,
                       "page 1 raw frame preserved after PROT_NONE -> RX rollback");
    }

    vmm_unmap_page(base, 1);
    vmm_unmap_page(base + VMM_PAGE_SIZE, 1);
}

static void test_vmm_mprotect_ownership_and_pledge(void)
{
    uintptr_t root = vmm_create_user_pml4();
    uintptr_t base = 0;
    uint64_t old_prot = 0;
    uint64_t rw_flags = 0, ro_flags = 0, none_flags = 0;
    struct user_vm_info info;

    TEST_ASSERT(root != 0, "created scratch user PML4 for mprotect ownership test");
    if (!root)
        return;

    TEST_ASSERT_EQ(vmm_prot_to_flags(PROT_READ | PROT_WRITE, &rw_flags), 0, "RW flags");
    TEST_ASSERT_EQ(vmm_prot_to_flags(PROT_READ, &ro_flags), 0, "RO flags");
    TEST_ASSERT_EQ(vmm_prot_to_flags(PROT_NONE, &none_flags), 0, "NONE flags");

    /* Unowned address must be refused by user_vm_protect(). */
    TEST_ASSERT_EQ(user_vm_protect(root, USER_VM_BASE, 1u, ro_flags, &old_prot),
                   USER_VM_NOT_OWNED, "unowned range refused");

    TEST_ASSERT_EQ(user_vm_reserve(root, &base, 2u, 1, rw_flags, 0), USER_VM_OK,
                   "reserved+committed 2 private pages");
    TEST_ASSERT_EQ(user_vm_protect(root, base, 1u, ro_flags, &old_prot), USER_VM_OK,
                   "protected first page RW -> RO");
    TEST_ASSERT((old_prot & VMM_FLAG_WRITABLE) != 0, "old_prot reported prior WRITABLE");
    TEST_ASSERT_EQ(user_vm_query(root, base, &info), USER_VM_OK, "queried protected page");
    TEST_ASSERT_EQ(info.pages, 1u, "query split region at protection boundary");
    TEST_ASSERT((info.prot & VMM_FLAG_WRITABLE) == 0, "query reflects updated RO protection");

    TEST_ASSERT_EQ(user_vm_protect(root, base, 1u, none_flags, &old_prot), USER_VM_OK,
                   "protected first page RO -> PROT_NONE");
    TEST_ASSERT_EQ(user_vm_query(root, base, &info), USER_VM_OK, "queried PROT_NONE page");
    TEST_ASSERT_EQ(info.prot & VMM_FLAG_PRESENT, 0ULL, "query reflects PROT_NONE");

    /* Pledge classification: SYS_MPROTECT is own-memory CORE (not denied). */
    {
        static struct task dummy;
        memset(&dummy, 0, sizeof(dummy));
        dummy.pledge_mask = PLEDGE_PLEDGED; /* empty pledge allows CORE only */
        TEST_ASSERT_EQ(pledge_check_legacy(&dummy, SYS_MPROTECT), STATUS_SUCCESS,
                       "pledged process may call SYS_MPROTECT on own memory");
    }

    user_vm_root_gone(root);
    vmm_destroy_user_pml4(root);
}

static int test_pe_old_prot_cb(void *ctx, uint64_t old_prot)
{
    *(uint64_t *)ctx = old_prot;
    return 0;
}

static void test_vmm_pe_bss_deferred_protect_and_fixed_overlap(void)
{
    /* Minimal valid PE32+ image with executable .text (RVA 0x1000, 1 page) and
     * deferred RW .bss (RVA 0x2000, 400 pages = 0x190000) at an unused 4 GiB+
     * preferred base to verify deferred PE BSS protection changes before first
     * touch, IRQL preservation on first-touch backing, atomic multi-page PE
     * rollback on shootdown failure, >170-run BSS fragmentation + uniform
     * coalescing + unrelated .text protect, and MAP_FIXED overlap refusal. */
    static uint8_t img[1536];
    const uint64_t img_base = 0x0000000180000000ULL;
    const uint64_t text_va  = img_base + 0x1000ULL;
    const uint64_t data_va  = img_base + 0x2000ULL;
    const uint64_t bss_va   = img_base + 0x3000ULL;
    const uint32_t bss_pages = 400u;
    uint64_t entry = 0, old_prot = 0;
    uint64_t ro_flags = 0, rw_flags = 0, rx_flags = 0;
    uint32_t pg;
    int rc;

    memset(img, 0, sizeof(img));
    /* DOS header: MZ + e_lfanew = 0x40 */
    img[0] = 'M'; img[1] = 'Z';
    img[0x3C] = 0x40;
    /* PE signature */
    img[0x40] = 'P'; img[0x41] = 'E';
    /* COFF header at 0x44: Machine=AMD64(0x8664), NumSections=3, OptSize=0xF0, Chars=0x0022 */
    img[0x44] = 0x64; img[0x45] = 0x86;
    img[0x46] = 0x03; img[0x47] = 0x00;
    img[0x54] = 0xF0; img[0x55] = 0x00;
    img[0x56] = 0x22; img[0x57] = 0x00;
    /* Optional header at 0x58: Magic=PE32+(0x020B), EntryPoint=0x1000, ImageBase=img_base,
     * SectionAlignment=0x1000, FileAlignment=0x200, SizeOfImage=0x193000, SizeOfHeaders=0x200 */
    img[0x58] = 0x0B; img[0x59] = 0x02;
    img[0x58 + 16] = 0x00; img[0x58 + 17] = 0x10; /* AddressOfEntryPoint = 0x1000 */
    memcpy(img + 0x58 + 24, &img_base, sizeof(img_base));
    img[0x58 + 32] = 0x00; img[0x58 + 33] = 0x10; /* SectionAlignment = 0x1000 */
    img[0x58 + 36] = 0x00; img[0x58 + 37] = 0x02; /* FileAlignment = 0x200 */
    img[0x58 + 56] = 0x00; img[0x58 + 57] = 0x30; img[0x58 + 58] = 0x19; /* SizeOfImage = 0x193000 */
    img[0x58 + 60] = 0x00; img[0x58 + 61] = 0x02; /* SizeOfHeaders = 0x200 */
    img[0x58 + 68] = 0x03;                        /* Subsystem = WINDOWS_CUI */
    /* Section 0 header at 0x148: ".text", VirtualSize=0x1000, VirtualAddress=0x1000,
     * SizeOfRawData=0x200, PointerToRawData=0x200, Characteristics=CODE|EXEC|READ(0x60000020) */
    memcpy(img + 0x148, ".text", 5);
    img[0x148 + 8]  = 0x00; img[0x148 + 9]  = 0x10; /* VirtualSize = 0x1000 */
    img[0x148 + 12] = 0x00; img[0x148 + 13] = 0x10; /* VirtualAddress = 0x1000 */
    img[0x148 + 16] = 0x00; img[0x148 + 17] = 0x02; /* SizeOfRawData = 0x200 */
    img[0x148 + 20] = 0x00; img[0x148 + 21] = 0x02; /* PointerToRawData = 0x200 */
    img[0x148 + 36] = 0x20; img[0x148 + 39] = 0x60; /* 0x60000020 */
    img[0x200] = 0xC3; /* ret */
    /* Section 1 header at 0x170: ".data", VirtualSize=0x1000, VirtualAddress=0x2000,
     * SizeOfRawData=0x200, PointerToRawData=0x400, Characteristics=INIT|READ|WRITE(0xC0000040) */
    memcpy(img + 0x170, ".data", 5);
    img[0x170 + 8]  = 0x00; img[0x170 + 9]  = 0x10; /* VirtualSize = 0x1000 */
    img[0x170 + 12] = 0x00; img[0x170 + 13] = 0x20; /* VirtualAddress = 0x2000 */
    img[0x170 + 16] = 0x00; img[0x170 + 17] = 0x02; /* SizeOfRawData = 0x200 */
    img[0x170 + 20] = 0x00; img[0x170 + 21] = 0x04; /* PointerToRawData = 0x400 */
    img[0x170 + 36] = 0x40; img[0x170 + 39] = 0xC0; /* 0xC0000040 */
    img[0x400] = 0x42;
    /* Section 2 header at 0x198: ".bss", VirtualSize=0x190000 (400 pages), VirtualAddress=0x3000,
     * SizeOfRawData=0, PointerToRawData=0, Characteristics=RW|UNINIT(0xC0000080) */
    memcpy(img + 0x198, ".bss", 4);
    img[0x198 + 8]  = 0x00; img[0x198 + 9]  = 0x00; img[0x198 + 10] = 0x19; /* VirtualSize = 0x190000 */
    img[0x198 + 12] = 0x00; img[0x198 + 13] = 0x30; /* VirtualAddress = 0x3000 */
    img[0x198 + 36] = 0x80; img[0x198 + 39] = 0xC0; /* 0xC0000080 */

    rc = pe_load_ex(img, sizeof(img), &entry);
    TEST_ASSERT_EQ(rc, PE_OK, "loaded minimal PE32+ .text + .data + .bss image");
    if (rc != PE_OK)
        return;

    /* Bind NT VM test root to vmm_active_root() so SSDT NtQueryVirtualMemory
     * queries the same address space the PE image was loaded into. */
    nt_vm_test_root(vmm_active_root());

    /* 1) Live PE image reservation overlap refusal for MAP_FIXED. */
    TEST_ASSERT_EQ(pe_overlaps_range(vmm_active_root(), img_base, VMM_PAGE_SIZE), 1,
                   "pe_overlaps_range detects live PE image");
    TEST_ASSERT(mmap((void *)img_base, VMM_PAGE_SIZE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANON | MAP_FIXED, (struct vfs_node *)0, 0) == MAP_FAILED,
                "MAP_FIXED refused overlapping live PE image");

    /* 2) Deferred PE BSS protection change BEFORE first touch: tighten page 0
     * from RW to RO while PTE is still absent, verify root-aware PE query
     * reports the deferred protection before first touch, then trigger
     * first-touch fault and verify the installed leaf is read-only. */
    TEST_ASSERT_EQ(vmm_query_pte_raw(bss_va), 0ULL, "BSS page 0 unbacked before protect");
    {
        uintptr_t qbase = 0;
        uint64_t qsize = 0, qprot = 0, qalloc = 0;
        MEMORY_BASIC_INFORMATION mbi;
        uint64_t ret_len = 0;
        TEST_ASSERT_EQ(pe_query_va(vmm_active_root(), bss_va, &qbase, &qsize, &qprot, &qalloc), 1,
                       "pe_query_va recognizes untouched deferred BSS page");
        TEST_ASSERT_EQ(qbase, img_base, "pe_query_va reports PE AllocationBase");
        TEST_ASSERT_EQ(qsize, (uint64_t)bss_pages * VMM_PAGE_SIZE,
                       "pe_query_va reports full 400-page contiguous BSS RegionSize");
        TEST_ASSERT((qprot & (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE)) ==
                    (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE),
                    "pe_query_va reports deferred RW before protect");
        TEST_ASSERT((qalloc & (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE)) ==
                    (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE),
                    "pe_query_va reports original RW AllocationProtect");
        memset(&mbi, 0, sizeof(mbi));
        TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtQueryVirtualMemory, (uint64_t)-1, bss_va,
                                     MemoryBasicInformation, (uint64_t)(uintptr_t)&mbi,
                                     sizeof(mbi), (uint64_t)(uintptr_t)&ret_len),
                       STATUS_SUCCESS, "NtQueryVirtualMemory succeeded on deferred BSS");
        TEST_ASSERT_EQ(mbi.State, MEM_COMMITTED, "NtQueryVirtualMemory State=MEM_COMMITTED");
        TEST_ASSERT_EQ(mbi.Type, MEM_IMAGE, "NtQueryVirtualMemory Type=MEM_IMAGE");
        TEST_ASSERT_EQ(mbi.RegionSize, (uint64_t)bss_pages * VMM_PAGE_SIZE,
                       "NtQueryVirtualMemory reports full 400-page BSS RegionSize");
        TEST_ASSERT_EQ(mbi.Protect, PAGE_READWRITE, "NtQueryVirtualMemory Protect=PAGE_READWRITE");
        TEST_ASSERT_EQ(mbi.AllocationProtect, PAGE_READWRITE,
                       "NtQueryVirtualMemory AllocationProtect=PAGE_READWRITE");
        /* Eager file-backed .data section must also report its true RW AllocationProtect. */
        memset(&mbi, 0, sizeof(mbi));
        TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtQueryVirtualMemory, (uint64_t)-1, data_va,
                                     MemoryBasicInformation, (uint64_t)(uintptr_t)&mbi,
                                     sizeof(mbi), (uint64_t)(uintptr_t)&ret_len),
                       STATUS_SUCCESS, "NtQueryVirtualMemory succeeded on file-backed .data");
        TEST_ASSERT_EQ(mbi.Type, MEM_IMAGE, "file-backed .data Type=MEM_IMAGE");
        TEST_ASSERT_EQ(mbi.Protect, PAGE_READWRITE, "file-backed .data Protect=PAGE_READWRITE");
        TEST_ASSERT_EQ(mbi.AllocationProtect, PAGE_READWRITE,
                       "file-backed .data AllocationProtect=PAGE_READWRITE");
    }
    TEST_ASSERT_EQ(vmm_prot_to_flags(PROT_READ, &ro_flags), 0, "PROT_READ flags");
    TEST_ASSERT_EQ(vmm_prot_to_flags(PROT_READ | PROT_WRITE, &rw_flags), 0, "PROT_RW flags");
    TEST_ASSERT_EQ(vmm_prot_to_flags(PROT_READ | PROT_EXEC, &rx_flags), 0, "PROT_RX flags");
    TEST_ASSERT_EQ(pe_protect_range(vmm_active_root(), bss_va, 1u, ro_flags,
                                    test_pe_old_prot_cb, &old_prot),
                   PE_PROT_OK, "pe_protect_range updated deferred BSS page 0 to RO");
    /* Direct vmm_protect() on an untouched deferred BSS page must also record
     * the new permissions so its first touch installs RO rather than RW. */
    {
        uintptr_t direct_va = bss_va + 4u * VMM_PAGE_SIZE;
        TEST_ASSERT_EQ(vmm_query_pte_raw(direct_va), 0ULL,
                       "BSS page 4 starts unbacked before direct vmm_protect");
        TEST_ASSERT_EQ(vmm_protect(direct_va, ro_flags), 0,
                       "direct vmm_protect succeeded on untouched deferred PE BSS page");
        TEST_ASSERT_EQ(vmm_query_pte_raw(direct_va), 0ULL,
                       "direct vmm_protect kept deferred BSS page 4 unbacked");
        TEST_ASSERT_EQ(pe_handle_demand_zero_fault(direct_va, 0x04ULL), 1,
                       "first touch on direct-vmm_protect BSS page 4 backed cleanly");
        TEST_ASSERT((vmm_query_flags(direct_va) & VMM_FLAG_PRESENT) != 0 &&
                    (vmm_query_flags(direct_va) & VMM_FLAG_WRITABLE) == 0,
                    "direct vmm_protect deferred RO permission took effect on first touch");
    }
    TEST_ASSERT((old_prot & VMM_FLAG_WRITABLE) != 0,
                "deferred BSS old_prot reported original RW flags");
    {
        uintptr_t qbase = 0;
        uint64_t qsize = 0, qprot = 0, qalloc = 0;
        TEST_ASSERT_EQ(pe_query_va(vmm_active_root(), bss_va, &qbase, &qsize, &qprot, &qalloc), 1,
                       "pe_query_va recognizes deferred RO BSS page");
        TEST_ASSERT_EQ(qsize, VMM_PAGE_SIZE,
                       "pe_query_va split RegionSize to 1 page after single-page RO protect");
        TEST_ASSERT((qprot & VMM_FLAG_PRESENT) != 0 && (qprot & VMM_FLAG_WRITABLE) == 0,
                    "pe_query_va reports updated deferred RO protection");
        TEST_ASSERT((qalloc & VMM_FLAG_WRITABLE) != 0,
                    "pe_query_va kept original RW AllocationProtect after RO protect");
    }
    TEST_ASSERT_EQ(vmm_query_pte_raw(bss_va), 0ULL,
                   "BSS page 0 stayed deferred (no eager frame) after protect");
    TEST_ASSERT_EQ(pe_handle_demand_zero_fault(bss_va, 0x4ULL), 1,
                   "first-touch user read fault backed deferred BSS page 0");
    {
        uint64_t f = vmm_query_flags(bss_va);
        TEST_ASSERT((f & VMM_FLAG_PRESENT) != 0 && (f & VMM_FLAG_USER) != 0,
                    "first-touch backed BSS page 0 as PRESENT|USER");
        TEST_ASSERT((f & VMM_FLAG_WRITABLE) == 0,
                    "first-touch honored deferred RO protection (WRITABLE clear)");
        if (cpu_has(CPU_FEATURE_NX))
            TEST_ASSERT((f & VMM_FLAG_NX) != 0, "first-touch honored NX on BSS page 0");
    }

    /* 3) Atomic multi-page PE protection rollback on shootdown failure via
     * SSDT NtProtectVirtualMemory: span backed .text (RX), backed .data (RW),
     * backed BSS page 0 (RO), and deferred BSS page 1 (RW), requesting
     * PAGE_READONLY (distinct from .data and deferred BSS page 1). A failed
     * shootdown must return STATUS_UNSUCCESSFUL and leave every backed and
     * deferred page unchanged. */
    {
        uint64_t rbase = text_va;
        uint64_t rsize = 4ULL * VMM_PAGE_SIZE;
        uint32_t rold = 0;
        MEMORY_BASIC_INFORMATION mbi;
        uint64_t ret_len = 0;
        tlb_test_fail_next(2u);
        TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtProtectVirtualMemory, (uint64_t)-1,
                                     (uint64_t)(uintptr_t)&rbase,
                                     (uint64_t)(uintptr_t)&rsize,
                                     PAGE_READONLY,
                                     (uint64_t)(uintptr_t)&rold, 0),
                       STATUS_UNSUCCESSFUL,
                       "NtProtectVirtualMemory returns STATUS_UNSUCCESSFUL on PE shootdown failure");
        TEST_ASSERT_EQ(tlb_test_fail_none(), 0u,
                       "PE forward and first recovery shootdown faults were consumed");
        TEST_ASSERT((vmm_query_flags(data_va) & VMM_FLAG_WRITABLE) != 0,
                    "failed PE protect rolled back backed .data page to RW");
        TEST_ASSERT((vmm_query_flags(bss_va) & VMM_FLAG_WRITABLE) == 0,
                    "failed PE protect preserved backed BSS page 0 RO");
        TEST_ASSERT_EQ(vmm_query_pte_raw(bss_va + VMM_PAGE_SIZE), 0ULL,
                       "failed PE protect kept deferred BSS page 1 unbacked");
        memset(&mbi, 0, sizeof(mbi));
        TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtQueryVirtualMemory, (uint64_t)-1,
                                     bss_va + VMM_PAGE_SIZE, MemoryBasicInformation,
                                     (uint64_t)(uintptr_t)&mbi, sizeof(mbi),
                                     (uint64_t)(uintptr_t)&ret_len),
                       STATUS_SUCCESS, "NtQueryVirtualMemory succeeded on deferred BSS page 1 after rollback");
        TEST_ASSERT_EQ(mbi.Protect, PAGE_READWRITE,
                       "failed PE protect left deferred BSS page 1 at original PAGE_READWRITE");
    }

    /* Protect file-backed .data to RO through the actual NtProtectVirtualMemory
     * SSDT handler at its 4 GiB+ PE address and verify AllocationProtect stays RW. */
    {
        uint64_t pbase = data_va;
        uint64_t psize = VMM_PAGE_SIZE;
        uint32_t old_win_prot = 0;
        MEMORY_BASIC_INFORMATION mbi;
        uint64_t ret_len = 0;
        TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtProtectVirtualMemory, (uint64_t)-1,
                                     (uint64_t)(uintptr_t)&pbase,
                                     (uint64_t)(uintptr_t)&psize,
                                     PAGE_READONLY,
                                     (uint64_t)(uintptr_t)&old_win_prot, 0),
                       STATUS_SUCCESS,
                       "NtProtectVirtualMemory tightened 4 GiB+ file-backed .data to RO");
        TEST_ASSERT_EQ(old_win_prot, PAGE_READWRITE,
                       "NtProtectVirtualMemory returned OldProtect=PAGE_READWRITE");
        memset(&mbi, 0, sizeof(mbi));
        TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtQueryVirtualMemory, (uint64_t)-1, data_va,
                                     MemoryBasicInformation, (uint64_t)(uintptr_t)&mbi,
                                     sizeof(mbi), (uint64_t)(uintptr_t)&ret_len),
                       STATUS_SUCCESS, "NtQueryVirtualMemory succeeded on RO .data");
        TEST_ASSERT_EQ(mbi.Protect, PAGE_READONLY, "file-backed .data Protect=PAGE_READONLY");
        TEST_ASSERT_EQ(mbi.AllocationProtect, PAGE_READWRITE,
                       "file-backed .data AllocationProtect remained PAGE_READWRITE after RO");
    }

    /* 4) Deferred PROT_NONE on BSS page 1 + backed PAGE_NOACCESS query on BSS
     * page 0: pe_query_va must report both as live image pages with PROT_NONE,
     * and first-touch fault on deferred PROT_NONE is DENIED without backing. */
    TEST_ASSERT_EQ(pe_protect_range(vmm_active_root(), bss_va + VMM_PAGE_SIZE, 1u, 0ULL,
                                    (int (*)(void *, uint64_t))0, (void *)0),
                   PE_PROT_OK, "pe_protect_range set deferred BSS page 1 to PROT_NONE");
    TEST_ASSERT_EQ(pe_handle_demand_zero_fault(bss_va + VMM_PAGE_SIZE, 0x4ULL), -2,
                   "first-touch fault on deferred PROT_NONE BSS page 1 is DENIED");
    TEST_ASSERT_EQ(vmm_query_pte_raw(bss_va + VMM_PAGE_SIZE), 0ULL,
                   "deferred PROT_NONE BSS page 1 allocated no frame");
    {
        uintptr_t qbase = 0;
        uint64_t qsize = 0, qprot = 1, qalloc = 0;
        MEMORY_BASIC_INFORMATION mbi;
        uint64_t ret_len = 0;
        TEST_ASSERT_EQ(pe_query_va(vmm_active_root(), bss_va + VMM_PAGE_SIZE,
                                   &qbase, &qsize, &qprot, &qalloc), 1,
                       "pe_query_va recognizes deferred PAGE_NOACCESS BSS page");
        TEST_ASSERT_EQ(qprot & VMM_FLAG_PRESENT, 0ULL,
                       "pe_query_va reports PAGE_NOACCESS on deferred PROT_NONE page");
        TEST_ASSERT((qalloc & VMM_FLAG_WRITABLE) != 0,
                    "deferred PAGE_NOACCESS kept original RW AllocationProtect");
        memset(&mbi, 0, sizeof(mbi));
        TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtQueryVirtualMemory, (uint64_t)-1,
                                     bss_va + VMM_PAGE_SIZE, MemoryBasicInformation,
                                     (uint64_t)(uintptr_t)&mbi, sizeof(mbi),
                                     (uint64_t)(uintptr_t)&ret_len),
                       STATUS_SUCCESS, "NtQueryVirtualMemory succeeded on deferred PAGE_NOACCESS");
        TEST_ASSERT_EQ(mbi.State, MEM_COMMITTED, "deferred PAGE_NOACCESS State=MEM_COMMITTED");
        TEST_ASSERT_EQ(mbi.Protect, PAGE_NOACCESS, "deferred PAGE_NOACCESS Protect=PAGE_NOACCESS");
        TEST_ASSERT_EQ(mbi.AllocationProtect, PAGE_READWRITE,
                       "deferred PAGE_NOACCESS AllocationProtect remained PAGE_READWRITE");
    }
    TEST_ASSERT_EQ(pe_protect_range(vmm_active_root(), bss_va, 1u, 0ULL,
                                    (int (*)(void *, uint64_t))0, (void *)0),
                   PE_PROT_OK, "pe_protect_range set backed BSS page 0 to PAGE_NOACCESS");
    {
        uintptr_t qbase = 0;
        uint64_t qsize = 0, qprot = 1, qalloc = 0;
        MEMORY_BASIC_INFORMATION mbi;
        uint64_t ret_len = 0;
        TEST_ASSERT_EQ(pe_query_va(vmm_active_root(), bss_va, &qbase, &qsize, &qprot, &qalloc), 1,
                       "pe_query_va recognizes backed PAGE_NOACCESS BSS page");
        TEST_ASSERT_EQ(qprot & VMM_FLAG_PRESENT, 0ULL,
                       "pe_query_va reports PAGE_NOACCESS on backed PROT_NONE page");
        memset(&mbi, 0, sizeof(mbi));
        TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtQueryVirtualMemory, (uint64_t)-1,
                                     bss_va, MemoryBasicInformation,
                                     (uint64_t)(uintptr_t)&mbi, sizeof(mbi),
                                     (uint64_t)(uintptr_t)&ret_len),
                       STATUS_SUCCESS, "NtQueryVirtualMemory succeeded on backed PAGE_NOACCESS");
        TEST_ASSERT_EQ(mbi.State, MEM_COMMITTED, "backed PAGE_NOACCESS State=MEM_COMMITTED");
        TEST_ASSERT_EQ(mbi.Protect, PAGE_NOACCESS, "backed PAGE_NOACCESS Protect=PAGE_NOACCESS");
        TEST_ASSERT_EQ(mbi.AllocationProtect, PAGE_READWRITE,
                       "backed PAGE_NOACCESS AllocationProtect remained PAGE_READWRITE");
    }
    TEST_ASSERT_EQ(pe_protect_range(vmm_active_root(), bss_va, 1u, ro_flags,
                                    (int (*)(void *, uint64_t))0, (void *)0),
                   PE_PROT_OK, "restored backed BSS page 0 from PAGE_NOACCESS to RO");

    /* 5) Fork snapshot generation check: exercise vmm_copy_user_pages() on
     * both an unchanged generation (succeeds, child inherits PE permissions)
     * and an invalidated generation (fails after parent protection/rollback),
     * while verifying an unrelated root's clone remains valid. */
    {
        uintptr_t child_ok = vmm_create_user_pml4();
        uintptr_t child_stale = vmm_create_user_pml4();
        uintptr_t other_child = vmm_create_user_pml4();
        TEST_ASSERT(child_ok != 0 && child_stale != 0 && other_child != 0,
                    "created scratch child PML4s for PE fork snapshot test");
        if (child_ok && child_stale && other_child) {
            TEST_ASSERT_EQ(pe_root_clone(vmm_active_root(), child_ok), 0,
                           "pe_root_clone copied PE image metadata into child_ok");
            TEST_ASSERT_EQ(vmm_copy_user_pages(vmm_active_root(), child_ok,
                                               SECTION_VIEW_BASE, USER_VM_LIMIT),
                           0, "vmm_copy_user_pages succeeded on consistent PE snapshot");
            {
                uintptr_t cbase = 0;
                uint64_t csize = 0, cprot = 0, calloc_prot = 0;
                TEST_ASSERT_EQ(pe_query_va(child_ok, data_va, &cbase, &csize, &cprot, &calloc_prot), 1,
                               "child_ok inherited PE image query metadata");
                TEST_ASSERT((cprot & VMM_FLAG_PRESENT) != 0 && (cprot & VMM_FLAG_WRITABLE) == 0,
                            "child_ok inherited RO .data protection");
                TEST_ASSERT((calloc_prot & VMM_FLAG_WRITABLE) != 0,
                            "child_ok inherited original RW AllocationProtect");
            }
            TEST_ASSERT_EQ(pe_root_clone(vmm_active_root(), child_stale), 0,
                           "pe_root_clone copied PE image metadata into child_stale");
            TEST_ASSERT_EQ(pe_root_clone(child_ok, other_child), 0,
                           "pe_root_clone created independent second-root snapshot");
            tlb_test_fail_next(1u);
            TEST_ASSERT_EQ(pe_protect_range(vmm_active_root(), text_va, 1u, rw_flags,
                                            (int (*)(void *, uint64_t))0, (void *)0),
                           PE_PROT_STALE, "rolled-back parent PE protect bumps image generation");
            TEST_ASSERT_EQ(tlb_test_fail_none(), 0u, "rollback fault consumed");
            TEST_ASSERT_EQ(vmm_copy_user_pages(vmm_active_root(), child_stale,
                                               SECTION_VIEW_BASE, USER_VM_LIMIT),
                           -1, "vmm_copy_user_pages rejected stale PE snapshot after parent rollback");
            TEST_ASSERT_EQ(pe_root_clone_consistent(child_ok, other_child), 1,
                           "unrelated root clone stayed valid across another root's protection");
        }
        if (other_child) {
            pe_root_gone(other_child);
            vmm_destroy_user_pml4(other_child);
        }
        if (child_stale) {
            pe_root_gone(child_stale);
            vmm_destroy_user_pml4(child_stale);
        }
        if (child_ok) {
            pe_root_gone(child_ok);
            vmm_destroy_user_pml4(child_ok);
        }
    }

    /* 5) Fragment deferred BSS in both ascending and descending alternating-page
     * order, uniformly restore the full BSS, then protect .text cleanly. */
    {
        uint32_t asc_fail = ~0u, desc_fail = ~0u;
        for (pg = 2u; pg < bss_pages; pg += 2u) {
            if (pe_protect_range(vmm_active_root(),
                                 bss_va + (uint64_t)pg * VMM_PAGE_SIZE,
                                 1u, ro_flags,
                                 (int (*)(void *, uint64_t))0, (void *)0) != PE_PROT_OK) {
                asc_fail = pg;
                break;
            }
        }
        TEST_ASSERT_EQ(asc_fail, ~0u, "ascending fragmented deferred BSS protect succeeded");
        for (pg = bss_pages; pg >= 3u; pg -= 2u) {
            if (pe_protect_range(vmm_active_root(),
                                 bss_va + (uint64_t)(pg - 1u) * VMM_PAGE_SIZE,
                                 1u, 0ULL,
                                 (int (*)(void *, uint64_t))0, (void *)0) != PE_PROT_OK) {
                desc_fail = pg - 1u;
                break;
            }
        }
        TEST_ASSERT_EQ(desc_fail, ~0u, "descending fragmented deferred BSS protect succeeded");
    }
    TEST_ASSERT_EQ(pe_protect_range(vmm_active_root(), bss_va, (uint64_t)bss_pages,
                                    rw_flags, (int (*)(void *, uint64_t))0, (void *)0),
                   PE_PROT_OK, "uniform restore over fragmented BSS succeeded");
    {
        MEMORY_BASIC_INFORMATION mbi;
        uint64_t ret_len = 0;
        memset(&mbi, 0, sizeof(mbi));
        TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtQueryVirtualMemory, (uint64_t)-1, bss_va,
                                     MemoryBasicInformation, (uint64_t)(uintptr_t)&mbi,
                                     sizeof(mbi), (uint64_t)(uintptr_t)&ret_len),
                       STATUS_SUCCESS, "NtQueryVirtualMemory succeeded after uniform BSS restore");
        TEST_ASSERT_EQ(mbi.RegionSize, (uint64_t)bss_pages * VMM_PAGE_SIZE,
                       "uniform BSS restore coalesced RegionSize back to all 400 pages");
    }
    TEST_ASSERT_EQ(pe_protect_range(vmm_active_root(), text_va, 1u, rx_flags,
                                    (int (*)(void *, uint64_t))0, (void *)0),
                   PE_PROT_OK, "protecting unrelated backed .text page succeeded after fragmentation");

    nt_vm_test_root(0);
    pe_unload(img_base);
    TEST_ASSERT_EQ(pe_overlaps_range(vmm_active_root(), img_base, VMM_PAGE_SIZE), 0,
                   "pe_overlaps_range clears after pe_unload");

    /* 7) Malformed-image import-in-PAGE_NOACCESS rollback regression:
     * place the import directory inside an eager PAGE_NOACCESS section (no
     * R/W/X characteristics) so pe_import_ensure_readable() calls
     * pe_ensure_page_backed() on a non-DZ owned page; verify pe_load_ex()
     * rejects cleanly without leaking active_faults or hanging pe_unload(). */
    {
        /* Point Import Directory (DataDirectory[1], OptHdr + 120) to .data
         * (RVA 0x2000, size 20) and clear R/W/X characteristics on .data so
         * it loads as an eager PAGE_NOACCESS section. */
        img[0x58 + 108] = 0x02; /* NumberOfRvaAndSizes = 2 */
        img[0x58 + 120] = 0x00; img[0x58 + 121] = 0x20; /* Import RVA = 0x2000 */
        img[0x58 + 124] = 0x14;                         /* Import Size = 20 */
        img[0x170 + 36] = 0x40; img[0x170 + 39] = 0x00; /* CNT_INITIALIZED_DATA only (NOACCESS) */
        TEST_KLOG_EXPECT("pe", "import resolution failed (while resolving imports)");
        rc = pe_load_ex(img, sizeof(img), &entry);
        TEST_ASSERT_EQ(rc, PE_ERR_IMPORTS,
                       "import descriptor in eager PAGE_NOACCESS section rejected with PE_ERR_IMPORTS");
        TEST_ASSERT_EQ(pe_overlaps_range(vmm_active_root(), img_base, VMM_PAGE_SIZE), 0,
                       "failed PAGE_NOACCESS import load rolled back and released reservation");
    }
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
    test_suite_register_cat("VMM: two user roots are apart",
                            test_vmm_user_roots_are_apart, TEST_CAT_MM);
    test_suite_register_cat("vmm: the highest free range", test_vmm_user_free_below, TEST_CAT_MM);
    test_suite_register_cat("vmm: a range of pages", test_vmm_map_user_range, TEST_CAT_MM);
    test_suite_register_cat("vmm: pages for a new address space", test_vmm_fill_user_pages, TEST_CAT_MM);
    test_suite_register_cat("VMM: copy of a process's pages",
                            test_vmm_copy_user_pages, TEST_CAT_MM);
    test_suite_register_cat("VMM: shootdown ends when the TSC has stopped",
                            test_tlb_shootdown_ends_on_a_stopped_tsc, TEST_CAT_MM);
    test_suite_register_cat("VMM: shootdown clears a remote cached translation",
                            test_tlb_shootdown_remote_stale, TEST_CAT_MM);
    test_suite_register_cat("VMM: stack guard refused on a remote CPU",
                            test_stack_guard_refused_remotely, TEST_CAT_MM);
    test_suite_register_cat("VMM: kstack guard install and release",
                            test_kstack_guard_lifecycle, TEST_CAT_MM);
    test_suite_register_cat("kstack: a stack that cannot be released yet",
                            test_kstack_deferred_release, TEST_CAT_MM);
    test_suite_register_cat("kstack: a failed fork gives its stack back", test_fork_failure_frees_stack, TEST_CAT_MM);
    test_suite_register_cat("VMM: stack guard with a failed shootdown is never reported",
                            test_stack_guard_failed_shootdown, TEST_CAT_MM);
    test_suite_register_cat("VMM: PROT_* translation, range protect, and shootdown rollback",
                            test_vmm_prot_flags_and_range_rollback, TEST_CAT_MM);
    test_suite_register_cat("VMM: mprotect ownership, query sync, and pledge CORE",
                            test_vmm_mprotect_ownership_and_pledge, TEST_CAT_MM);
    test_suite_register_cat("VMM: deferred PE BSS protect and MAP_FIXED overlap refusal",
                            test_vmm_pe_bss_deferred_protect_and_fixed_overlap, TEST_CAT_MM);
}

#endif /* KERNEL_TESTS */
