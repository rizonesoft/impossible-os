/* ============================================================================
 * test-memmap-layout.c -- host-side behavioral gate for the kernel memory map
 *
 * include/kernel/mm/memmap.h pins the canonical address-space layout with
 * _Static_assert, which covers the CONSTANTS. It cannot cover the behavior of
 * the inline translation helpers: a static-inline call is not an integer
 * constant expression, so no assert can evaluate one. That blind spot is not
 * hypothetical -- the image-window range check originally used an exclusive
 * bound (BASE + SIZE) which wraps to 0 at the top of the address space, making
 * mm_virt_in_image() reject every valid kernel symbol while every assert in
 * the header still passed.
 *
 * This runs on the HOST (gcc, no kernel image, zero bytes of .text/.bss), so
 * it works while the kernel BSS ceiling blocks the in-kernel suite. The
 * in-kernel suite (src/kernel/test/test_highhalf.c) returns and supersedes the
 * runtime half of this once the higher-half relocation retires that ceiling;
 * this gate stays as the compile-host-side net.
 *
 * Usage: bash tools/memmap-check/check.sh
 * Dependencies: a 64-bit host C compiler. No network, no kernel build.
 * ============================================================================ */

#include <stdio.h>
#include <string.h>
#include "kernel/mm/memmap.h"
#include "boot/boot_hhdm_retag.h"

static int g_fails;

static void check(int cond, const char *what)
{
    if (cond) {
        printf("  ok   %s\n", what);
    } else {
        printf("  FAIL %s\n", what);
        g_fails++;
    }
}

/* ---- Image-window range checks (the exclusive-bound wrap) ---------------- */

static void test_image_window_bounds(void)
{
    printf("image window range checks:\n");

    /* The wrap itself: this is WHY the helpers use an inclusive last address.
     * If someone reintroduces `v < BASE + SIZE`, this documents what happens. */
    check(MM_KERNEL_VIRT_BASE + MM_KERNEL_IMAGE_SIZE == 0ULL,
        "exclusive image-window end wraps to 0 (inclusive bound is mandatory)");
    check(MM_KERNEL_IMAGE_LAST == 0xffffffffffffffffULL,
        "inclusive image-window end is UINT64_MAX");

    check(mm_virt_in_image(MM_KERNEL_IMAGE_BASE),
        "first valid image address is accepted");
    check(mm_virt_in_image(MM_KERNEL_IMAGE_LAST),
        "UINT64_MAX (last image address) is accepted");
    check(!mm_virt_in_image(MM_KERNEL_IMAGE_BASE - 1ULL),
        "address one below the image start is rejected");
    check(!mm_virt_in_image(0ULL),
        "null is not an image address");
}

/* ---- The two physical<->virtual relations -------------------------------- */

static void test_image_relation(void)
{
    printf("image relation:\n");

    check(mm_image_virt_to_phys((const void *)(uintptr_t)MM_KERNEL_IMAGE_BASE)
              == MM_KERNEL_PHYS_BASE,
        "image VA -> phys returns the LMA (not the failure sentinel)");
    check(mm_image_virt_to_phys((const void *)(uintptr_t)MM_KERNEL_IMAGE_LAST)
              == MM_KERNEL_PHYS_LAST,
        "last image VA -> last expressible phys");
    check(mm_image_phys_to_virt(MM_KERNEL_PHYS_BASE)
              == (void *)(uintptr_t)MM_KERNEL_IMAGE_BASE,
        "phys LMA -> image VA round-trips");

    /* The inverse must reject rather than wrap an out-of-range input into an
     * unrelated virtual address. */
    check(mm_image_phys_to_virt(MM_KERNEL_PHYS_LAST + 1ULL) == NULL,
        "phys above the image window is rejected (no wrap)");
    check(mm_image_phys_to_virt(0ULL) == NULL,
        "phys below the image LMA is rejected");
}

static void test_hhdm_relation(void)
{
    printf("HHDM relation:\n");

    /* Physical 0 is deliberately NOT in this set: it is not an allocatable
     * frame (pmm_init reserves the low 1 MiB) and admitting it would collide
     * with the 0 failure sentinel. It is asserted as REJECTED below -- an
     * earlier version of this test round-tripped 0 and thereby masked exactly
     * that ambiguity instead of detecting it. */
    const uint64_t sample[] = { 0x1000ULL, 0x200000ULL, 0xdeadb000ULL,
                                MM_HHDM_SIZE - 1ULL };
    unsigned i;

    for (i = 0; i < sizeof(sample) / sizeof(sample[0]); i++) {
        void *v = mm_phys_to_hhdm(sample[i]);
        check(v != NULL && mm_hhdm_to_phys(v) == sample[i],
            "phys -> HHDM -> phys round-trips");
        check(mm_virt_in_hhdm((uint64_t)(uintptr_t)v),
            "HHDM alias lands inside the direct-map window");
    }

    check(mm_phys_to_hhdm(MM_HHDM_SIZE) == NULL,
        "phys at the HHDM extent has no alias");
    check(mm_phys_in_hhdm(MM_HHDM_SIZE - 1ULL),
        "last aliasable phys is in range");
}

/* The 0-sentinel contract, stated as its own test because both relations
 * report failure by returning 0/NULL: no VALID input may ever produce 0, or a
 * caller cannot distinguish success from rejection. */
static void test_zero_sentinel_is_unambiguous(void)
{
    printf("zero-sentinel contract:\n");

    check(!mm_phys_in_hhdm(0ULL),
        "physical 0 is not an HHDM-aliasable frame");
    check(mm_phys_to_hhdm(0ULL) == NULL,
        "mm_phys_to_hhdm(0) is rejected, not translated");

    /* The forward and inverse domains must exclude exactly the same page.
     * Asserting only that mm_hhdm_to_phys(MM_HHDM_BASE) == 0 is NOT enough --
     * that passes whether the base was rejected or "successfully" translated
     * to 0, so it would codify the ambiguity instead of detecting it. Assert
     * the PREDICATE rejects it, which is what makes the 0 a rejection. */
    check(!mm_virt_in_hhdm(MM_HHDM_BASE),
        "HHDM base (alias of phys 0) is OUTSIDE the valid inverse domain");
    check(mm_hhdm_to_phys((const void *)(uintptr_t)MM_HHDM_BASE) == 0ULL,
        "HHDM base yields the sentinel because it was rejected");
    check(mm_virt_in_hhdm(MM_HHDM_BASE + 1ULL),
        "the address just above the HHDM base IS in the valid domain");
    check(mm_hhdm_to_phys((const void *)(uintptr_t)(MM_HHDM_BASE + 1ULL)) == 1ULL,
        "first valid direct-map address translates to phys 1, not the sentinel");
    check(!mm_phys_in_image(0ULL),
        "physical 0 is not an image address");
    check(mm_image_phys_to_virt(0ULL) == NULL,
        "mm_image_phys_to_virt(0) is rejected, not translated");

    /* The property that matters, swept from BOTH directions: no input that a
     * range predicate ACCEPTS may translate to the failure value. */
    uint64_t phys_probes[] = { 1ULL, 0x1000ULL, 0x200000ULL, MM_KERNEL_PHYS_BASE,
                               MM_KERNEL_PHYS_LAST, MM_HHDM_SIZE - 1ULL };
    uint64_t virt_probes[] = { MM_HHDM_BASE + 1ULL, MM_HHDM_BASE + 0x1000ULL,
                               MM_HHDM_END - 1ULL, MM_KERNEL_IMAGE_BASE,
                               MM_KERNEL_IMAGE_LAST };
    unsigned i;
    int collisions = 0;

    for (i = 0; i < sizeof(phys_probes) / sizeof(phys_probes[0]); i++) {
        void *h = mm_phys_to_hhdm(phys_probes[i]);
        if (h != NULL && mm_hhdm_to_phys(h) == 0ULL)
            collisions++;
        void *g = mm_image_phys_to_virt(phys_probes[i]);
        if (g != NULL && mm_image_virt_to_phys(g) == 0ULL)
            collisions++;
    }
    check(collisions == 0,
        "no accepted physical input in either relation produces the 0 sentinel");

    collisions = 0;
    for (i = 0; i < sizeof(virt_probes) / sizeof(virt_probes[0]); i++) {
        uint64_t v = virt_probes[i];
        if (mm_virt_in_hhdm(v) && mm_hhdm_to_phys((const void *)(uintptr_t)v) == 0ULL)
            collisions++;
        if (mm_virt_in_image(v) && mm_image_virt_to_phys((const void *)(uintptr_t)v) == 0ULL)
            collisions++;
    }
    check(collisions == 0,
        "no accepted virtual input in either relation produces the 0 sentinel");
}

static void test_relations_are_disjoint(void)
{
    printf("relation disjointness (the conflation bug class):\n");

    void *image_va = mm_image_phys_to_virt(MM_KERNEL_PHYS_BASE);
    void *hhdm_va  = mm_phys_to_hhdm(MM_KERNEL_PHYS_BASE);

    check(image_va != hhdm_va,
        "one physical page has different image and HHDM addresses");
    check(mm_hhdm_to_phys(image_va) == 0ULL,
        "mm_hhdm_to_phys REJECTS a kernel image address");
    check(mm_image_virt_to_phys(hhdm_va) == 0ULL,
        "mm_image_virt_to_phys REJECTS a direct-map address");
    check(!mm_virt_in_hhdm((uint64_t)(uintptr_t)image_va),
        "an image address is not inside the HHDM window");
    check(!mm_virt_in_image((uint64_t)(uintptr_t)hhdm_va),
        "an HHDM address is not inside the image window");
}

/* ---- Canonical reconstruction -------------------------------------------- */

static void test_canonical_reconstruction(void)
{
    printf("canonical reconstruction from page-table indices:\n");

    /* The trap: a naive OR of shifted indices is positive and non-canonical
     * for pml4i >= 256, so a walker comparing against high kernel symbols
     * silently never matches and skips the high half. */
    check(!MM_IS_CANONICAL_4LVL(511ULL << 39),
        "naive index reconstruction for PML4 511 is non-canonical (trap is real)");
    check(MM_IS_CANONICAL_4LVL(mm_canonical_from_indices(511, 0, 0, 0)),
        "mm_canonical_from_indices sign-extends PML4 511 to canonical");

    uint64_t b = MM_KERNEL_VIRT_BASE;
    check(mm_canonical_from_indices((b >> 39) & 0x1ffULL, (b >> 30) & 0x1ffULL,
                                    (b >> 21) & 0x1ffULL, (b >> 12) & 0x1ffULL) == b,
        "kernel image base round-trips through index reconstruction");

    check(mm_canonical_from_indices(0, 0, 0, 1) == 0x1000ULL,
        "lower-half reconstruction is unaffected by sign extension");
    check(MM_IS_CANONICAL_4LVL(mm_canonical_from_indices(255, 511, 511, 511)),
        "last lower-half address reconstructs canonically");
}

/* ---- Layout ------------------------------------------------------------- */

static void test_window_layout(void)
{
    printf("window layout:\n");

    check(MM_USER_END <= MM_HHDM_BASE, "user half ends before the HHDM");
    check(MM_HHDM_END <= MM_MMIO_BASE, "HHDM does not overlap MMIO");
    check(MM_MMIO_END <= MM_PERCPU_BASE, "MMIO does not overlap per-CPU");
    check(MM_PERCPU_END <= MM_KERNEL_VIRT_BASE,
        "per-CPU does not overlap the image window");

    check(MM_IS_CANONICAL_4LVL(MM_HHDM_BASE), "HHDM base is 4-level canonical");
    check(MM_IS_CANONICAL_4LVL(MM_KERNEL_VIRT_BASE),
        "image base is 4-level canonical");
    check(MM_IS_CANONICAL(MM_KERNEL_VIRT_BASE, MM_CANONICAL_SHIFT_5LVL),
        "image base stays canonical under LA57 (never moves)");
    check(!MM_IS_CANONICAL_4LVL(0xff11000000000000ULL),
        "a 5-level-only HHDM base is not 4-level canonical (must be re-based)");

    /* A PS=1 PDE needs a 2 MiB-aligned frame; 1 MiB would set reserved bit 20. */
    check((MM_KERNEL_PHYS_BASE & MM_MASK_2MIB) == 0ULL,
        "kernel LMA is 2 MiB-aligned (PS=1 PDE reserved-bit rule)");
    /* NOTE: this checks the IMAGE base, not the PML4 root. The actual CR3 root
     * is the bootloader's PT_PML4 constant, which this host gate cannot see;
     * binding PT_PML4 to MM_PML4_PHYS_LIMIT is owned by the bring-up section.
     * Labelled precisely so the gate does not overclaim what it verifies. */
    check(MM_KERNEL_PHYS_BASE < MM_PML4_PHYS_LIMIT,
        "kernel image LMA is below 4 GiB (NOT a check of the AP-loaded PML4 root)");
    check(MM_KERNEL_PHYS_BASE >= MM_AP_ENVELOPE_END,
        "kernel LMA does not overlap the AP bring-up envelope");
}

/* HHDM PML4-slot math (section 2): the bootloader installs direct-map leaves
 * per PML4 slot, and the section-9 walker uses mm_hhdm_pml4_slot() to find the
 * right slot. Verify the slot the helper reports equals the PML4 index of the
 * actual HHDM virtual alias, across the 273..400 window. */
static void test_hhdm_pml4_slot(void)
{
    const uint64_t gib512 = 1ULL << 39;
    uint64_t sample[] = { 1ULL, 0x200000ULL, gib512 - 1ULL, gib512,
                          gib512 + 1ULL, MM_HHDM_SIZE - 1ULL };
    unsigned i;

    printf("HHDM PML4-slot math:\n");

    check(MM_HHDM_PML4_SLOT == 273ULL,
        "HHDM base lands in PML4 slot 273");
    check(MM_HHDM_PML4_SLOT_LAST == 400ULL,
        "HHDM 64 TiB window ends at PML4 slot 400");
    check(mm_hhdm_pml4_slot(0ULL) == 273ULL,
        "phys 0 alias sits in slot 273");
    check(mm_hhdm_pml4_slot(gib512) == 274ULL,
        "phys at 512 GiB crosses into slot 274");
    check(mm_hhdm_pml4_slot(MM_HHDM_SIZE - 1ULL) == 400ULL,
        "last aliasable phys sits in slot 400");

    for (i = 0; i < sizeof(sample) / sizeof(sample[0]); i++) {
        void *v = mm_phys_to_hhdm(sample[i]);
        uint64_t va_slot = ((uint64_t)(uintptr_t)v >> 39) & 0x1ffULL;
        check(v != NULL && mm_hhdm_pml4_slot(sample[i]) == va_slot,
            "mm_hhdm_pml4_slot matches the real HHDM alias PML4 index");
    }
}

/* HHDM arena tail reclamation (section 2): verify boot_hhdm_retag_arena_with_fallback()
 * retags only the used prefix RESERVED, leaves the unused tail EfiLoaderData
 * for PMM, falls back to whole-arena on a full 512-entry map without halting,
 * and reports only tail pages actually covered by PMM-freeable map entries. */
static void test_hhdm_arena_tail_reclaim(void)
{
    printf("HHDM arena tail reclamation:\n");

    /* 1. Interior split: left EfiLoaderData + used RESERVED + right EfiLoaderData. */
    {
        struct boot_hhdm_mmap_entry m[8];
        unsigned int count = 1u;
        int fb = -1;
        unsigned long long tail_pg = 999ULL;
        memset(m, 0, sizeof(m));
        m[0].base_addr        = 0x1000000ULL;
        m[0].length           = 0x1000000ULL; /* 16 MiB */
        m[0].type             = 1u;
        m[0].uefi_memory_type = BOOT_HHDM_UEFI_LOADER_DATA;
        m[0].attribute        = 0xFULL;

        int rc = boot_hhdm_retag_arena_with_fallback(
            m, &count, 8u, 0x1200000ULL, 1280ULL, 32ULL, &fb, &tail_pg);
        check(rc == 0, "interior prefix retag succeeds");
        check(fb == 0, "interior prefix retag does not take fallback");
        check(count == 3u, "interior split produces 3 entries");
        check(m[0].base_addr == 0x1000000ULL && m[0].length == 0x200000ULL &&
              m[0].uefi_memory_type == BOOT_HHDM_UEFI_LOADER_DATA && m[0].attribute == 0xFULL,
              "left remnant stays EfiLoaderData with original attributes");
        check(m[1].base_addr == 0x1200000ULL && m[1].length == 32ULL * 0x1000ULL &&
              m[1].type == BOOT_HHDM_MMAP_TYPE_RESERVED &&
              m[1].uefi_memory_type == BOOT_HHDM_UEFI_RESERVED && m[1].attribute == 0xFULL,
              "used prefix is tagged RESERVED with exact 32-page length");
        check(m[2].base_addr == 0x1220000ULL && m[2].length == 0x1000000ULL - 0x220000ULL &&
              m[2].uefi_memory_type == BOOT_HHDM_UEFI_LOADER_DATA && m[2].attribute == 0xFULL,
              "right remnant (including unused arena tail) stays EfiLoaderData");
        check(tail_pg == 1248ULL, "pmm_available counts exact 1248 reclaimed tail pages");
    }

    /* 2. Exact-fit entry at start: splits into used RESERVED + tail EfiLoaderData. */
    {
        struct boot_hhdm_mmap_entry m[8];
        unsigned int count = 1u;
        int fb = -1;
        unsigned long long tail_pg = 0ULL;
        memset(m, 0, sizeof(m));
        m[0].base_addr        = 0x2000000ULL;
        m[0].length           = 1280ULL * 0x1000ULL;
        m[0].type             = 1u;
        m[0].uefi_memory_type = BOOT_HHDM_UEFI_LOADER_DATA;

        int rc = boot_hhdm_retag_arena_with_fallback(
            m, &count, 8u, 0x2000000ULL, 1280ULL, 10ULL, &fb, &tail_pg);
        check(rc == 0 && fb == 0 && count == 2u,
              "exact-fit arena splits into 2 entries (used + tail)");
        check(m[0].base_addr == 0x2000000ULL && m[0].length == 10ULL * 0x1000ULL &&
              m[0].uefi_memory_type == BOOT_HHDM_UEFI_RESERVED,
              "exact-fit used prefix reserved");
        check(m[1].base_addr == 0x200A000ULL && m[1].length == 1270ULL * 0x1000ULL &&
              m[1].uefi_memory_type == BOOT_HHDM_UEFI_LOADER_DATA && tail_pg == 1270ULL,
              "exact-fit unused tail left EfiLoaderData (1270 pages)");
    }

    /* 3. Full usage (used == total): in-place retag, zero tail, no zero-length entry. */
    {
        struct boot_hhdm_mmap_entry m[4];
        unsigned int count = 1u;
        int fb = -1;
        unsigned long long tail_pg = 99ULL;
        memset(m, 0, sizeof(m));
        m[0].base_addr        = 0x3000000ULL;
        m[0].length           = 64ULL * 0x1000ULL;
        m[0].type             = 1u;
        m[0].uefi_memory_type = BOOT_HHDM_UEFI_LOADER_DATA;

        int rc = boot_hhdm_retag_arena_with_fallback(
            m, &count, 4u, 0x3000000ULL, 64ULL, 64ULL, &fb, &tail_pg);
        check(rc == 0 && fb == 0 && count == 1u && tail_pg == 0ULL &&
              m[0].uefi_memory_type == BOOT_HHDM_UEFI_RESERVED,
              "used==total retags in place with 0 tail pages");
    }

    /* 4. Full 512-entry map with an exact-fit arena entry: prefix split needs
     * 513 entries -> falls back to in-place whole-arena reservation without halting. */
    {
        struct boot_hhdm_mmap_entry m[512];
        unsigned int count = 512u;
        unsigned int k;
        int fb = 0;
        unsigned long long tail_pg = 999ULL;
        for (k = 0u; k < 512u; k++) {
            m[k].base_addr        = 0x10000000ULL + (unsigned long long)k * 0x800000ULL;
            m[k].length           = 1280ULL * 0x1000ULL; /* 5 MiB each, disjoint */
            m[k].type             = 1u;
            m[k].uefi_memory_type = (k == 256u) ? BOOT_HHDM_UEFI_LOADER_DATA
                                                : BOOT_HHDM_UEFI_CONVENTIONAL;
            m[k].attribute        = 0x1ULL;
        }
        unsigned long long arena_base = m[256].base_addr;
        int rc = boot_hhdm_retag_arena_with_fallback(
            m, &count, 512u, arena_base, 1280ULL, 25ULL, &fb, &tail_pg);
        check(rc == 0, "full 512-entry map falls back to whole-arena without halting");
        check(fb == 1, "full 512-entry map reports whole-arena fallback=1");
        check(count == 512u, "full 512-entry map preserves entry count");
        check(m[256].base_addr == arena_base && m[256].length == 1280ULL * 0x1000ULL &&
              m[256].type == BOOT_HHDM_MMAP_TYPE_RESERVED &&
              m[256].uefi_memory_type == BOOT_HHDM_UEFI_RESERVED,
              "fallback reserves every live frame of the exact-fit arena entry");
        check(tail_pg == 0ULL, "fallback reports 0 pages released to PMM");
        check(m[255].uefi_memory_type == BOOT_HHDM_UEFI_CONVENTIONAL &&
              m[257].uefi_memory_type == BOOT_HHDM_UEFI_CONVENTIONAL,
              "adjacent entries untouched on fallback");
    }

    /* 5. Full 512-entry map with strictly interior arena: unrecoverable overflow
     * fails closed (-1) and leaves the map completely unchanged. */
    {
        struct boot_hhdm_mmap_entry m[512];
        struct boot_hhdm_mmap_entry snap[512];
        unsigned int count = 512u;
        unsigned int k;
        int fb = 0;
        unsigned long long tail_pg = 0ULL;
        for (k = 0u; k < 512u; k++) {
            m[k].base_addr        = 0x10000000ULL + (unsigned long long)k * 0x1000000ULL;
            m[k].length           = 0x1000000ULL;
            m[k].type             = 1u;
            m[k].uefi_memory_type = BOOT_HHDM_UEFI_LOADER_DATA;
            m[k].attribute        = 0x1ULL;
        }
        memcpy(snap, m, sizeof(m));
        int rc = boot_hhdm_retag_arena_with_fallback(
            m, &count, 512u, m[100].base_addr + 0x100000ULL, 64ULL, 16ULL, &fb, &tail_pg);
        check(rc == -1 && count == 512u && memcmp(m, snap, sizeof(m)) == 0,
              "unrecoverable capacity overflow fails closed with map unchanged");
    }

    /* 6. Truncated map omitting the arena: succeeds and reports 0 PMM-available pages. */
    {
        struct boot_hhdm_mmap_entry m[4];
        unsigned int count = 1u;
        int fb = -1;
        unsigned long long tail_pg = 777ULL;
        memset(m, 0, sizeof(m));
        m[0].base_addr        = 0x100000ULL;
        m[0].length           = 0x400000ULL;
        m[0].type             = 1u;
        m[0].uefi_memory_type = BOOT_HHDM_UEFI_CONVENTIONAL;

        int rc = boot_hhdm_retag_arena_with_fallback(
            m, &count, 4u, 0x20000000ULL, 1280ULL, 20ULL, &fb, &tail_pg);
        check(rc == 0 && fb == 0 && count == 1u && tail_pg == 0ULL,
              "truncated map omitting arena reports 0 PMM-available tail pages");
    }

    /* 7. Multi-entry span: arena straddles two adjacent EfiLoaderData entries. */
    {
        struct boot_hhdm_mmap_entry m[8];
        unsigned int count = 2u;
        int fb = -1;
        unsigned long long tail_pg = 0ULL;
        memset(m, 0, sizeof(m));
        m[0].base_addr        = 0x4000000ULL;
        m[0].length           = 16ULL * 0x1000ULL;
        m[0].type             = 1u;
        m[0].uefi_memory_type = BOOT_HHDM_UEFI_LOADER_DATA;
        m[1].base_addr        = 0x4010000ULL;
        m[1].length           = 48ULL * 0x1000ULL;
        m[1].type             = 1u;
        m[1].uefi_memory_type = BOOT_HHDM_UEFI_LOADER_DATA;

        int rc = boot_hhdm_retag_arena_with_fallback(
            m, &count, 8u, 0x4000000ULL, 64ULL, 20ULL, &fb, &tail_pg);
        check(rc == 0 && fb == 0 && count == 3u && tail_pg == 44ULL,
              "multi-entry arena span retags 16+4 pages and leaves 44 tail pages");
        check(m[0].uefi_memory_type == BOOT_HHDM_UEFI_RESERVED && m[0].length == 16ULL * 0x1000ULL &&
              m[1].uefi_memory_type == BOOT_HHDM_UEFI_RESERVED && m[1].length == 4ULL * 0x1000ULL &&
              m[2].uefi_memory_type == BOOT_HHDM_UEFI_LOADER_DATA && m[2].length == 44ULL * 0x1000ULL,
              "multi-entry span boundaries and types are exact");
    }

    /* 8. Invalid bounds (used > total) refused; used==0 is a clean no-op. */
    {
        struct boot_hhdm_mmap_entry m[4];
        unsigned int count = 1u;
        int fb = 0;
        unsigned long long tail_pg = 0ULL;
        memset(m, 0, sizeof(m));
        m[0].base_addr        = 0x5000000ULL;
        m[0].length           = 64ULL * 0x1000ULL;
        m[0].type             = 1u;
        m[0].uefi_memory_type = BOOT_HHDM_UEFI_LOADER_DATA;

        check(boot_hhdm_retag_arena_with_fallback(
                  m, &count, 4u, 0x5000000ULL, 64ULL, 65ULL, &fb, &tail_pg) == -1,
              "used_pages > total_pages is rejected");
        check(boot_hhdm_retag_arena_with_fallback(
                  m, &count, 4u, 0x5000000ULL, 0ULL, 1ULL, &fb, &tail_pg) == -1 &&
              count == 1u && m[0].uefi_memory_type == BOOT_HHDM_UEFI_LOADER_DATA,
              "total_pages == 0 with used_pages > 0 is rejected without mutation");
        check(boot_hhdm_retag_arena_with_fallback(
                  m, &count, 4u, 0x5000000ULL, 64ULL, 0ULL, &fb, &tail_pg) == 0 &&
              count == 1u && m[0].uefi_memory_type == BOOT_HHDM_UEFI_LOADER_DATA &&
              fb == 0 && tail_pg == 64ULL,
              "used_pages == 0 leaves map untouched and reports full 64-page freeable tail");
    }

    /* 9. Middle-entry split shifts two distinct trailing descriptors intact. */
    {
        struct boot_hhdm_mmap_entry m[8];
        unsigned int count = 4u;
        int fb = -1;
        unsigned long long tail_pg = 0ULL;
        memset(m, 0, sizeof(m));
        m[0].base_addr        = 0x100000ULL;
        m[0].length           = 0x100000ULL;
        m[0].type             = 1u;
        m[0].uefi_memory_type = BOOT_HHDM_UEFI_CONVENTIONAL;
        m[0].attribute        = 0x0FULL;
        m[1].base_addr        = 0x1000000ULL;
        m[1].length           = 128ULL * 0x1000ULL;
        m[1].type             = 1u;
        m[1].uefi_memory_type = BOOT_HHDM_UEFI_LOADER_DATA;
        m[1].attribute        = 0x1FULL;
        m[2].base_addr        = 0x2000000ULL;
        m[2].length           = 0x20000ULL;
        m[2].type             = 2u;
        m[2].uefi_memory_type = 6u; /* EfiRuntimeServicesData */
        m[2].attribute        = 0x800000000000000FULL;
        m[3].base_addr        = 0x3000000ULL;
        m[3].length           = 0x10000ULL;
        m[3].type             = 3u;
        m[3].uefi_memory_type = 9u; /* EfiACPIReclaimMemory */
        m[3].attribute        = 0x0FULL;

        /* Interior split inside m[1]: arena at 0x1010000 (64 pages), 10 used -> +2 entries. */
        int rc = boot_hhdm_retag_arena_with_fallback(
            m, &count, 8u, 0x1010000ULL, 64ULL, 10ULL, &fb, &tail_pg);
        check(rc == 0 && fb == 0 && count == 6u && tail_pg == 54ULL,
              "middle-entry interior split succeeds with 6 entries and 54 tail pages");
        check(m[0].base_addr == 0x100000ULL && m[0].length == 0x100000ULL &&
              m[0].uefi_memory_type == BOOT_HHDM_UEFI_CONVENTIONAL,
              "preceding descriptor untouched across middle split");
        check(m[1].base_addr == 0x1000000ULL && m[1].length == 16ULL * 0x1000ULL &&
              m[1].uefi_memory_type == BOOT_HHDM_UEFI_LOADER_DATA &&
              m[2].base_addr == 0x1010000ULL && m[2].length == 10ULL * 0x1000ULL &&
              m[2].uefi_memory_type == BOOT_HHDM_UEFI_RESERVED &&
              m[3].base_addr == 0x101A000ULL && m[3].length == 102ULL * 0x1000ULL &&
              m[3].uefi_memory_type == BOOT_HHDM_UEFI_LOADER_DATA,
              "middle entry split into left/used/right with exact bounds");
        check(m[4].base_addr == 0x2000000ULL && m[4].length == 0x20000ULL &&
              m[4].uefi_memory_type == 6u && m[4].attribute == 0x800000000000000FULL &&
              m[5].base_addr == 0x3000000ULL && m[5].length == 0x10000ULL &&
              m[5].uefi_memory_type == 9u && m[5].attribute == 0x0FULL,
              "both trailing descriptors shifted intact without drop or duplication");
    }

    /* 10. Tight-capacity multi-entry overflow: first overlapping entry fits in place,
     *     later entry's split overflows cap -> fails closed with full map byte-identical. */
    {
        struct boot_hhdm_mmap_entry m[4];
        struct boot_hhdm_mmap_entry snap[4];
        unsigned int count = 3u;
        int fb = -1;
        unsigned long long tail_pg = 99ULL;
        memset(m, 0, sizeof(m));
        /* m[0]: covered completely by used prefix (delta = 0). */
        m[0].base_addr        = 0x6000000ULL;
        m[0].length           = 16ULL * 0x1000ULL;
        m[0].type             = 1u;
        m[0].uefi_memory_type = BOOT_HHDM_UEFI_LOADER_DATA;
        /* m[1]: partially covered by used prefix AND by whole arena (delta = +1 for both). */
        m[1].base_addr        = 0x6010000ULL;
        m[1].length           = 64ULL * 0x1000ULL;
        m[1].type             = 1u;
        m[1].uefi_memory_type = BOOT_HHDM_UEFI_LOADER_DATA;
        /* m[2]: trailing descriptor filling cap=3 so any +1 split overflows. */
        m[2].base_addr        = 0x7000000ULL;
        m[2].length           = 0x10000ULL;
        m[2].type             = 2u;
        m[2].uefi_memory_type = BOOT_HHDM_UEFI_RESERVED;
        memcpy(snap, m, sizeof(m));

        /* Arena covers 0x6000000..0x6030000 (48 pages), used=20 pages ->
         * m[0] fits in place (delta 0), m[1] needs +1 -> overflows cap=3 on both prefix and fallback. */
        int rc = boot_hhdm_retag_arena_with_fallback(
            m, &count, 3u, 0x6000000ULL, 48ULL, 20ULL, &fb, &tail_pg);
        check(rc == -1 && count == 3u && fb == 0 && tail_pg == 0ULL &&
              memcmp(m, snap, sizeof(m)) == 0,
              "late multi-entry capacity overflow fails closed with map byte-identical");
    }

    /* 11. Partial-coverage tail accounting: freeable runs separated by a reserved
     *     descriptor and an absent/unrepresented gap, including across 0x7FFE0000. */
    {
        struct boot_hhdm_mmap_entry m[8];
        unsigned int count = 4u;
        int fb = -1;
        unsigned long long tail_pg = 0ULL;
        memset(m, 0, sizeof(m));
        /* Arena [0x7FFD0000, 0x7FFF0000) = 32 pages; used = 4 pages [0x7FFD0000, 0x7FFD4000).
         * Tail is 28 pages [0x7FFD4000, 0x7FFF0000):
         *  - [0x7FFD0000, 0x7FFDC000): EfiLoaderData (12 pages -> 4 used + 8 freeable tail)
         *  - [0x7FFDC000, 0x7FFE0000): EfiReservedMemoryType (4 pages -> 0 freeable)
         *  - [0x7FFE0000, 0x7FFE4000): absent gap (4 pages -> 0 freeable)
         *  - [0x7FFE4000, 0x7FFE9000): EfiConventionalMemory (5 pages -> 5 freeable)
         *  - [0x7FFE9000, 0x7FFF0000): absent gap (7 pages -> 0 freeable)
         * Expected map_freeable tail = 8 + 5 = 13 pages (never 28). */
        m[0].base_addr        = 0x7FFD0000ULL;
        m[0].length           = 12ULL * 0x1000ULL;
        m[0].type             = 1u;
        m[0].uefi_memory_type = BOOT_HHDM_UEFI_LOADER_DATA;
        m[1].base_addr        = 0x7FFDC000ULL;
        m[1].length           = 4ULL * 0x1000ULL;
        m[1].type             = 2u;
        m[1].uefi_memory_type = BOOT_HHDM_UEFI_RESERVED;
        m[2].base_addr        = 0x7FFE4000ULL;
        m[2].length           = 5ULL * 0x1000ULL;
        m[2].type             = 1u;
        m[2].uefi_memory_type = BOOT_HHDM_UEFI_CONVENTIONAL;
        m[3].base_addr        = 0x80000000ULL;
        m[3].length           = 0x10000ULL;
        m[3].type             = 1u;
        m[3].uefi_memory_type = BOOT_HHDM_UEFI_CONVENTIONAL;

        int rc = boot_hhdm_retag_arena_with_fallback(
            m, &count, 8u, 0x7FFD0000ULL, 32ULL, 4ULL, &fb, &tail_pg);
        check(rc == 0 && fb == 0 && tail_pg == 13ULL,
              "partial-coverage tail sums only freeable runs across reserved and absent gaps");
    }

    /* 12. Non-verbose caller (NULL tail-count pointer) succeeds on both prefix
     *     split and full-512-entry whole-arena fallback while preserving fallback flag. */
    {
        struct boot_hhdm_mmap_entry m[4];
        unsigned int count = 1u;
        int fb = -1;
        memset(m, 0, sizeof(m));
        m[0].base_addr        = 0x8000000ULL;
        m[0].length           = 64ULL * 0x1000ULL;
        m[0].type             = 1u;
        m[0].uefi_memory_type = BOOT_HHDM_UEFI_LOADER_DATA;

        int rc = boot_hhdm_retag_arena_with_fallback(
            m, &count, 4u, 0x8000000ULL, 64ULL, 12ULL, &fb, NULL);
        check(rc == 0 && fb == 0 && count == 2u &&
              m[0].uefi_memory_type == BOOT_HHDM_UEFI_RESERVED &&
              m[0].length == 12ULL * 0x1000ULL &&
              m[1].uefi_memory_type == BOOT_HHDM_UEFI_LOADER_DATA &&
              m[1].length == 52ULL * 0x1000ULL,
              "NULL tail-count pointer succeeds on prefix split with exact entries");
    }
    {
        struct boot_hhdm_mmap_entry m[512];
        unsigned int count = 512u;
        int fb = -1;
        memset(m, 0, sizeof(m));
        for (unsigned int i = 0u; i < 512u; i++) {
            m[i].base_addr        = 0x1000000ULL + (unsigned long long)i * 0x1000000ULL;
            m[i].length           = (i == 256u) ? (1280ULL * 0x1000ULL) : 0x100000ULL;
            m[i].type             = 1u;
            m[i].uefi_memory_type = (i == 256u)
                ? BOOT_HHDM_UEFI_LOADER_DATA : BOOT_HHDM_UEFI_CONVENTIONAL;
        }
        int rc = boot_hhdm_retag_arena_with_fallback(
            m, &count, 512u, m[256].base_addr, 1280ULL, 24ULL, &fb, NULL);
        check(rc == 0 && fb == 1 && count == 512u &&
              m[256].uefi_memory_type == BOOT_HHDM_UEFI_RESERVED &&
              m[256].length == 1280ULL * 0x1000ULL,
              "NULL tail-count pointer succeeds on 512-entry whole-arena fallback");
    }
}

int main(void)
{
    printf("memmap layout gate (host)\n\n");

    test_image_window_bounds();
    test_image_relation();
    test_hhdm_relation();
    test_hhdm_pml4_slot();
    test_hhdm_arena_tail_reclaim();
    test_zero_sentinel_is_unambiguous();
    test_relations_are_disjoint();
    test_canonical_reconstruction();
    test_window_layout();

    if (g_fails) {
        printf("\nFAIL: %d memmap layout check(s) failed\n", g_fails);
        return 1;
    }
    printf("\nPASS: memmap layout gate -- all checks passed\n");
    return 0;
}
