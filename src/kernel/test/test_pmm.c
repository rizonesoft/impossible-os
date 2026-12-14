/* ============================================================================
 * test_pmm.c -- PMM unit tests
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/kimage.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/boot_reserved.h"
#include "kernel/boot_info.h"
#include "boot/free_span.h"
#include "kernel/mm/memmap.h"    /* MM_HHDM_BASE/_SIZE + extent predicate */
#include "kernel/sched/irql.h"   /* KeRaiseIrql / KeLowerIrql for IRQL-gate test */
#include "kernel/sched/dpc.h"    /* a same-CPU DPC for the allocation-record filter */
#include "kernel/smp.h"          /* smp_this_cpu() for the DPC target */

/* Test: single alloc + free round-trip */
static void test_pmm_alloc_free(void)
{
    uintptr_t frame = pmm_alloc_frame();
    TEST_ASSERT(frame != 0, "pmm_alloc_frame returns non-zero");
    if (!frame)
        return;     /* 0 is the failure value, never a frame to free */

    /* Frame should be page-aligned (4 KB) */
    TEST_ASSERT((frame & 0xFFF) == 0, "allocated frame is page-aligned");

    TEST_ASSERT_EQ(pmm_free_frame(frame), 1, "the frame is released");

    /* After free, re-alloc should succeed (frame reuse) */
    uintptr_t frame2 = pmm_alloc_frame();
    TEST_ASSERT(frame2 != 0, "re-alloc after free succeeds");
    if (frame2)
        pmm_free_frame(frame2);
}

/* The bitmap goes in memory nobody owns, whatever follows the kernel image. */
static void test_pmm_map_ordered(void)
{
    const struct boot_mmap_entry free = { .base_addr = 0x100000, .length = 0x100000 };
    const struct boot_mmap_entry next = { .base_addr = 0x200000, .length = 0x1000 };
    const struct boot_mmap_entry over = { .base_addr = 0x1FF000, .length = 0x1000 };
    const struct boot_mmap_entry none = { .base_addr = 0x1000, .length = 0 };
    const struct boot_mmap_entry good[] = { free, none, next }, after[] = { free, over },
                                 before[] = { over, free };

    TEST_ASSERT_EQ(pmm_map_ordered(good, 3), 1, "in order");
    TEST_ASSERT_EQ(pmm_map_ordered(after, 2), 0, "overlaid");
    TEST_ASSERT_EQ(pmm_map_ordered(before, 2), 0, "descending");
    TEST_ASSERT_EQ(pmm_map_ordered(good, 0), 1, "empty");
}

static void test_pmm_bitmap_place(void)
{
    const uint64_t kib = 1024, mib = 1024 * kib;
    const struct boot_span keep[] = { { 0, 0x7fe000 }, { 8 * mib, 2 * mib } };
    struct boot_mmap_entry map[] = {
        { 1 * mib, 7 * mib, 1, UEFI_MMAP_CONVENTIONAL, 0 },        /* under the image */
        { 8 * mib, 64 * kib, 4, UEFI_MMAP_ACPI_NVS, 0 },           /* after the image */
        { 12 * mib, 4 * mib, 1, UEFI_MMAP_LOADER_DATA, 0 },
        { 32 * mib, 4 * mib, 1, UEFI_MMAP_CONVENTIONAL, 0 },
        { 64 * mib, 64 * kib, 1, UEFI_MMAP_CONVENTIONAL, 0 },      /* too small */
        { 0x100000000ULL, 1024 * mib, 1, UEFI_MMAP_CONVENTIONAL, 0 }, /* above the cap */
    };

    TEST_ASSERT_EQ(pmm_bitmap_place(map, 6, 128 * kib, keep, 2), 36 * mib - 128 * kib,
                   "the highest conventional range with the room");
    TEST_ASSERT_EQ(pmm_bitmap_place(map, 3, 128 * kib, keep, 2), 0ULL,
                   "never over firmware's, the loader's or the image's memory");
    map[5].base_addr = 0x100000000ULL - 256 * kib;
    TEST_ASSERT_EQ(pmm_bitmap_place(map, 6, 128 * kib, keep, 2),
                   0x100000000ULL - 128 * kib, "a range across the cap ends at it");
    TEST_ASSERT_EQ(pmm_bitmap_place(map, 0, 128 * kib, keep, 2), 0ULL, "no map");

    struct boot_mmap_entry pair[] = {
        { 64 * mib, 64 * kib, 1, UEFI_MMAP_CONVENTIONAL, 0 },
        { 64 * mib + 64 * kib, 64 * kib, 1, UEFI_MMAP_CONVENTIONAL, 0 },
    };
    TEST_ASSERT_EQ(pmm_bitmap_place(pair, 2, 128 * kib, keep, 2), 64 * mib, "joined");
    pair[1].base_addr += 4 * kib;
    TEST_ASSERT_EQ(pmm_bitmap_place(pair, 2, 128 * kib, keep, 2), 0ULL, "a gap");

    struct boot_span kept[PMM_BITMAP_KEEP_MAX];
    uint32_t n = pmm_bitmap_keep(kept), reserved = boot_reserved_count();
    TEST_ASSERT_EQ(n, 3 + reserved, "kept");
    /* The image is linked high and loaded at MM_KERNEL_PHYS_BASE, so it is its
     * own span, not the tail of one that starts at 0 (the higher-half relocation). */
    TEST_ASSERT_EQ(kept[0].base, 0ULL, "kept: the low 1 MiB");
    TEST_ASSERT_EQ(kept[0].bytes, 0x100000ULL, "kept: the low 1 MiB");
    TEST_ASSERT_EQ(kept[1].base, kimage_phys_start(), "kept: the image");
    TEST_ASSERT_EQ(kept[1].bytes, kimage_phys_end() - kimage_phys_start(), "kept: the image");
    TEST_ASSERT_EQ(kept[2].base, (uint64_t)USER_PT_WINDOW_BASE, "kept: the user window");
    for (uint32_t i = 0; i < reserved; i++) {
        TEST_ASSERT_EQ(kept[n - reserved + i].base, boot_reserved_get(i)->phys_start, "kept");
        TEST_ASSERT_EQ(kept[n - reserved + i].bytes, boot_reserved_get(i)->length, "kept");
    }
}

/* Frames of a conventional run, held for as long as a case looks at them. */
static uintptr_t fw_take(const struct boot_mmap_entry *map, uint32_t entries, uint64_t count,
                         uintptr_t want, const char *what)
{
    uintptr_t at = pmm_alloc_firmware_free(map, entries, count);

    TEST_ASSERT_EQ(at, want, what);
    return at;
}

static void fw_give(uintptr_t at, uint64_t count)
{
    if (at != 0)
        pmm_free_contiguous(at, count);
}

/* A record for the next boot goes where firmware had nothing in this one. */
static void test_pmm_firmware_free(void)
{
    const uint64_t kib4 = PMM_FRAME_SIZE;
    struct boot_mmap_entry map[4];
    uintptr_t a = pmm_alloc_firmware_free((const struct boot_mmap_entry *)g_boot_info.mmap,
                                          g_boot_info.mmap_count, 8), b, c;
    uint64_t covered = a;

    TEST_ASSERT(a != 0, "eight frames of this machine's");
    if (a == 0)
        return;
    for (uint32_t i = 0; i < g_boot_info.mmap_count; i++) {     /* ascending */
        if (g_boot_info.mmap[i].uefi_memory_type == UEFI_MMAP_CONVENTIONAL &&
            g_boot_info.mmap[i].base_addr <= covered &&
            g_boot_info.mmap[i].base_addr + g_boot_info.mmap[i].length > covered)
            covered = g_boot_info.mmap[i].base_addr + g_boot_info.mmap[i].length;
    }
    TEST_ASSERT(covered >= a + 8 * kib4, "conventional memory, all of it");
    fw_give(a, 8);

    /* The kernel has all eight free; which of them firmware had is what differs. They
     * are far above what first-fit takes, so nothing else comes to them meanwhile. */
    map[0] = (struct boot_mmap_entry){ a, 3 * kib4, 1, UEFI_MMAP_CONVENTIONAL, 0 };
    map[1] = (struct boot_mmap_entry){ a + 3 * kib4, kib4, 1, UEFI_MMAP_BOOT_SERVICES_DATA, 0 };
    map[2] = (struct boot_mmap_entry){ a + 4 * kib4, 4 * kib4, 1, UEFI_MMAP_BOOT_SERVICES_DATA, 0 };
    fw_give(fw_take(map, 3, 4, 0, "never into boot-services memory"), 4);
    fw_give(fw_take(&map[1], 2, 1, 0, "no conventional memory"), 1);

    map[2].uefi_memory_type = UEFI_MMAP_CONVENTIONAL;
    b = fw_take(map, 3, 4, a + 4 * kib4, "the run that holds it");
    c = fw_take(map, 3, 3, a, "then one that still has room");
    fw_give(b, 4);
    fw_give(c, 3);

    map[1].uefi_memory_type = UEFI_MMAP_CONVENTIONAL;     /* one run of eight, in three entries */
    fw_give(fw_take(map, 3, 4, a + 2 * kib4, "a quarter of the way in"), 4);
    fw_give(fw_take(map, 3, 7, a, "or from its start when the rest is too short"), 7);

    map[0] = (struct boot_mmap_entry){ PMM_PHYS_ADDR_CAP, 64 * kib4, 1, UEFI_MMAP_CONVENTIONAL, 0 };
    fw_give(fw_take(map, 1, 2, 0, "nothing above the cap"), 2);

    b = pmm_alloc_contiguous_in(a + 1, a + 2 * kib4, 1);
    TEST_ASSERT_EQ(b, a + kib4, "whole frames only");
    fw_give(b, 1);
    b = pmm_alloc_contiguous_in(a, a + 8 * kib4 - 1, 8);
    TEST_ASSERT_EQ(b, 0ULL, "none that ends outside");
    fw_give(b, 8);
    TEST_ASSERT_EQ(pmm_alloc_contiguous_in(a, a + 8 * kib4, 0), 0ULL, "no frames");
}

/* The bitmap is reached through the direct map, and its frames are held. */
static void test_pmm_low_mappings(void)
{
    uint64_t phys = mm_hhdm_to_phys(pmm_test_bitmap());

    TEST_ASSERT(phys != 0, "the bitmap is used through the direct map");
    TEST_ASSERT_EQ(pmm_frame_is_free(phys), 0, "the bitmap's frame is held");
}

/* Test: contiguous allocation */
static void test_pmm_contiguous(void)
{
    /* Allocate 4 contiguous frames (16 KB) */
    uintptr_t block = pmm_alloc_contiguous(4);
    TEST_ASSERT(block != 0, "pmm_alloc_contiguous(4) returns non-zero");
    if (!block)
        return;     /* freeing from 0 would release the reserved low frames */
    TEST_ASSERT((block & 0xFFF) == 0, "contiguous block is page-aligned");
    TEST_ASSERT_EQ(pmm_free_contiguous(block, 4), 4u, "all 4 frames are released");
}

/* Test: pmm_free_contiguous releases EVERY frame in the run.
 *
 * Regression net for the multi-frame rollback leak: pmm_free_frame() releases
 * exactly one frame, so a caller rolling back an N-frame pool with a single
 * call leaks N-1 frames. Asserted as an exact net-zero on the free-frame count
 * (a structural invariant), not an approximate bound. */
static void test_pmm_free_contiguous_frees_all(void)
{
    const uint64_t count = 8;
    uint64_t i;
    int all_used = 1;

    /* Judged by this run's own frames, not the machine-wide count, which
     * other CPUs move while the test runs. */
    uintptr_t block = pmm_alloc_contiguous(count);
    TEST_ASSERT(block != 0, "pmm_alloc_contiguous(8) returns non-zero");
    if (!block)
        return;
    for (i = 0; i < count; i++)
        if (pmm_frame_is_free(block + i * PMM_FRAME_SIZE)) all_used = 0;
    TEST_ASSERT_EQ(all_used, 1, "8-frame alloc holds all 8 frames");
    TEST_ASSERT_EQ(pmm_free_contiguous(block, count), count,
                   "pmm_free_contiguous releases every frame of the run");
}

/* Test: pmm_free_contiguous rejects degenerate input without touching state. */
static void test_pmm_free_contiguous_degenerate(void)
{
    TEST_ASSERT_EQ(pmm_free_contiguous(0, 8), 0u, "a NULL base releases nothing");
    TEST_ASSERT_EQ(pmm_free_contiguous(0x100000, 0), 0u, "a zero count releases nothing");
}

/* Test: pmm_alloc_pages_hhdm round-trip through the direct-map alias. */
static void test_pmm_alloc_pages_hhdm(void)
{
    uintptr_t phys = 0;
    uint64_t pages = 0;

    /* 9000 bytes rounds up to 3 frames (12 KiB). Accounting is judged by the
     * run's own release count: the machine-wide free count moves with other
     * CPUs' allocations. */
    void *p = pmm_alloc_pages_hhdm(9000, &phys, &pages);
    TEST_ASSERT(p != (void *)0, "pmm_alloc_pages_hhdm(9000) succeeds");
    /* TEST_ASSERT records and CONTINUES -- it does not abort. Every dereference
     * and every free below must therefore be guarded, or a regression in the
     * code under test would turn this suite into a wild write / wild free. */
    if (!p)
        return;
    TEST_ASSERT_EQ(pages, 3, "9000 bytes rounds up to 3 frames");
    TEST_ASSERT(phys != 0, "physical base is reported");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)p, phys + MM_HHDM_BASE,
                   "returned pointer is the HHDM alias of the physical base");

    /* The alias must be writable and read back what was written. */
    uint8_t *bytes = (uint8_t *)p;
    bytes[0] = 0xA5;
    bytes[9000 - 1] = 0x5A;
    TEST_ASSERT_EQ(bytes[0], 0xA5, "first byte reads back through the alias");
    TEST_ASSERT_EQ(bytes[9000 - 1], 0x5A, "last byte reads back through the alias");

    TEST_ASSERT_EQ(pmm_free_contiguous(phys, pages), pages,
                   "pmm_free_contiguous releases every frame the alias held");
}

/* Test: pmm_alloc_pages_hhdm rejects a zero-byte request. */
static void test_pmm_alloc_pages_hhdm_zero(void)
{
    TEST_ASSERT(pmm_alloc_pages_hhdm(0, (uintptr_t *)0, (uint64_t *)0) == (void *)0,
                "zero-byte pmm_alloc_pages_hhdm returns NULL before any allocation");
}

/* Test: pmm_alloc_pages_hhdm with BOTH output pointers NULL.
 *
 * This is how nt_misc_atoms_init() calls it, so the success path with NULL
 * outputs is production-reachable and must not dereference them. The physical
 * base is recovered from the returned alias to free the run. */
static void test_pmm_alloc_pages_hhdm_null_outputs(void)
{
    void *p = pmm_alloc_pages_hhdm(4096, (uintptr_t *)0, (uint64_t *)0);
    TEST_ASSERT(p != (void *)0, "alloc_pages_hhdm succeeds with NULL outputs");
    if (!p)
        return;   /* asserts do not abort; never free an unvalidated base */

    /* Recover the physical base through the inverse relation and free it. */
    uint64_t phys = mm_hhdm_to_phys(p);
    TEST_ASSERT(phys != 0, "HHDM inverse recovers the physical base");
    if (!phys)
        return;
    TEST_ASSERT_EQ(pmm_free_contiguous((uintptr_t)phys, 1), 1u,
                   "the NULL-output frame is released");
}

/* Test: byte -> frame rounding at the exact page boundaries. */
static void test_pmm_alloc_pages_hhdm_rounding(void)
{
    struct { uint64_t bytes; uint64_t want_pages; } cases[] = {
        { 1,    1 },   /* smallest non-zero request still takes a whole frame */
        { 4096, 1 },   /* exact frame -- must NOT round up to 2 */
        { 4097, 2 },   /* one byte over -- must round up */
    };

    for (uint32_t i = 0; i < 3; i++) {
        uintptr_t phys = 0;
        uint64_t pages = 0;

        void *p = pmm_alloc_pages_hhdm(cases[i].bytes, &phys, &pages);
        TEST_ASSERT(p != (void *)0, "boundary-size alloc succeeds");
        if (!p)
            continue;   /* asserts do not abort; phys/pages are unset on failure */
        TEST_ASSERT_EQ(pages, cases[i].want_pages, "byte count rounds to the exact frame count");

        TEST_ASSERT_EQ(pmm_free_contiguous(phys, pages), pages,
                       "boundary-size run is released whole");
    }
}

/* Test: a byte count whose page rounding would wrap is rejected outright. */
static void test_pmm_alloc_pages_hhdm_overflow(void)
{
    void *p = pmm_alloc_pages_hhdm((uint64_t)-1, (uintptr_t *)0, (uint64_t *)0);
    TEST_ASSERT(p == (void *)0, "UINT64_MAX byte request is rejected before any allocation");
}

/* Test: pmm_alloc_pages_hhdm surfaces an underlying OOM as NULL and leaves the
 * frame accounting untouched (fault injection, no real exhaustion needed). */
static void test_pmm_alloc_pages_hhdm_oom(void)
{
    uintptr_t phys = 0xDEAD;
    uint64_t pages = 0xBEEF;

    /* The injected failure fires before the PMM takes its lock, so nothing
     * is allocated; the outputs show the caller saw the failure. */
    pmm_alloc_fail_next();
    void *p = pmm_alloc_pages_hhdm(9000, &phys, &pages);
    TEST_ASSERT(p == (void *)0, "alloc_pages_hhdm returns NULL when the PMM fails");
    /* Outputs must be left alone on failure -- callers key off the NULL return. */
    TEST_ASSERT_EQ(phys, 0xDEAD, "phys output untouched on failure");
    TEST_ASSERT_EQ(pages, 0xBEEF, "pages output untouched on failure");

    /* The injection is single-shot: the next allocation must succeed.
     *
     * Reset the sentinels FIRST. On failure this wrapper leaves the outputs
     * untouched (asserted above), and TEST_ASSERT does not abort -- so if this
     * allocation ever regressed to failing, freeing the stale 0xDEAD/0xBEEF
     * sentinels would walk ~48k frames from frame 13 and free the kernel image,
     * the PMM bitmap, and the live pools out from under every later suite. */
    phys = 0;
    pages = 0;
    void *ok = pmm_alloc_pages_hhdm(4096, &phys, &pages);
    TEST_ASSERT(ok != (void *)0, "allocation succeeds again after the single-shot injection");
    if (!ok || !phys || pages != 1)
        return;
    pmm_free_contiguous(phys, pages);
}

/* Test: mm_phys_extent_in_hhdm bounds the WHOLE extent, not just the base.
 *
 * This is the distinction the single-address mm_phys_in_hhdm() cannot make: an
 * extent can start inside the direct-map window and end past its top, which
 * would leave a multi-page pool's tail aliasing nothing. */
static void test_mm_phys_extent_in_hhdm(void)
{
    /* A base one frame below the top is a valid ADDRESS ... */
    TEST_ASSERT(mm_phys_in_hhdm(MM_HHDM_SIZE - 4096) != 0,
                "base one frame below the HHDM top is a valid address");
    /* ... but a two-frame EXTENT from there runs off the top. */
    TEST_ASSERT_EQ(mm_phys_extent_in_hhdm(MM_HHDM_SIZE - 4096, 8192), 0,
                   "extent overrunning the HHDM top is rejected");
    /* Exactly reaching the top is legal (end is exclusive). */
    TEST_ASSERT(mm_phys_extent_in_hhdm(MM_HHDM_SIZE - 4096, 4096) != 0,
                "extent ending exactly at the HHDM top is accepted");

    TEST_ASSERT_EQ(mm_phys_extent_in_hhdm(0x100000, 0), 0,
                   "zero-length extent is rejected");
    TEST_ASSERT_EQ(mm_phys_extent_in_hhdm(0, 4096), 0,
                   "physical 0 is rejected (it is the failure sentinel)");
    TEST_ASSERT_EQ(mm_phys_extent_in_hhdm(0x100000, (uint64_t)-1), 0,
                   "extent wrapping the 64-bit space is rejected");
    TEST_ASSERT(mm_phys_extent_in_hhdm(0x100000, 0x10000) != 0,
                "ordinary in-window extent is accepted");
}

/* PMM fault injection -- mirrors the kmalloc tests in test_heap.c.
 * Arms pmm_alloc_fail_next(), expects next pmm_alloc_frame() to return
 * 0 without consuming bitmap state, and proves subsequent allocations
 * succeed normally. */
static void test_pmm_fault_inject_next(void)
{
    uint64_t pre = pmm_alloc_fail_injections_triggered();
    uint64_t used_pre = pmm_get_used_frames();

    pmm_alloc_fail_next();
    uintptr_t a = pmm_alloc_frame();
    TEST_ASSERT(a == 0, "armed pmm_alloc_fail_next makes next pmm_alloc_frame fail");
    TEST_ASSERT_EQ(pmm_get_used_frames(), used_pre,
                   "forced fail leaves used-frame counter unchanged");

    uintptr_t b = pmm_alloc_frame();
    TEST_ASSERT(b != 0, "auto-cleared after fire -- next alloc succeeds");
    if (b) pmm_free_frame(b);

    uint64_t post = pmm_alloc_fail_injections_triggered();
    TEST_ASSERT_EQ(post - pre, 1u,
                   "pmm injection counter advanced by exactly 1");
}

/* Countdown(3): arm for the 3rd call. Calls 1-2 succeed; call 3 fails. */
static void test_pmm_fault_inject_countdown(void)
{
    uint64_t pre = pmm_alloc_fail_injections_triggered();
    pmm_alloc_fail_countdown_set(3);

    uintptr_t a = pmm_alloc_frame();
    uintptr_t b = pmm_alloc_frame();
    uintptr_t c = pmm_alloc_frame();

    TEST_ASSERT(a != 0, "call 1 succeeds (countdown at 2)");
    TEST_ASSERT(b != 0, "call 2 succeeds (countdown at 1)");
    TEST_ASSERT(c == 0, "call 3 fails (countdown crosses to 0)");

    if (a) pmm_free_frame(a);
    if (b) pmm_free_frame(b);

    TEST_ASSERT_EQ(pmm_alloc_fail_injections_triggered() - pre, 1u,
                   "exactly 1 fire across countdown(3)");
}

/* IRQL gate: arming the countdown and then calling pmm_alloc_frame at
 * DISPATCH_LEVEL must NOT consume the countdown (mirrors the kmalloc
 * IRQL-gate regression). After lowering, the fire still happens. */
/* The bitmap lock is released on every exit of every entry point: success,
 * OOM, out-of-range and an injected failure. A missed unlock would leave the
 * next allocation, on any CPU, spinning with IRQs off. */
static void test_pmm_lock_released_on_every_path(void)
{
    uintptr_t f, run;

    TEST_ASSERT_EQ(pmm_test_lock_acquirable(), 1, "PMM lock free at start");
    f = pmm_alloc_frame();
    TEST_ASSERT(f != 0, "single frame allocated");
    if (!f)
        return;
    TEST_ASSERT_EQ(pmm_test_lock_acquirable(), 1, "lock released after alloc_frame");

    /* mark_region_used on a frame this test owns: the lock is released and
     * the frame stays this test's, released exactly once below. */
    pmm_mark_region_used(f, PMM_FRAME_SIZE);
    TEST_ASSERT_EQ(pmm_frame_is_free(f), 0, "an owned frame stays used");
    TEST_ASSERT_EQ(pmm_test_lock_acquirable(), 1, "lock released after mark_region_used");
    TEST_ASSERT_EQ(pmm_free_frame(f), 1, "free_frame reports the frame it released");
    TEST_ASSERT_EQ(pmm_test_lock_acquirable(), 1, "lock released after free_frame");
    TEST_ASSERT_EQ(pmm_free_frame((uintptr_t)(pmm_get_total_frames() + 4u) * PMM_FRAME_SIZE), 0,
                   "an out-of-range free releases nothing");
    TEST_ASSERT_EQ(pmm_test_lock_acquirable(), 1, "lock released after out-of-range free");

    run = pmm_alloc_contiguous(3);
    TEST_ASSERT(run != 0, "contiguous run allocated");
    TEST_ASSERT_EQ(pmm_test_lock_acquirable(), 1, "lock released after alloc_contiguous");
    if (run)
        TEST_ASSERT_EQ(pmm_free_contiguous(run, 3), 3u, "free_contiguous releases the whole run");
    TEST_ASSERT_EQ(pmm_alloc_contiguous(pmm_get_total_frames() + 1u), 0,
                   "an impossible run fails");
    TEST_ASSERT_EQ(pmm_test_lock_acquirable(), 1, "lock released after a rejected request");
    /* Exact read bounds, on a fixture space no other CPU touches: a scan
     * that finds nothing in a one-frame interval holding a used frame reads
     * up to the interval's exclusive end and no further, at an unaligned
     * frame and at a 64-frame-aligned one (one scalar bit test, never a
     * whole word past the end); an exhausted space reads nothing. */
    {
        static uint64_t fx_bits[512 / 64];
        uint8_t *fx = (uint8_t *)fx_bits;
        static const uint64_t held[2] = { 100u, 128u };
        struct pmm_space sp;
        struct pmm_scan_obs obs;
        unsigned int k;

        for (k = 0; k < 2u; k++) {
            __builtin_memset(fx_bits, 0, sizeof(fx_bits));
            fx[0] = 1u;                                         /* frame 0 */
            fx[held[k] / 8] |= (uint8_t)(1u << (held[k] % 8));  /* the occupied frame */
            pmm_test_space_init(&sp, fx, 512);
            obs.lower_hint = held[k];
            TEST_ASSERT_EQ(pmm_test_space_scan(&sp, held[k] * PMM_FRAME_SIZE,
                                               (held[k] + 1u) * PMM_FRAME_SIZE, 1, 32768u,
                                               (void (*)(void *, uint64_t, uint64_t))0, NULL, &obs),
                           0, "an occupied one-frame interval yields nothing");
            TEST_ASSERT_EQ(obs.reach, held[k] + 1u,
                           "the scan read exactly up to the interval's exclusive end");
            TEST_ASSERT_EQ(sp.lock, 0u, "the space's lock is released after a failed scan");
        }
        __builtin_memset(fx_bits, 0xFF, sizeof(fx_bits));
        pmm_test_space_init(&sp, fx, 512);
        obs.lower_hint = ~0ULL;
        TEST_ASSERT_EQ(pmm_test_space_scan(&sp, 0, 512u * PMM_FRAME_SIZE, 1, 32768u,
                                           (void (*)(void *, uint64_t, uint64_t))0, NULL, &obs),
                       0, "an exhausted space yields nothing");
        TEST_ASSERT_EQ(obs.reach, 0u, "an exhausted space is refused before any read");
    }

    pmm_alloc_fail_next();
    TEST_ASSERT_EQ(pmm_alloc_frame(), 0, "injected failure returns 0");
    TEST_ASSERT_EQ(pmm_test_lock_acquirable(), 1, "lock never taken on an injected failure");
    pmm_alloc_fail_countdown_clear();
}

/* Fixture spaces for the contested-scan tests: 512 frames, frame 0 used. */
#define PMM_FX_FRAMES 512u
static uint64_t s_fx_bits[PMM_FX_FRAMES / 64];

static struct pmm_space *pmm_fx_init(struct pmm_space *sp, uint64_t used_lo, uint64_t used_hi,
                                     uint64_t tail_used_from)
{
    uint8_t *fx = (uint8_t *)s_fx_bits;
    uint64_t f;

    __builtin_memset(s_fx_bits, 0, sizeof(s_fx_bits));
    fx[0] = 1u;
    for (f = 0; f < PMM_FX_FRAMES; f++) {
        if ((f >= used_lo && f < used_hi) || f >= tail_used_from)
            fx[f / 8] |= (uint8_t)(1u << (f % 8));
    }
    pmm_test_space_init(sp, fx, PMM_FX_FRAMES);
    return sp;
}

/* The extent a refusing check was asked about, so the test can show it saw
 * the whole rounded run and not only its base. */
static uint64_t s_hx_phys, s_hx_bytes;

static int pmm_hx_refuse(uint64_t phys, uint64_t bytes)
{
    s_hx_phys = phys;
    s_hx_bytes = bytes;
    return 0;
}

/* pmm_alloc_pages_hhdm takes a run, then checks that the whole extent sits in
 * the direct map. No real allocation crosses the 64 TiB top, so the refusal
 * is driven through a fixture space: every frame of the run must come back,
 * since a one-frame release would leak the rest with no count to show it. */
static void test_pmm_hhdm_extent_refused_releases_run(void)
{
    struct pmm_space sp;
    uintptr_t run;
    uint64_t f, used_before;

    /* Frames 1-4 are the run and frame 5 is held, so a release that spills
     * past the run frees a frame it does not own. */
    pmm_fx_init(&sp, 5, 6, PMM_FX_FRAMES);
    used_before = sp.used;
    run = pmm_test_space_take(&sp, 0, PMM_FX_FRAMES * PMM_FRAME_SIZE, 4);
    TEST_ASSERT_EQ((uint64_t)run, 1 * PMM_FRAME_SIZE, "the four frames below the held one are taken");
    if (!run)
        return;
    s_hx_phys = s_hx_bytes = 0;
    TEST_ASSERT(pmm_test_space_hhdm_view(&sp, run, 4, pmm_hx_refuse) == (void *)0,
                "a refused extent gives no view");
    TEST_ASSERT_EQ(s_hx_phys, (uint64_t)run, "the check is asked about the run's base");
    TEST_ASSERT_EQ(s_hx_bytes, 4 * PMM_FRAME_SIZE, "and about all four frames");
    for (f = 0; f < 4; f++)
        TEST_ASSERT(pmm_test_space_frame_is_free(&sp, run + f * PMM_FRAME_SIZE),
                    "every frame of the refused run is free again");
    TEST_ASSERT(!pmm_test_space_frame_is_free(&sp, run + 4 * PMM_FRAME_SIZE),
                "the held frame after it is untouched");
    /* pmm_init's boot-stack acceptance check uses the same rule: a frame past
     * the space is outside every scan, never allocatable, never a halt. */
    TEST_ASSERT(!pmm_test_space_frame_is_free(&sp, (uintptr_t)sp.total * PMM_FRAME_SIZE),
                "the first frame past the space is not allocatable");
    TEST_ASSERT_EQ(sp.used, used_before, "and the used count is back where it was");
}

/* Between-holds hook: once a candidate run has been read to within `near`
 * frames of its end, it takes that run's first frame, already read as free,
 * as another allocator could, once. */
struct pmm_steal {
    struct pmm_space *sp;
    uint64_t count, near;
    uintptr_t stolen;
};

static void pmm_steal_between(void *ctx, uint64_t cand_phys, uint64_t seen)
{
    struct pmm_steal *st = (struct pmm_steal *)ctx;

    if (cand_phys == ~0ULL || st->stolen || seen + st->near < st->count)
        return;
    st->stolen = pmm_test_space_take(st->sp, cand_phys, cand_phys + PMM_FRAME_SIZE, 1);
}

/* A frame of a nearly read candidate run taken between the scan's lock
 * holds, 4 frames (two holds) or 64 frames before its end, is never in the
 * run returned: the part read under earlier holds is checked again in the
 * hold that takes the run, the scan reports that recheck failing, and the
 * run just past the stolen frame is returned. The space is a fixture, so the
 * candidate and its fallback are exactly known. */
static void test_pmm_contiguous_contested(void)
{
    static const uint64_t near[2] = { 4u, 64u };
    const uint64_t count = 130;
    unsigned int k;

    for (k = 0; k < 2u; k++) {
        struct pmm_space sp;
        struct pmm_steal st = { pmm_fx_init(&sp, 0, 0, PMM_FX_FRAMES), count, near[k], 0 };
        struct pmm_scan_obs obs;
        uintptr_t run;

        obs.lower_hint = ~0ULL;
        run = pmm_test_space_scan(&sp, 0, PMM_FX_FRAMES * PMM_FRAME_SIZE, count, 2u,
                                  pmm_steal_between, &st, &obs);
        TEST_ASSERT_EQ(st.stolen, (uintptr_t)PMM_FRAME_SIZE, "the hook took the candidate's first frame");
        TEST_ASSERT_EQ(run, 2u * PMM_FRAME_SIZE, "the run just past the stolen frame is returned");
        TEST_ASSERT(obs.recheck_fail >= 1u, "the whole-run recheck caught the taken frame");
        TEST_ASSERT_EQ(pmm_test_space_frame_is_free(&sp, st.stolen), 0, "the stolen frame stays held");
        TEST_ASSERT_EQ(sp.used, 1u + 1u + count, "frame 0, the stolen frame and the run are used");
        TEST_ASSERT_EQ(sp.lock, 0u, "the space's lock is released after a contested scan");
    }
}

/* Between-holds hook for the free-behind test: when the search is reading
 * the upper half, release the lower half and take the upper half's first
 * frame, as other allocators could. */
struct pmm_behind {
    struct pmm_space *sp;
    uintptr_t lower, upper, stolen;
};

static void pmm_behind_between(void *ctx, uint64_t cand_phys, uint64_t seen)
{
    struct pmm_behind *b = (struct pmm_behind *)ctx;

    (void)seen;
    if (b->stolen || cand_phys != b->upper)
        return;
    (void)pmm_test_space_free(b->sp, b->lower, 64);
    b->stolen = pmm_test_space_take(b->sp, b->upper, b->upper + PMM_FRAME_SIZE, 1);
}

/* A run freed behind the search's cursor while the upper candidate is lost
 * is still found: the failed search sees a release happened and searches
 * again (without that it reports exhaustion with a free run in range). The
 * lower half is frames 1..64, the upper 65..128, everything above is used. */
static void test_pmm_contiguous_free_behind(void)
{
    struct pmm_space sp;
    struct pmm_behind b = { pmm_fx_init(&sp, 1, 65, 129), PMM_FRAME_SIZE,
                            65u * PMM_FRAME_SIZE, 0 };
    uintptr_t run;

    run = pmm_test_space_scan(&sp, 0, PMM_FX_FRAMES * PMM_FRAME_SIZE, 64, 16u,
                              pmm_behind_between, &b, (struct pmm_scan_obs *)0);
    TEST_ASSERT_EQ(b.stolen, 65u * PMM_FRAME_SIZE, "the hook took the upper half's first frame");
    TEST_ASSERT_EQ(run, (uintptr_t)PMM_FRAME_SIZE, "the run freed behind the cursor is returned");
    TEST_ASSERT_EQ(sp.lock, 0u, "the space's lock is released after the search");
}

/* Between-holds hook for the churn test: halves L and U with a used frame
 * between them. Whenever the scan's candidate is a half's first frame, the
 * hook releases what it holds of the other half and takes this half's first
 * frame, so every search that drops its lock loses its run. */
struct pmm_churn {
    struct pmm_space *sp;
    uintptr_t l, u, stolen;
    int l_held;
    unsigned int acts;
};

static void pmm_churn_between(void *ctx, uint64_t cand_phys, uint64_t seen)
{
    struct pmm_churn *c = (struct pmm_churn *)ctx;

    (void)seen;
    if ((cand_phys != c->l && cand_phys != c->u) || cand_phys == c->stolen || c->acts >= 8u)
        return;
    c->acts++;
    if (c->l_held) {
        (void)pmm_test_space_free(c->sp, c->l, 64);
        c->l_held = 0;
    } else if (c->stolen) {
        (void)pmm_test_space_free(c->sp, c->stolen, 1);
    }
    c->stolen = pmm_test_space_take(c->sp, cand_phys, cand_phys + PMM_FRAME_SIZE, 1);
}

/* Releases that keep racing every chunked search end in one coherent pass
 * that holds the lock throughout, so the run that exists is found (without
 * that pass the search reports exhaustion). L is frames 1..64, frame 65 is
 * used, U is 66..129, everything above is used. */
static void test_pmm_contiguous_churn(void)
{
    struct pmm_space sp;
    struct pmm_churn c = { pmm_fx_init(&sp, 1, 66, 130), PMM_FRAME_SIZE,
                           66u * PMM_FRAME_SIZE, 0, 1, 0 };
    uintptr_t run;

    run = pmm_test_space_scan(&sp, 0, PMM_FX_FRAMES * PMM_FRAME_SIZE, 64, 16u,
                              pmm_churn_between, &c, (struct pmm_scan_obs *)0);
    TEST_ASSERT(c.acts >= 3u, "the hook broke the run of every chunked search");
    TEST_ASSERT(c.stolen == c.l || c.stolen == c.u, "the hook holds one half's first frame");
    TEST_ASSERT_EQ(run, c.stolen == c.l ? c.u : c.l,
                   "the coherent final pass found the half the hook does not hold");
    if (run == c.l || run == c.u) {
        uint64_t f;
        int all_used = 1;

        for (f = 0; f < 64u; f++)
            if (pmm_test_space_frame_is_free(&sp, run + f * PMM_FRAME_SIZE))
                all_used = 0;
        TEST_ASSERT_EQ(all_used, 1, "the final pass claimed all 64 frames it returned");
        TEST_ASSERT_EQ(pmm_test_space_free(&sp, run, 64), 64u, "the returned run releases whole");
        TEST_ASSERT_EQ(pmm_test_space_frame_is_free(&sp, c.stolen), 0,
                       "the hook's frame stays held after the run is released");
    }
    TEST_ASSERT_EQ(sp.lock, 0u, "the space's lock is released after the churn search");
}

/* The allocation record retires one outstanding allocation per release, so
 * a frame allocated, freed and allocated again stays outstanding until its
 * second release. Driven with a known sequence for one frame number. */
static uint32_t s_track_dpc_ran;

static void pmm_track_feed_dpc(KDPC *dpc, void *ctx, void *a1, void *a2)
{
    (void)dpc; (void)ctx; (void)a1; (void)a2;
    pmm_test_track_feed(0, 0x12346u);
    __atomic_store_n(&s_track_dpc_ran, 1u, __ATOMIC_RELEASE);
}

static void test_pmm_track_reuse(void)
{
    const uint64_t fr = 0x12345u;
    uint32_t n = 0;

    pmm_test_track_begin();
    pmm_test_track_feed(0, fr);
    pmm_test_track_feed(1, fr);
    pmm_test_track_feed(0, fr);
    TEST_ASSERT_EQ(pmm_test_track_end(&n), 0, "the second allocation is still outstanding");
    TEST_ASSERT_EQ(n, 2u, "two allocations were recorded");

    pmm_test_track_begin();
    pmm_test_track_feed(0, fr);
    pmm_test_track_feed(1, fr);
    pmm_test_track_feed(0, fr);
    pmm_test_track_feed(1, fr);
    TEST_ASSERT_EQ(pmm_test_track_end(&n), 1, "released twice, the frame balances");
    TEST_ASSERT_EQ(n, 2u, "and both allocations were recorded");

    /* A DPC that runs on this CPU while this task is current (drained by
     * KeLowerIrql here) is not this task's allocation and is not recorded. */
    {
        KDPC dpc;
        KIRQL old;

        s_track_dpc_ran = 0;
        KeInitializeDpc(&dpc, pmm_track_feed_dpc, (void *)0);
        KeSetTargetProcessorDpc(&dpc, smp_this_cpu()->cpu_id);
        pmm_test_track_begin();
        KeRaiseIrql(DISPATCH_LEVEL, &old);
        TEST_ASSERT_EQ(KeInsertQueueDpc(&dpc, (void *)0, (void *)0), 1, "the DPC is queued");
        KeLowerIrql(old);
        /* Drained on the lower; flush only if it has not run (the KDPC is
         * on this stack and must not be left queued). */
        if (!__atomic_load_n(&s_track_dpc_ran, __ATOMIC_ACQUIRE))
            KeFlushQueuedDpcs();
        TEST_ASSERT_EQ(__atomic_load_n(&s_track_dpc_ran, __ATOMIC_ACQUIRE), 1u, "the DPC ran");
        TEST_ASSERT_EQ(pmm_test_track_end(&n), 1, "nothing outstanding for this task");
        TEST_ASSERT_EQ(n, 0u, "the DPC's allocation was not recorded");
    }
}

/* A run longer than one 64-frame bitmap word is found and taken whole by the
 * word-skipping scan. Judged only by the frames this test owns. */
static void test_pmm_contiguous_across_words(void)
{
    const uint64_t count = 130;     /* at least two whole words plus a tail */
    uintptr_t run = pmm_alloc_contiguous(count);
    uint64_t i;
    int all_used = 1;

    TEST_ASSERT(run != 0, "a 130-frame run is allocated");
    if (!run)
        return;
    for (i = 0; i < count; i++)
        if (pmm_frame_is_free(run + i * PMM_FRAME_SIZE)) all_used = 0;
    TEST_ASSERT_EQ(all_used, 1, "every frame of the run is held");
    TEST_ASSERT_EQ(pmm_free_contiguous(run, count), count, "and every one is released");
    TEST_ASSERT_EQ(pmm_test_lock_acquirable(), 1, "lock released after the word scan");

    /* The same run found across many lock holds (2 frames scanned per hold):
     * the run is checked again whole before it is taken. */
    run = pmm_test_contiguous_chunked(count, 2u, (void (*)(void *, uint64_t, uint64_t))0,
                                      (void *)0, (struct pmm_scan_obs *)0);
    TEST_ASSERT(run != 0, "a 130-frame run is found across 2-frame lock holds");
    if (!run)
        return;
    all_used = 1;
    for (i = 0; i < count; i++)
        if (pmm_frame_is_free(run + i * PMM_FRAME_SIZE)) all_used = 0;
    TEST_ASSERT_EQ(all_used, 1, "every frame of the chunked run is held");
    TEST_ASSERT_EQ(pmm_free_contiguous(run, count), count, "and every one is released");
    TEST_ASSERT_EQ(pmm_test_lock_acquirable(), 1, "lock released after the chunked scan");
}

static void test_pmm_fault_inject_irql_gate(void)
{
    uint64_t pre = pmm_alloc_fail_injections_triggered();
    pmm_alloc_fail_next();

    KIRQL old;
    KeRaiseIrql(DISPATCH_LEVEL, &old);
    uintptr_t hi = pmm_alloc_frame();
    KeLowerIrql(old);
    TEST_ASSERT(hi != 0,
                "pmm_alloc_frame at DISPATCH_LEVEL does NOT consume the pending injection");
    if (hi) pmm_free_frame(hi);

    uintptr_t lo = pmm_alloc_frame();
    TEST_ASSERT(lo == 0,
                "countdown still armed at PASSIVE -- fires now");
    uint64_t post = pmm_alloc_fail_injections_triggered();
    TEST_ASSERT_EQ(post - pre, 1u,
                   "IRQ-context call did not increment injection counter");
}

/* Task-filter: armed for foreign PID, current-CPU alloc must NOT fire
 * and countdown stays armed. Mirrors test_heap_fault_inject_task_filter
 * exactly so a field mix-up in pmm_fault_should_fire is caught. */
static void test_pmm_fault_inject_task_filter(void)
{
    uint64_t pre = pmm_alloc_fail_injections_triggered();

    pmm_alloc_fail_next();
    pmm_alloc_fail_task_filter_set(0xFFFFFFFFu);
    uintptr_t a = pmm_alloc_frame();
    TEST_ASSERT(a != 0, "task-filter skips non-matching task");
    if (a) pmm_free_frame(a);
    TEST_ASSERT_EQ(pmm_alloc_fail_injections_triggered(), pre,
                   "pmm injection counter unchanged when task-filter blocks");

    pmm_alloc_fail_task_filter_clear();
    uintptr_t b = pmm_alloc_frame();
    TEST_ASSERT(b == 0, "countdown preserved across filter-blocked calls -- fires now");
    TEST_ASSERT_EQ(pmm_alloc_fail_injections_triggered() - pre, 1u,
                   "exactly 1 pmm fire after filter clear");
}

/* Max-injections auto-reload: arm once, expect N fires. Mirror of the
 * heap-side test -- catches auto-reload regressions in the pmm copy. */
static void test_pmm_fault_inject_max_cap(void)
{
    uint64_t pre = pmm_alloc_fail_injections_triggered();
    pmm_alloc_fail_max_injections_set(3);
    pmm_alloc_fail_next();

    int null_hits = 0;
    uintptr_t frames[10] = {0};
    for (int i = 0; i < 10; i++) {
        frames[i] = pmm_alloc_frame();
        if (!frames[i])
            null_hits++;
    }
    TEST_ASSERT_EQ(null_hits, 3, "pmm max_injections=3 + single arm produces 3 NULLs");
    TEST_ASSERT_EQ(pmm_alloc_fail_fired_counter(), 3u,
                   "pmm fired_counter equals cap after auto-reload stops");
    TEST_ASSERT_EQ(pmm_alloc_fail_injections_triggered() - pre, 3u,
                   "pmm injection counter advanced by exactly 3");

    /* Free the 7 allocations that succeeded. */
    for (int i = 0; i < 10; i++)
        if (frames[i]) pmm_free_frame(frames[i]);

    pmm_alloc_fail_max_injections_clear();
}

/* Coherent hierarchical run-tree regression:
 * 1) Across 16,384 frames (256 leaves x 64 frames) with every leaf fragmented
 *    except one 512-frame cross-leaf run at the high end, finding the run AND
 *    proving subsequent exhaustion each take strictly bounded O(log C) tree
 *    steps (never scanning all 256 words under one IRQ-off hold).
 * 2) Clipped [lo, hi) interval queries respect partial leaf boundaries.
 * 3) Under release churn past PMM_SCAN_RESTARTS, the coherent final check
 *    uses the run tree with bounded steps and finds a run freed behind the
 *    cursor without a whole-memory scan or false OOM. */
struct pmm_tree_churn_ctx {
    struct pmm_space *sp;
    uint32_t          calls;
    int               freed_target;
};

static void pmm_tree_churn_between(void *vctx, uint64_t cand_phys, uint64_t seen)
{
    struct pmm_tree_churn_ctx *c = (struct pmm_tree_churn_ctx *)vctx;
    (void)cand_phys;
    (void)seen;
    c->calls++;
    /* Each chunked pass over [64, 15000) with chunk=4096 makes 3 unlocks
     * (at 4160, 8256, 12352). Free 1 stray frame on each of the first 9 holds
     * (3 passes: initial + 2 chunked restarts) to bump sp->gen and force the
     * coherent final tree fallback (restarts > PMM_SCAN_RESTARTS), and free
     * [128, 328) on the 9th hold (last unlock of the last chunked pass, behind
     * its cursor at 12352) so ONLY the coherent tree fallback can find it! */
    if (c->calls <= 9u) {
        (void)pmm_test_space_free(c->sp, (uintptr_t)(1000u + 64u * c->calls) * PMM_FRAME_SIZE, 1u);
    }
    if (c->calls == 9u && !c->freed_target) {
        c->freed_target = 1;
        (void)pmm_test_space_free(c->sp, (uintptr_t)128u * PMM_FRAME_SIZE, 200u);
    }
}

static void test_pmm_coherent_tree_bound_and_churn(void)
{
    static uint8_t bm[2048]; /* 16,384 frames = 256 leaves * 64 frames/leaf */
    struct pmm_space sp;
    uint64_t f;
    uintptr_t got;
    uint32_t steps;

    /* Set leaf 0 all-used and fragment every other leaf at BOTH bit 0 and
     * bit 63 except leaves 240..247 (frames 15360..15871 = exactly 512
     * contiguous free frames, bounded used at 15359 and 15872). */
    for (f = 0; f < sizeof(bm); f++)
        bm[f] = 0u;
    for (f = 0; f < 64u; f++)
        bm[f / 8u] |= (uint8_t)(1u << (f % 8u));
    for (f = 64u; f < 16384u; f += 64u) {
        if (f < 15360u || f >= 15872u) {
            bm[f / 8u] |= (uint8_t)(1u << (f % 8u));
            bm[(f + 63u) / 8u] |= (uint8_t)(1u << ((f + 63u) % 8u));
        }
    }
    pmm_test_space_init(&sp, bm, 16384u);

    /* 1) Large cross-leaf take at high end succeeds in bounded O(log C) steps
     * (including search + atomic lazy_used claim + ancestor summary merges). */
    got = pmm_test_space_take(&sp, 0u, 16384u * PMM_FRAME_SIZE, 512u);
    steps = pmm_test_space_last_hold_steps(&sp);
    TEST_ASSERT_EQ(got, (uintptr_t)15360u * PMM_FRAME_SIZE,
                   "hierarchical run tree located exact high-end 512-frame run");
    TEST_ASSERT(steps > 0u && steps <= 128u,
                "hierarchical run tree search + atomic claim + pushdown stayed O(log C) bounded");
    TEST_ASSERT_EQ(pmm_test_space_frame_is_free(&sp, (uintptr_t)15500u * PMM_FRAME_SIZE), 0,
                   "lazily claimed interior frame reads as used on direct inspection");

    /* 1b) Clipped sub-range query strictly inside the lazily-claimed internal
     * ancestor MUST push down lazy_used and return 0 (zero overlapping allocs). */
    got = pmm_test_space_take(&sp, (uintptr_t)15424u * PMM_FRAME_SIZE,
                              (uintptr_t)15744u * PMM_FRAME_SIZE, 64u);
    TEST_ASSERT_EQ(got, (uintptr_t)0,
                   "clipped query inside lazily-claimed ancestor returns 0 (no overlap)");

    /* 2) Immediate coherent exhaustion proof takes <= 32 steps (no 256-word scan). */
    got = pmm_test_space_take(&sp, 0u, 16384u * PMM_FRAME_SIZE, 512u);
    steps = pmm_test_space_last_hold_steps(&sp);
    TEST_ASSERT_EQ(got, (uintptr_t)0,
                   "exhaustion proof returns 0 once 512-frame run is taken");
    TEST_ASSERT(steps > 0u && steps <= 48u,
                "coherent exhaustion proof + pushdown finished in bounded O(log C) steps");

    /* 3) Free 512-frame run and verify clipped [lo, hi) boundary handling. */
    TEST_ASSERT_EQ(pmm_test_space_free(&sp, (uintptr_t)15360u * PMM_FRAME_SIZE, 512u),
                   512u, "freed all 512 lazily-claimed frames back to fixture");
    got = pmm_test_space_take(&sp, (uintptr_t)15370u * PMM_FRAME_SIZE,
                              (uintptr_t)15860u * PMM_FRAME_SIZE, 500u);
    TEST_ASSERT_EQ(got, (uintptr_t)0,
                   "clipped [lo, hi) rejects run exceeding clipped window (490 < 500)");
    got = pmm_test_space_take(&sp, (uintptr_t)15370u * PMM_FRAME_SIZE,
                              (uintptr_t)15860u * PMM_FRAME_SIZE, 480u);
    TEST_ASSERT_EQ(got, (uintptr_t)15370u * PMM_FRAME_SIZE,
                   "clipped [lo, hi) allocates exact run starting at partial left leaf");
    TEST_ASSERT_EQ(pmm_test_space_free(&sp, got, 480u), 480u,
                   "released clipped run cleanly");

    /* 4) Release churn past PMM_SCAN_RESTARTS resolves coherently via run tree. */
    for (f = 0; f < sizeof(bm); f++)
        bm[f] = 0xFFu;
    pmm_test_space_init(&sp, bm, 16384u);
    (void)pmm_test_space_free(&sp, (uintptr_t)16000u * PMM_FRAME_SIZE, 200u);
    {
        struct pmm_tree_churn_ctx c = { &sp, 0u, 0 };
        struct pmm_scan_obs obs = { 0u, 0u, 64ULL };
        got = pmm_test_space_scan(&sp, 0u, (uintptr_t)15000u * PMM_FRAME_SIZE,
                                  200u, 4096u, pmm_tree_churn_between, &c, &obs);
        TEST_ASSERT(c.calls >= 9u && c.freed_target == 1,
                    "release churn exhausted chunked restarts and entered coherent tree fallback");
        TEST_ASSERT_EQ(got, (uintptr_t)128u * PMM_FRAME_SIZE,
                       "release churn final coherent tree query found freed cross-leaf run");
        TEST_ASSERT(pmm_test_space_last_hold_steps(&sp) > 0u &&
                    pmm_test_space_last_hold_steps(&sp) <= 96u,
                    "release churn coherent final pass ran via tree and stayed O(log C) bounded");
    }

    /* 5) Non-64-aligned physical frame count (1000 vs 1024 frames): differential
     * assertion proves all 40 trailing per-frame reads in pmm_run_recompute_leaf
     * are instrumented (1000-frame leaf 15 has 40 trailing frames vs 1024-frame
     * leaf 15's 1 full 64-bit word -> exact delta of 39 steps). */
    {
        static uint8_t bm_odd[128];     /* 1024 bits, space uses 1000 frames */
        static uint8_t bm_aligned[128]; /* 1024 bits, space uses 1024 frames */
        struct pmm_space sp_odd;
        struct pmm_space sp_aligned;
        uint32_t steps_odd, steps_aligned;
        for (f = 0; f < sizeof(bm_odd); f++) {
            bm_odd[f] = 0u;
            bm_aligned[f] = 0u;
        }
        bm_odd[0] = 0xFFu;
        bm_aligned[0] = 0xFFu;

        /* Complete aligned baseline before initializing sp_odd (both use the
         * single static test run-tree buffer via pmm_test_space_init). */
        pmm_test_space_init(&sp_aligned, bm_aligned, 1024u);
        got = pmm_test_space_take(&sp_aligned, (uintptr_t)960u * PMM_FRAME_SIZE,
                                  (uintptr_t)1000u * PMM_FRAME_SIZE, 36u);
        steps_aligned = pmm_test_space_last_hold_steps(&sp_aligned);
        TEST_ASSERT_EQ(got, (uintptr_t)960u * PMM_FRAME_SIZE,
                       "word-aligned baseline space allocated trailing 36-frame run");

        pmm_test_space_init(&sp_odd, bm_odd, 1000u);
        got = pmm_test_space_take(&sp_odd, (uintptr_t)960u * PMM_FRAME_SIZE,
                                  (uintptr_t)1000u * PMM_FRAME_SIZE, 36u);
        steps_odd = pmm_test_space_last_hold_steps(&sp_odd);
        TEST_ASSERT_EQ(got, (uintptr_t)960u * PMM_FRAME_SIZE,
                       "non-word-aligned space allocated trailing 36-frame run");
        TEST_ASSERT(steps_odd > steps_aligned &&
                    (steps_odd - steps_aligned) == 39u,
                    "trailing partial-word recompute counts all 40 per-frame steps vs 1 word");
        TEST_ASSERT_EQ(pmm_test_space_free(&sp_odd, got, 36u), 36u,
                       "released trailing partial-word run cleanly");
    }

    /* 6) Maximum-geometry 4 GiB fixture (1048576 frames = 4096 leaves * 256 frames):
     * fragmented partial-left + full-lazy-middle + partial-right claim, clipped
     * sub-claim rejection inside lazy leaves, lazy materialization, and
     * alternating-bit (0xAA) constant-time SWAR leaf update verification. */
    {
        static uint8_t bm_max[131072]; /* 1048576 bits = 4 GiB simulated space */
        const uint64_t max_frames = 1048576ull;
        struct pmm_space sp_max;
        for (f = 0; f < sizeof(bm_max); f++)
            bm_max[f] = 0xFFu;
        pmm_test_space_init(&sp_max, bm_max, max_frames);
        /* Free 5200 contiguous frames spanning partial left, full lazy middle, partial right. */
        (void)pmm_test_space_free(&sp_max, (uintptr_t)1027584ull * PMM_FRAME_SIZE, 5200u);
        got = pmm_test_space_take(&sp_max, 0u, max_frames * PMM_FRAME_SIZE, 5000u);
        steps = pmm_test_space_last_hold_steps(&sp_max);
        TEST_ASSERT_EQ(got, (uintptr_t)1027584ull * PMM_FRAME_SIZE,
                       "4 GiB fixture allocated 5000-frame cross-leaf run");
        TEST_ASSERT(steps > 0u && steps <= 128u,
                    "4 GiB partial+lazy claim stayed O(log C + leaf_words) bounded");
        /* Lower sp_max.hint below lazy interior leaves without materializing them
         * so the clipped query genuinely traverses the run tree and rejects in O(log C). */
        (void)pmm_test_space_free(&sp_max, (uintptr_t)1024000ull * PMM_FRAME_SIZE, 1u);
        TEST_ASSERT_EQ(pmm_test_space_take(&sp_max,
                                           (uintptr_t)1028096ull * PMM_FRAME_SIZE,
                                           (uintptr_t)1032192ull * PMM_FRAME_SIZE, 64u),
                       (uintptr_t)0,
                       "4 GiB clipped query inside lazy interior leaves returns 0");
        steps = pmm_test_space_last_hold_steps(&sp_max);
        TEST_ASSERT(steps > 0u && steps <= 64u,
                    "4 GiB clipped lazy-leaf query walked tree and stayed O(log C) bounded");
        TEST_ASSERT_EQ(pmm_test_space_frame_is_free(&sp_max,
                                                    (uintptr_t)1030000ull * PMM_FRAME_SIZE),
                       0, "4 GiB lazy leaf materializes as used on inspection");
        TEST_ASSERT_EQ(pmm_test_space_free(&sp_max, got, 5000u), 5000u,
                       "4 GiB fixture freed all 5000 frames cleanly");

        /* Alternating-bit (0xAA) fragmentation: O(1) SWAR leaf summary proves
         * exhaustion for count=2 in O(log C) without scanning bit-by-bit, while
         * single-frame take succeeds in O(log C + 1 word). */
        for (f = 0; f < sizeof(bm_max); f++)
            bm_max[f] = 0xAAu;
        bm_max[0] |= 0x01u; /* keep frame 0 used so first free frame is frame 2 (non-zero phys) */
        pmm_test_space_init(&sp_max, bm_max, max_frames);
        TEST_ASSERT_EQ(pmm_test_space_take(&sp_max, 0u, max_frames * PMM_FRAME_SIZE, 2u),
                       (uintptr_t)0,
                       "alternating 0xAA 4 GiB space rejects 2-frame run immediately");
        steps = pmm_test_space_last_hold_steps(&sp_max);
        TEST_ASSERT(steps > 0u && steps <= 96u,
                    "alternating 0xAA 4 GiB exhaustion proof stayed O(log C) bounded");
        got = pmm_test_space_take(&sp_max, 0u, max_frames * PMM_FRAME_SIZE, 1u);
        TEST_ASSERT_EQ(got, (uintptr_t)2u * PMM_FRAME_SIZE,
                       "alternating 0xAA 4 GiB single-frame take found frame 2");
        TEST_ASSERT(pmm_test_space_last_hold_steps(&sp_max) > 0u &&
                    pmm_test_space_last_hold_steps(&sp_max) <= 96u,
                    "alternating 0xAA 4 GiB single-frame take stayed O(log C) bounded");
    }
}

/* Registration */
void test_register_pmm(void)
{
    test_suite_register_cat("PMM: alloc+free", test_pmm_alloc_free, TEST_CAT_MM);
    test_suite_register_cat("PMM: contiguous", test_pmm_contiguous, TEST_CAT_MM);
    test_suite_register_cat("PMM: free_contiguous frees every frame",
                            test_pmm_free_contiguous_frees_all, TEST_CAT_MM);
    test_suite_register_cat("PMM: free_contiguous degenerate input",
                            test_pmm_free_contiguous_degenerate, TEST_CAT_MM);
    test_suite_register_cat("PMM: alloc_pages_hhdm round-trip",
                            test_pmm_alloc_pages_hhdm, TEST_CAT_MM);
    test_suite_register_cat("PMM: alloc_pages_hhdm rejects zero bytes",
                            test_pmm_alloc_pages_hhdm_zero, TEST_CAT_MM);
    test_suite_register_cat("PMM: alloc_pages_hhdm NULL outputs",
                            test_pmm_alloc_pages_hhdm_null_outputs, TEST_CAT_MM);
    test_suite_register_cat("PMM: alloc_pages_hhdm page rounding boundaries",
                            test_pmm_alloc_pages_hhdm_rounding, TEST_CAT_MM);
    test_suite_register_cat("PMM: alloc_pages_hhdm rejects rounding overflow",
                            test_pmm_alloc_pages_hhdm_overflow, TEST_CAT_MM);
    test_suite_register_cat("PMM: alloc_pages_hhdm surfaces OOM as NULL",
                            test_pmm_alloc_pages_hhdm_oom, TEST_CAT_MM);
    test_suite_register_cat("MM: HHDM extent bounds whole range",
                            test_mm_phys_extent_in_hhdm, TEST_CAT_MM);
    test_suite_register_cat("PMM: fault-inject pmm_alloc_fail_next",
                            test_pmm_fault_inject_next, TEST_CAT_MM);
    test_suite_register_cat("PMM: fault-inject countdown(3)",
                            test_pmm_fault_inject_countdown, TEST_CAT_MM);
    test_suite_register_cat("PMM: memory map order", test_pmm_map_ordered, TEST_CAT_MM);
    test_suite_register_cat("PMM: bitmap placement", test_pmm_bitmap_place, TEST_CAT_MM);
    test_suite_register_cat("PMM: memory for the next boot", test_pmm_firmware_free, TEST_CAT_MM);
    test_suite_register_cat("PMM: low mappings", test_pmm_low_mappings, TEST_CAT_MM);
    test_suite_register_cat("PMM: a refused direct-map extent releases the whole run",
                            test_pmm_hhdm_extent_refused_releases_run, TEST_CAT_MM);
    test_suite_register_cat("PMM: lock released on every path",
                            test_pmm_lock_released_on_every_path, TEST_CAT_MM);
    test_suite_register_cat("PMM: contiguous runs across bitmap words",
                            test_pmm_contiguous_across_words, TEST_CAT_MM);
    test_suite_register_cat("PMM: contested contiguous scan never hands out a taken frame",
                            test_pmm_contiguous_contested, TEST_CAT_MM);
    test_suite_register_cat("PMM: a run freed behind the search cursor is still found",
                            test_pmm_contiguous_free_behind, TEST_CAT_MM);
    test_suite_register_cat("PMM: release churn ends in one coherent search",
                            test_pmm_contiguous_churn, TEST_CAT_MM);
    test_suite_register_cat("PMM: coherent hierarchical run tree & bounded hold",
                            test_pmm_coherent_tree_bound_and_churn, TEST_CAT_MM);
    test_suite_register_cat("PMM: a released frame retires one outstanding allocation",
                            test_pmm_track_reuse, TEST_CAT_MM);
    test_suite_register_cat("PMM: fault-inject IRQL gate (IRQ context bypass)",
                            test_pmm_fault_inject_irql_gate, TEST_CAT_MM);
    test_suite_register_cat("PMM: fault-inject task-filter",
                            test_pmm_fault_inject_task_filter, TEST_CAT_MM);
    test_suite_register_cat("PMM: fault-inject max-injections cap",
                            test_pmm_fault_inject_max_cap, TEST_CAT_MM);
}

#endif /* KERNEL_TESTS */
