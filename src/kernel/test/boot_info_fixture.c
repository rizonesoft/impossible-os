/* boot_info_fixture.c -- the shared unit-test boot_info (see the header).
 *
 * The fixture lives in whole PMM frames reached through the direct map, taken
 * on first use and kept for the rest of the boot, not in .bss: struct
 * boot_info is about 28 KiB, and the kernel image must end below USER_BASE
 * (the higher-half relocation roadmap's sixth tactical reclamation pass). */
#include "kernel/test/boot_info_fixture.h"
#include "kernel/klog.h"
#include "libc/string.h"
#include "kernel/mm/pmm.h"

/* Published once with a compare-exchange: the runner calls this from one
 * thread, but a second CPU reaching it must never see a half-made pointer.
 * A losing racer returns its frames. */
static struct boot_info *s_fixture;

struct boot_info *test_boot_info_fixture(void)
{
    struct boot_info *bi = __atomic_load_n(&s_fixture, __ATOMIC_ACQUIRE);
    if (bi)
        return bi;

    uintptr_t phys = 0;
    uint64_t pages = 0;
    /* Frame-aligned, so at least the 64 bytes every former private copy asked for. */
    struct boot_info *fresh = pmm_alloc_pages_hhdm(sizeof(struct boot_info), &phys, &pages);
    if (!fresh) {
        klog(LOG_ERROR, "TEST", "boot_info fixture: no %u bytes of frames; the suite using it will fault",
             (uint64_t)sizeof(struct boot_info));
        return NULL;
    }
    /* The frames are not zeroed; every suite was written against the zeroed
     * .bss copy this replaces. */
    memset(fresh, 0, sizeof(*fresh));
    struct boot_info *expected = NULL;
    if (!__atomic_compare_exchange_n(&s_fixture, &expected, fresh, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        pmm_free_contiguous(phys, pages);
        return expected;
    }
    return fresh;
}
