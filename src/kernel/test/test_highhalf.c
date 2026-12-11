/* test_highhalf.c -- the kernel linked and running in the top 2 GiB
 * (the higher-half relocation, the linker VMA/LMA split and the higher-half jump).
 *
 * Covers what the jump made true and nothing earlier checked:
 *   - the image extent: linked at MM_KERNEL_VIRT_BASE + its load address,
 *     loaded at MM_KERNEL_PHYS_BASE, with kimage_phys_* agreeing;
 *   - mm_virt_to_dma(): image, direct-map and identity pointers each reach
 *     their frame, and anything else (or a span crossing relations) is refused;
 *   - the image's own permissions at its high VA (.data RW+NX, .text RX) and
 *     no low alias of any image frame in the running root or a new user root;
 *   - the BSP boot stack runs at its direct-map alias, behind a guard that is
 *     not present at that alias nor at the frame's identity address;
 *   - vmm_install_stack_guard() refuses, with nothing changed, a VA that does
 *     not map the named frame writable;
 *   - device proof (each SKIPs unless its device is attached; scripts/
 *     test-dma-proof.sh attaches them): virtio-blk GET_ID, reads into an
 *     image buffer and a direct-map stack buffer equal a heap read, a flush
 *     issued from the direct-map stack, a discard on the proof disk only; a
 *     USB mass-storage read into the same three buffers. (The tablet starts
 *     after the suite, so the harness proves it from the boot log.)
 * Page tables are read through mm_phys_to_hhdm() with a local walker, which
 * answers for huge leaves too, so "not present" means no leaf at any level.
 */
#include "kernel/test/test.h"
#include "kernel/test/klog_suppress.h"
#include "kernel/mm/memmap.h"
#include "kernel/mm/memmap_boot.h"
#include "kernel/mm/kimage.h"
#include "kernel/mm/vmm.h"
#include "kernel/mm/user_range.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/boot_stack.h"
#include "kernel/boot_info.h"
#include "kernel/nt/kusd.h"
#include "kernel/uefi_runtime.h"
#include "kernel/sched/task.h"
#include "kernel/rtl/unwind.h"
#include "kernel/panic.h"
#include "kernel/idt.h"
#include "kernel/mm/kstack.h"
#include "kernel/drivers/serial.h"   /* PANIC_CTX_NORMAL */
#include "kernel/cpuid.h"
#include "kernel/cpu_security.h"
#include "kernel/nt/zw.h"
#include "kernel/drivers/virtio_blk.h"
#include "kernel/drivers/virtio/blk.h"
#include "kernel/drivers/virtio/blk_internal.h"
#include "kernel/drivers/xhci.h"
#include "kernel/drivers/xhci_dev.h"
#include "kernel/drivers/usb_msc.h"
#include "libc/string.h"

extern char __text_start[];
extern char __rodata_start[];

/* Initialised, so it lands in .data rather than .bss. */
static volatile uint64_t s_hh_data_word = 0x4849474848414c46ULL;
static uint8_t s_hh_bss_buf[64];

static uint64_t hh_read_cr3(void)
{
    uint64_t v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v & PTE_ADDR_MASK;
}

/* The leaf entry mapping `va` under the root at physical `root`, or 0 when
 * there is none at any level. A 1 GiB or 2 MiB leaf is returned as is. */
static uint64_t hh_leaf(uint64_t root, uint64_t va)
{
    static const unsigned shifts[4] = { 39u, 30u, 21u, 12u };
    uint64_t table = root;
    uint64_t e = 0;

    for (unsigned lvl = 0; lvl < 4u; lvl++) {
        const uint64_t *t = (const uint64_t *)mm_phys_to_hhdm(table);

        if (!t)
            return 0;
        e = t[(va >> shifts[lvl]) & 0x1FFu];
        if (!(e & VMM_FLAG_PRESENT))
            return 0;
        if ((lvl == 1u || lvl == 2u) && (e & VMM_FLAG_HUGE))
            return e;
        table = e & PTE_ADDR_MASK;
    }
    return e;
}

static void test_hh_image_extent(void)
{
    uint64_t lo = kimage_phys_start(), hi = kimage_phys_end();

    TEST_ASSERT_EQ(lo, (uint64_t)MM_KERNEL_PHYS_BASE, "the image is loaded at MM_KERNEL_PHYS_BASE");
    TEST_ASSERT(hi > lo, "the image has a non-empty physical extent");
    TEST_ASSERT_EQ((uint64_t)(uintptr_t)__kernel_start, (uint64_t)MM_KERNEL_VIRT_BASE + lo,
                   "the image is linked at MM_KERNEL_VIRT_BASE + its load address");
    TEST_ASSERT(mm_virt_in_image((uint64_t)(uintptr_t)&test_hh_image_extent),
                "this code runs from the image window");
    TEST_ASSERT(hi - 1u - lo < 0x80000000ULL, "the image fits the 2 GiB kernel window");
}

/* Canonical: bits 63..47 all equal (4-level paging). */
static int hh_canonical(uint64_t v)
{
    uint64_t top = v >> 47;

    return top == 0 || top == 0x1FFFFULL;
}

/* The plan's address-space cases: both kernel bases are canonical upper-half
 * addresses, the image runs above MM_KERNEL_VIRT_BASE, and a frame round-trips
 * through the direct map. */
static void test_hh_address_space(void)
{
    uintptr_t f = pmm_alloc_frame();
    void *v;

    TEST_ASSERT(hh_canonical(MM_KERNEL_VIRT_BASE) && (MM_KERNEL_VIRT_BASE >> 63) != 0,
                "MM_KERNEL_VIRT_BASE is a canonical upper-half address");
    TEST_ASSERT(hh_canonical(MM_HHDM_BASE) && (MM_HHDM_BASE >> 63) != 0,
                "MM_HHDM_BASE is a canonical upper-half address");
    TEST_ASSERT((uint64_t)(uintptr_t)&test_hh_address_space >= MM_KERNEL_VIRT_BASE,
                "kernel code runs at or above MM_KERNEL_VIRT_BASE");
    v = kmalloc(64);
    TEST_ASSERT(v && mm_virt_in_hhdm((uint64_t)(uintptr_t)v), "the heap is in the direct map");
    kfree(v);
    if (!f) {
        TEST_SKIP("no frame for the direct-map round trip");
        return;
    }
    v = mm_phys_to_hhdm(f);
    TEST_ASSERT(v != (void *)0, "a frame has a direct-map alias");
    TEST_ASSERT_EQ(mm_hhdm_to_phys(v), (uint64_t)f, "frame -> direct map -> frame round-trips");
    pmm_free_frame(f);
}

static void test_hh_dma_translator(void)
{
    uintptr_t f = pmm_alloc_frame();
    uint64_t local = 0;

    /* Image: a .data word and a .bss buffer reach their frames. */
    TEST_ASSERT_EQ(mm_virt_to_dma((const void *)&s_hh_data_word),
                   mm_image_virt_to_phys((const void *)&s_hh_data_word), "image .data -> its frame");
    TEST_ASSERT(mm_virt_to_dma(s_hh_bss_buf) >= kimage_phys_start() &&
                mm_virt_to_dma(s_hh_bss_buf) < kimage_phys_end(), "image .bss -> inside the image frames");
    TEST_ASSERT_EQ(mm_virt_to_dma_span(s_hh_bss_buf, sizeof s_hh_bss_buf),
                   mm_virt_to_dma(s_hh_bss_buf), "an image span translates by its base");

    /* The boot stack (and any direct-map pointer): this local, when the suite
     * runs on the direct-map stack alias. */
    if (mm_virt_in_hhdm((uint64_t)(uintptr_t)&local))
        TEST_ASSERT_EQ(mm_virt_to_dma(&local), mm_hhdm_to_phys(&local), "direct-map stack local -> its frame");

    if (!f) {
        TEST_SKIP("no frame for the direct-map and identity cases");
        return;
    }
    TEST_ASSERT_EQ(mm_virt_to_dma((const void *)(f + MM_HHDM_BASE)), (uint64_t)f, "direct-map VA -> its frame");
    TEST_ASSERT_EQ(mm_virt_to_dma_span((const void *)(f + MM_HHDM_BASE), 4096u), (uint64_t)f, "a whole frame");
    TEST_ASSERT_EQ(mm_virt_to_dma((const void *)f), MM_DMA_INVALID, "a bare physical address is not a kernel pointer");
    pmm_free_frame(f);

    /* Refusals. */
    TEST_ASSERT_EQ(mm_virt_to_dma((const void *)0), MM_DMA_INVALID, "NULL has no bus address");
    TEST_ASSERT_EQ(mm_virt_to_dma_span((const void *)(__kernel_end - 8), 16u), MM_DMA_INVALID,
                   "a span running off the end of the image is refused");
    TEST_ASSERT_EQ(mm_virt_to_dma_span(s_hh_bss_buf, 0u), MM_DMA_INVALID, "an empty span is refused");

    /* Inside a window by number but not mapped: the translator reads the live
     * tables, so a removed mapping is refused, not translated arithmetically.
     * The image's low identity alias is removed once the kernel runs high. */
    {
        uint64_t img = kimage_phys_start();

        if (vmm_get_physical((uintptr_t)img) == 0u)
            TEST_ASSERT_EQ(mm_virt_to_dma((const void *)(uintptr_t)img), MM_DMA_INVALID,
                           "the removed identity alias of the image has no bus address");
        else
            TEST_ASSERT(0, "the image's identity alias is still mapped");
    }
    /* A device may read the image's text but never write it: a store the CPU
     * would fault on is refused for the device too. */
    TEST_ASSERT(mm_virt_to_dma_span(__text_start, 64u) != MM_DMA_INVALID, "a device may read kernel text");
    TEST_ASSERT_EQ(mm_virt_to_dma_span_w(__text_start, 64u), MM_DMA_INVALID, "a device may not write kernel text");
    TEST_ASSERT(mm_virt_to_dma_span_w(s_hh_bss_buf, sizeof s_hh_bss_buf) != MM_DMA_INVALID,
                "a device may write a .bss buffer");
    /* A queue offered kernel text with F_WRITE refuses before it takes a
     * descriptor: the free list and count are as they were. */
    {
        struct virtq_desc d[1];
        struct virtqueue vq;

        memset(&vq, 0, sizeof(vq));
        memset(d, 0, sizeof(d));
        vq.size = 1;
        vq.num_free = 1;
        vq.desc = d;
        TEST_KLOG_EXPECT("virtio", "has no bus address");
        TEST_ASSERT_EQ(virtq_add_buf(&vq, __text_start, 16u, VIRTQ_DESC_F_WRITE), -1,
                       "a device write into kernel text is refused");
        TEST_ASSERT_EQ(vq.num_free, 1, "the free count is unchanged");
        TEST_ASSERT_EQ(vq.free_head, 0, "the free list is unchanged");
        TEST_ASSERT_EQ(d[0].addr, 0, "no descriptor was written");
    }
    /* The data direction of every request type is the one its descriptor
     * says (GET_ID and GET_LIFETIME fill the buffer, a FUA write reads it). */
    TEST_ASSERT_EQ(virtio_blk_data_dev_writes(VIRTIO_BLK_T_IN), 1, "a read fills the buffer");
    TEST_ASSERT_EQ(virtio_blk_data_dev_writes(VIRTIO_BLK_T_GET_ID), 1, "GET_ID fills the buffer");
    TEST_ASSERT_EQ(virtio_blk_data_dev_writes(VIRTIO_BLK_T_GET_LIFETIME), 1, "GET_LIFETIME fills it");
    TEST_ASSERT_EQ(virtio_blk_data_dev_writes(VIRTIO_BLK_T_OUT), 0, "a write reads the buffer");
    TEST_ASSERT_EQ(virtio_blk_data_dev_writes(VIRTIO_BLK_T_OUT | VIRTIO_BLK_T_FUA_FLAG), 0,
                   "a FUA write reads the buffer");
    TEST_ASSERT_EQ(virtio_blk_data_dev_writes(VIRTIO_BLK_T_ZONE_APPEND), 0, "a zone append reads it");
    /* The panic-time walk refuses at once when the page-table lock is taken,
     * so a crash dump cannot spin on a lock its own CPU holds. */
    TEST_ASSERT_EQ(vmm_test_dma_span_lock_held((uintptr_t)s_hh_bss_buf, 16u), MM_DMA_INVALID,
                   "the panic walk refuses a held page-table lock");
    /* The boot stack's guard page sits inside the direct map and is unmapped. */
    {
        const struct boot_stack_info *ks = boot_stack_get();

        if (boot_stack_guarded() && ks != (const struct boot_stack_info *)0 && ks->valid &&
            mm_virt_in_hhdm(ks->va)) {
            TEST_ASSERT_EQ(mm_virt_to_dma((const void *)(uintptr_t)ks->va), MM_DMA_INVALID,
                           "the boot stack's direct-map guard page has no bus address");
            TEST_ASSERT_EQ(mm_virt_to_dma_span((const void *)(uintptr_t)(ks->va + ks->guard_size - 8u), 16u),
                           MM_DMA_INVALID, "a span reaching down into the guard page is refused");
        } else {
            TEST_SKIP("the boot stack has no direct-map guard page here");
        }
    }
}

static void test_hh_image_permissions(void)
{
    uint64_t root = hh_read_cr3();
    uint64_t text = hh_leaf(root, (uint64_t)(uintptr_t)__text_start);
    uint64_t ro = hh_leaf(root, (uint64_t)(uintptr_t)__rodata_start);
    uint64_t data = hh_leaf(root, (uint64_t)(uintptr_t)&s_hh_data_word);

    TEST_ASSERT(text != 0 && (text & VMM_FLAG_WRITABLE) == 0 && (text & VMM_FLAG_NX) == 0,
                ".text is RX at its high VA");
    TEST_ASSERT(ro != 0 && (ro & VMM_FLAG_WRITABLE) == 0, ".rodata is read-only at its high VA");
    TEST_ASSERT(data != 0 && (data & VMM_FLAG_WRITABLE) != 0, ".data is writable at its high VA");
    if (cpu_has(CPU_FEATURE_NX)) {
        TEST_ASSERT((ro & VMM_FLAG_NX) != 0, ".rodata is NX");
        TEST_ASSERT((data & VMM_FLAG_NX) != 0, ".data is NX");
    }
    TEST_ASSERT_EQ(text & PTE_ADDR_MASK, mm_image_virt_to_phys(__text_start),
                   ".text maps its own frame");
}

/* No identity leaf over any image frame: a low alias would let a stray
 * physical-address dereference write the kernel's own code or data. */
static void hh_assert_no_low_alias(uint64_t root, const char *what)
{
    uint64_t lo = kimage_phys_start(), hi = kimage_phys_end();
    uint32_t mapped = 0;

    for (uint64_t pa = lo & ~0xFFFULL; pa < hi; pa += 4096u)
        if (hh_leaf(root, pa))
            mapped++;
    TEST_ASSERT_EQ(mapped, 0u, what);
}

static void test_hh_no_low_alias(void)
{
    uintptr_t user_root;

    hh_assert_no_low_alias(hh_read_cr3(), "no image frame has an identity alias in the running root");
    user_root = vmm_create_user_pml4();
    if (!user_root) {
        TEST_SKIP("no memory for a user root");
        return;
    }
    hh_assert_no_low_alias(user_root, "no image frame has an identity alias in a new user root");
    TEST_ASSERT(hh_leaf(user_root, (uint64_t)(uintptr_t)__text_start) != 0,
                "a user root still maps the kernel at its high VA");
    vmm_destroy_user_pml4(user_root);
}

static void test_hh_boot_stack_runs_high(void)
{
    const struct boot_stack_info *si = boot_stack_get();
    uint64_t root = hh_read_cr3();

    if (!si || !si->valid) {
        TEST_SKIP("no validated boot stack on this boot");
        return;
    }
    TEST_ASSERT_EQ(si->va, si->base + MM_HHDM_BASE, "the boot stack runs at its direct-map alias");
    TEST_ASSERT((hh_leaf(root, si->va + si->guard_size) & VMM_FLAG_WRITABLE) != 0,
                "the first usable stack page is writable at its running address");
    if (!boot_stack_guarded()) {
        TEST_SKIP("the boot stack guard was not installed on this boot");
        return;
    }
    TEST_ASSERT_EQ(hh_leaf(root, si->va), 0ULL, "the guard is not present at the running address");
    TEST_ASSERT_EQ(hh_leaf(root, si->base), 0ULL, "and its frame has no identity alias");
}

/* A leaf of the user image window in the kernel root: absent, or the frame at
 * that address, for the kernel alone. */
static int hh_window_leaf_ok(uint64_t va, uint64_t leaf)
{
    uint64_t at = (leaf & VMM_FLAG_HUGE) ? va & ~0x1FFFFFULL : va;

    return !(leaf & VMM_FLAG_PRESENT) || (!(leaf & VMM_FLAG_USER) && (leaf & PTE_ADDR_MASK) == at);
}

/* Nothing is mapped in the low 4 GiB of the kernel root outside the 2 MiB
 * window user images load at: no process's page, and no physical address used
 * as a pointer. */
static void test_hh_identity_map_gone(void)
{
    const uint64_t *pml4 = (const uint64_t *)mm_phys_to_hhdm(vmm_get_kernel_cr3());
    const uint64_t *pdpt = (const uint64_t *)mm_phys_to_hhdm(pml4[0] & PTE_ADDR_MASK);
    uint64_t huge = 0, stray = 0, first = 0, window = 0;

    TEST_ASSERT_EQ(vmm_identity_live(), 0, "the identity map is retired");
    for (uint32_t g = 0; g < 4u; g++) {
        if (!(pdpt[g] & VMM_FLAG_PRESENT))
            continue;
        if (pdpt[g] & VMM_FLAG_HUGE) {
            huge++;
            continue;
        }
        const uint64_t *pd = (const uint64_t *)mm_phys_to_hhdm(pdpt[g] & PTE_ADDR_MASK);
        for (uint32_t d = 0; d < 512u; d++) {
            uint64_t va = ((uint64_t)g << 30) | ((uint64_t)d << 21);

            if (!(pd[d] & VMM_FLAG_PRESENT))
                continue;
            if (va == USER_ELF_BASE) {
                for (uint32_t p = 0; p < 512u; p++)
                    window += !hh_window_leaf_ok(va + ((uint64_t)p << 12),
                                                 hh_leaf(vmm_get_kernel_cr3(), va + ((uint64_t)p << 12)));
                continue;
            }
            if (pd[d] & VMM_FLAG_HUGE) {
                huge++;
                continue;
            }
            const uint64_t *pt = (const uint64_t *)mm_phys_to_hhdm(pd[d] & PTE_ADDR_MASK);
            for (uint32_t p = 0; p < 512u; p++) {
                uint64_t at = va + ((uint64_t)p << 12);

                if (pt[p] & VMM_FLAG_PRESENT) {
                    if (!stray)
                        first = at;
                    stray++;
                }
            }
        }
    }
    TEST_ASSERT_EQ(huge, 0ULL, "no huge page is left in the low 4 GiB");
    TEST_ASSERT_EQ(stray, 0ULL, "no page is left outside the image window");
    TEST_ASSERT_EQ(first, 0ULL, "and here is the first that is not");
    TEST_ASSERT_EQ(window, 0ULL, "the image window is kernel-only, at its own frames");
    {
        const uint64_t user = VMM_FLAG_PRESENT | VMM_FLAG_USER;

        TEST_ASSERT_EQ(hh_window_leaf_ok(USER_ELF_BASE, VMM_FLAG_PRESENT | USER_ELF_BASE), 1,
                       "the window check accepts its frame");
        TEST_ASSERT_EQ(hh_window_leaf_ok(USER_ELF_BASE, user | USER_ELF_BASE), 0, "not one ring 3 reaches");
        TEST_ASSERT_EQ(hh_window_leaf_ok(USER_ELF_BASE, VMM_FLAG_PRESENT | 0x1234000u), 0, "not another frame");
    }
    TEST_ASSERT_EQ(hh_leaf(vmm_get_kernel_cr3(), 0), 0ULL, "page 0 is not mapped: NULL faults");
    TEST_ASSERT(vmm_ram_ptr(0, 4096) == (void *)0, "physical 0 has no pointer");
    TEST_ASSERT(vmm_ram_ptr(0xFEE00000u, 4096) == (void *)0, "device memory is not RAM");
}

static volatile uint32_t s_hh_other_ran;
static volatile uint32_t s_hh_other_stop;
static uint64_t s_hh_other_cr3;

static void hh_other_thread(void *arg)
{
    (void)arg;
    s_hh_other_cr3 = hh_read_cr3();
    __atomic_fetch_add(&s_hh_other_ran, 1u, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&s_hh_other_stop, __ATOMIC_ACQUIRE))
        thread_yield();
}

/* A runtime region's page in the firmware root: at its own address, with the
 * region's caching, and the permissions its memory-attributes entry asks for. */
static int hh_fw_leaf_ok(const struct boot_rt_mem_entry *r, uint64_t pa, uint64_t leaf)
{
    const uint64_t uc = VMM_FLAG_NOCACHE | VMM_FLAG_WRITETHROUGH;
    uint64_t want = VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE, set, clear;

    if (r->type != UEFI_MMAP_RUNTIME_CODE)
        want |= VMM_FLAG_NX;
    if (!(r->attribute & MM_EFI_MEMORY_WB))
        want |= uc;
    for (uint32_t i = 0; i < mat_get_count(); i++) {
        mat_entry_t e;

        if (mat_get_entry(i, &e) && pa >= e.phys_addr && pa < e.phys_addr + e.num_pages * VMM_PAGE_SIZE &&
            uefi_mat_entry_owned(&e) && uefi_mat_leaf_change((uint32_t)e.cls, &set, &clear))
            want = (want | set) & ~clear;
    }
    if (!cpu_has(CPU_FEATURE_NX))
        want &= ~VMM_FLAG_NX;
    return (leaf & PTE_ADDR_MASK) == pa &&
           (leaf & (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_NX | uc)) == want;
}

/* A thread switched out in the middle of a firmware call comes back on the
 * firmware root, the thread that ran meanwhile never sees that root, and the
 * caller's own root is back once the call ends. */
static void test_hh_firmware_root_survives_a_switch(void)
{
    uint64_t seen[3] = { 0, 0, 0 };
    uint64_t root = uefi_runtime_root(), home = hh_read_cr3();
    int tid;

    if (!root) {
        TEST_SKIP("no runtime services on this boot");
        return;
    }
    s_hh_other_ran = 0;
    s_hh_other_stop = 0;
    s_hh_other_cr3 = 0;
    tid = thread_create(hh_other_thread, (void *)0, 0);
    if (tid < 0) {
        TEST_SKIP("no thread slot free");
        return;
    }
    TEST_ASSERT_EQ(uefi_runtime_test_switch(seen), 0, "the call runs");
    TEST_ASSERT(__atomic_load_n(&s_hh_other_ran, __ATOMIC_ACQUIRE) != 0, "another thread ran meanwhile");
    __atomic_store_n(&s_hh_other_stop, 1u, __ATOMIC_RELEASE);
    thread_join((uint32_t)tid);
    TEST_ASSERT_EQ(seen[0], root, "the call starts on the firmware root");
    TEST_ASSERT_EQ(seen[1], root, "and is still on it after the switch");
    TEST_ASSERT_EQ(seen[2], home, "the caller's root is back after the call");
    TEST_ASSERT(s_hh_other_cr3 != root, "the other thread did not run on the firmware root");

    /* Firmware's pages are its own: in that root at their own addresses, in
     * the kernel's nowhere below 4 GiB. */
    for (uint32_t i = 0; i < g_boot_info.rt_mmap_count; i++) {
        const struct boot_rt_mem_entry *r = &g_boot_info.rt_mmap[i];
        uint64_t wrong = 0, shared = 0;

        for (uint64_t p = 0; p < r->num_pages; p++) {
            uint64_t pa = r->phys_addr + p * VMM_PAGE_SIZE;

            if (!hh_fw_leaf_ok(r, pa, vmm_fw_root_query(root, pa)))
                wrong++;
            if (hh_leaf(vmm_get_kernel_cr3(), pa))
                shared++;
        }
        TEST_ASSERT_EQ(wrong, 0ULL, "every page of a runtime region is at its own address, as its class says");
        TEST_ASSERT_EQ(shared, 0ULL, "and is not in the kernel root");
    }
}

/* The firmware answers on its own root: the boot option it started. */
static void test_hh_firmware_still_answers(void)
{
    static const struct boot_uefi_guid global = {
        0x8BE4DF61, 0x93CA, 0x11D2, { 0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C } };
    static const uint16_t name[] = { 'B', 'o', 'o', 't', 'C', 'u', 'r', 'r', 'e', 'n', 't', 0 };
    uint64_t size = 2, status, home = hh_read_cr3();
    uint32_t attributes = 0;
    uint16_t option = 0;

    if (!g_boot_info.uefi_runtime_services || g_boot_info.uefi_boot_current == 0xFFFFu) {
        TEST_SKIP("the firmware has no runtime services, or the loader found no BootCurrent");
        return;
    }
    TEST_ASSERT(uefi_rt_available() && uefi_runtime_root(), "the kernel kept the services the loader found");
    if (!uefi_runtime_root())
        return;
    status = uefi_get_variable(&global, name, &attributes, &size, &option);
    TEST_ASSERT_EQ(hh_read_cr3(), home, "the caller's root is back");
    if (status == UEFI_UNSUPPORTED) {
        TEST_SKIP("the firmware does not offer variables at run time");
        return;
    }
    TEST_ASSERT_EQ(status, 0ULL, "the firmware answers");
    TEST_ASSERT_EQ(size, 2ULL, "an option number came back");
    TEST_ASSERT_EQ(option, g_boot_info.uefi_boot_current, "the one the loader read");
}

/* Walks an RBP frame chain inside [lo, hi): each frame is 8-aligned, holds
 * its saved RBP and return address inside the range, and lies strictly above
 * the one before. Returns the outermost frame (the one whose saved RBP is 0)
 * and the return address the frame below it saved (*inner_ret, a PC inside
 * the outermost frame's function), or 0 when the chain leaves the range,
 * goes backwards or runs past max_frames. */
static uint64_t hh_walk_to_root(uint64_t rbp, uint64_t lo, uint64_t hi, uint32_t max_frames,
                                uint64_t *inner_ret)
{
    uint64_t ret = 0;

    for (uint32_t i = 0; i < max_frames; i++) {
        if ((rbp & 7u) != 0 || rbp < lo || hi - rbp < 16 || rbp >= hi)
            return 0;
        uint64_t next = ((const uint64_t *)(uintptr_t)rbp)[0];
        if (next == 0) {
            *inner_ret = ret;
            return rbp;
        }
        if (next <= rbp)
            return 0;
        ret = ((const uint64_t *)(uintptr_t)rbp)[1];
        rbp = next;
    }
    return 0;
}

/* The boot tests run inline on the BSP boot stack (boot_tests_run() from
 * kernel_main's Phase 3), so the live frame chain must end at the frame
 * kernel_main opened at the very top of that stack: the trampoline called it
 * with RSP at the top and RBP 0, so its frame sits 16 bytes below the top,
 * its saved RBP is 0 and its return address is the low trampoline page. */
static void test_hh_bsp_chain_reaches_kernel_main(void)
{
    extern void kernel_main(uint64_t, uint64_t);
    const struct boot_stack_info *si = boot_stack_get();
    uint64_t rbp, rsp, inner_ret = 0;

    if (!si || !si->valid) {
        TEST_SKIP("no validated boot stack on this boot");
        return;
    }
    uint64_t lo = si->va + si->guard_size, top = si->va + si->size;
    __asm__ volatile ("movq %%rbp, %0; movq %%rsp, %1" : "=r"(rbp), "=r"(rsp));
    TEST_ASSERT(rsp >= lo && rsp < top, "the boot tests run on the BSP boot stack");

    uint64_t root = hh_walk_to_root(rbp, lo, top, 512, &inner_ret);
    TEST_ASSERT_EQ(root, top - 16, "the frame chain ends at the frame kernel_main opened at the stack top");
    if (root != top - 16)
        return;
    TEST_ASSERT(((const uint64_t *)(uintptr_t)root)[1] < 0x100000000ULL,
                "kernel_main returns to the low trampoline page");
    TEST_ASSERT(inner_ret > (uint64_t)(uintptr_t)kernel_main && inner_ret >= MM_KERNEL_IMAGE_BASE,
                "the innermost return into the root frame is a high PC past kernel_main's entry");

    /* The walker refuses a broken chain: a link that goes backwards, one that
     * leaves the range, and a chain longer than its bound. */
    uint64_t f[8] = { 0 };
    uint64_t b = (uint64_t)(uintptr_t)f, e = b + sizeof(f);
    f[0] = b + 32; f[1] = 0x1111; f[4] = 0; f[5] = 0x2222;
    TEST_ASSERT_EQ(hh_walk_to_root(b, b, e, 4, &inner_ret), b + 32, "a two-frame chain reaches its root");
    TEST_ASSERT_EQ(inner_ret, 0x1111ULL, "and reports the return into the root");
    f[4] = b;
    TEST_ASSERT_EQ(hh_walk_to_root(b, b, e, 4, &inner_ret), 0ULL, "a backwards link is refused");
    f[4] = e + 64;
    TEST_ASSERT_EQ(hh_walk_to_root(b, b, e, 4, &inner_ret), 0ULL, "a link out of range is refused");
    f[4] = 0;
    TEST_ASSERT_EQ(hh_walk_to_root(b, b, e, 1, &inner_ret), 0ULL, "a chain past its bound is refused");
}

/* The production walkers (RtlCaptureStackBackTrace's and the panic trace's)
 * bound a walk on the BSP boot stack by its validated run, not by RSP plus a
 * fixed 64 KiB span: a synthetic chain built in the unused low part of the
 * boot stack, with its second frame 68 KiB above the first, is walked whole,
 * and a frame whose slot pair crosses the stack top is refused. Interrupts are
 * off while the chain sits below RSP, so nothing pushes over it. */
static void test_hh_walkers_use_boot_stack_run(void)
{
    const struct boot_stack_info *si = boot_stack_get();
    uint64_t rsp, flags, lo = 0, hi = 0;

    if (!si || !si->valid) {
        TEST_SKIP("no validated boot stack on this boot");
        return;
    }
    uint64_t run_lo = si->va + si->guard_size, top = si->va + si->size;
    TEST_ASSERT(boot_stack_run_of(top - 8, &lo, &hi) && lo == run_lo && hi == top,
                "the last slot of the run resolves to the whole usable run");
    TEST_ASSERT(!boot_stack_run_of(top, &lo, &hi), "the stack top itself is outside the run");
    TEST_ASSERT(!boot_stack_run_of(run_lo - 8, &lo, &hi), "the guard is outside the run");

    uint64_t a = run_lo + 256, b = a + 0x11000u;
    __asm__ volatile ("movq %%rsp, %0" : "=r"(rsp));
    if (b + 16 + 1024 > rsp) {
        TEST_SKIP("the boot stack has no 68 KiB of free room below this test");
        return;
    }
    uint64_t pc0 = (uint64_t)(uintptr_t)hh_walk_to_root + 1u, pc1 = pc0 + 1u;
    void *buf[4] = { 0 };
    uint64_t out[4] = { 0 };
    CONTEXT ctx;
    struct interrupt_frame f;
    uint16_t rn, rn_top;
    uint32_t pn, pn_top;

    for (uint32_t i = 0; i < sizeof(ctx); i++)
        ((uint8_t *)&ctx)[i] = 0;
    for (uint32_t i = 0; i < sizeof(f); i++)
        ((uint8_t *)&f)[i] = 0;
    ctx.Rsp = a; ctx.Rbp = a;
    f.rsp = a; f.rbp = a;

    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    volatile uint64_t *fa = (volatile uint64_t *)(uintptr_t)a, *fb = (volatile uint64_t *)(uintptr_t)b;
    /* The loader poisoned these words; boot_stack_measure() later finds the
     * high-water mark as the first non-poison word, so they go back as found. */
    const uint64_t saved[4] = { fa[0], fa[1], fb[0], fb[1] };
    fa[0] = b; fa[1] = pc0;
    fb[0] = 0; fb[1] = pc1;
    rn = rtl_capture_stack_from_context(&ctx, 0, 4, buf, 0);
    pn = panic_capture_frames(&f, PANIC_CTX_NORMAL, out, 4u);
    fa[0] = top - 8;                       /* the next slot pair crosses the top */
    rn_top = rtl_capture_stack_from_context(&ctx, 0, 2, buf + 2, 0);
    pn_top = panic_capture_frames(&f, PANIC_CTX_NORMAL, out + 2, 2u);
    fa[0] = saved[0]; fa[1] = saved[1]; fb[0] = saved[2]; fb[1] = saved[3];
    if (flags & (1u << 9))
        __asm__ volatile ("sti" : : : "memory");

    TEST_ASSERT_EQ((uint64_t)rn, 2ULL, "the RTL walker follows a frame 68 KiB up the boot stack");
    TEST_ASSERT(buf[0] == (void *)(uintptr_t)pc0 && buf[1] == (void *)(uintptr_t)pc1,
                "and records both return addresses");
    TEST_ASSERT_EQ((uint64_t)pn, 2ULL, "the panic walker follows it too");
    TEST_ASSERT(out[0] == pc0 && out[1] == pc1, "and records both return addresses");
    TEST_ASSERT_EQ((uint64_t)rn_top, 1ULL, "the RTL walker stops before a frame crossing the stack top");
    TEST_ASSERT_EQ((uint64_t)pn_top, 1ULL, "so does the panic walker");
    TEST_ASSERT(fa[0] == saved[0] && fa[1] == saved[1] && fb[0] == saved[2] && fb[1] == saved[3],
                "the boot stack's poison is put back as the loader left it");
}

static void test_hh_stack_guard_refusals(void)
{
    uintptr_t f = pmm_alloc_frame();
    uint64_t root = hh_read_cr3();
    uint64_t before;

    if (!f) {
        TEST_SKIP("no frame for the guard refusal cases");
        return;
    }
    before = hh_leaf(root, f + MM_HHDM_BASE);
    TEST_KLOG_EXPECT("mm", "writable -- refusing (test: wrong frame)");
    TEST_KLOG_EXPECT("mm", "writable -- refusing (test: read-only)");
    TEST_ASSERT_EQ(vmm_install_stack_guard(f + MM_HHDM_BASE, f + 0x1000u, "test: wrong frame"),
                   VMM_GUARD_VA_UNSAFE, "a VA that maps another frame is refused");
    TEST_ASSERT_EQ(hh_leaf(root, f + MM_HHDM_BASE), before, "and its mapping is untouched");
    TEST_ASSERT_EQ(vmm_install_stack_guard((uintptr_t)__rodata_start,
                                           (uintptr_t)mm_image_virt_to_phys(__rodata_start),
                                           "test: read-only"),
                   VMM_GUARD_VA_UNSAFE, "a read-only mapping is refused");
    TEST_ASSERT(hh_leaf(root, (uint64_t)(uintptr_t)__rodata_start) != 0, "and stays mapped");
    pmm_free_frame(f);
}

/* The serial scripts/test-dma-proof.sh gives its virtio-blk disk. Only that
 * disk is ever discarded: a real disk attached to a test run keeps its data. */
#define HH_PROOF_SERIAL "IPOS-DMA-PROOF"

/* One logical block read three ways: into the heap (the reference), into an
 * image buffer and into a direct-map stack buffer. 512-byte blocks only, so
 * the stack copy stays small. */
static uint8_t s_hh_img_blk[512];

static void test_hh_proof_virtio_blk(void)
{
    char id[VIRTIO_BLK_ID_BYTES + 1];
    uint8_t stack_blk[512];
    uint8_t *heap_blk;

    if (!virtio_blk_present()) {
        TEST_SKIP("no VirtIO-blk device (scripts/test-dma-proof.sh attaches one)");
        return;
    }
    memset(id, 0, sizeof id);
    TEST_ASSERT_EQ(virtio_blk_get_id(id, sizeof id), 0, "GET_ID completes");
    if (virtio_blk_sectors_per_block() != 1u) {
        TEST_SKIP("VirtIO-blk logical block is not 512 bytes");
        return;
    }
    heap_blk = (uint8_t *)kmalloc(512u);
    if (!heap_blk) {
        TEST_SKIP("no heap for the reference block");
        return;
    }
    memset(heap_blk, 0, 512u);
    memset(s_hh_img_blk, 0xA5, sizeof s_hh_img_blk);
    memset(stack_blk, 0x5A, sizeof stack_blk);
    TEST_ASSERT_EQ(virtio_blk_read(0, 1, heap_blk), 0, "block 0 read into the heap");
    TEST_ASSERT_EQ(virtio_blk_read(0, 1, s_hh_img_blk), 0, "block 0 read into an image buffer");
    TEST_ASSERT_EQ(virtio_blk_read(0, 1, stack_blk), 0, "block 0 read into a direct-map stack buffer");
    TEST_ASSERT_EQ(memcmp(s_hh_img_blk, heap_blk, 512u), 0, "the image buffer holds the block");
    TEST_ASSERT_EQ(memcmp(stack_blk, heap_blk, 512u), 0, "the stack buffer holds the block");
    kfree(heap_blk);
    TEST_ASSERT_EQ(virtio_blk_flush(), 0, "a flush whose request lives on the direct-map stack completes");
    if (has_discard && strcmp(id, HH_PROOF_SERIAL) == 0) {
        uint64_t last = virtio_blk_capacity() - 8u;
        TEST_ASSERT_EQ(virtio_blk_discard(last, 8u), 0, "a discard on the proof disk completes");
    }
}

static void test_hh_proof_usb_msc(void)
{
    struct xhci_device *dev;
    const struct usb_msc_info *info;
    uint8_t stack_blk[512];
    uint8_t *heap_blk;

    if (xhci_msc_device_count() <= 0) {
        TEST_SKIP("no USB mass-storage device (scripts/test-dma-proof.sh attaches one)");
        return;
    }
    dev = xhci_get_device(xhci_msc_device_index(0));
    info = dev ? usb_msc_get_info(dev) : NULL;
    if (!dev || !info || !info->valid || info->sector_size != 512u || !dev->owner) {
        TEST_SKIP("the USB mass-storage device has no 512-byte medium");
        return;
    }
    heap_blk = (uint8_t *)kmalloc(512u);
    if (!heap_blk) {
        TEST_SKIP("no heap for the reference block");
        return;
    }
    memset(heap_blk, 0, 512u);
    memset(s_hh_img_blk, 0xA5, sizeof s_hh_img_blk);
    memset(stack_blk, 0x5A, sizeof stack_blk);
    TEST_ASSERT_EQ(usb_msc_read_sectors(dev->owner, dev, 0, 1, heap_blk), 0, "USB sector 0 into the heap");
    TEST_ASSERT_EQ(usb_msc_read_sectors(dev->owner, dev, 0, 1, s_hh_img_blk), 0,
                   "USB sector 0 into an image buffer");
    TEST_ASSERT_EQ(usb_msc_read_sectors(dev->owner, dev, 0, 1, stack_blk), 0,
                   "USB sector 0 into a direct-map stack buffer");
    TEST_ASSERT_EQ(memcmp(s_hh_img_blk, heap_blk, 512u), 0, "the image buffer holds the sector");
    TEST_ASSERT_EQ(memcmp(stack_blk, heap_blk, 512u), 0, "the stack buffer holds the sector");
    kfree(heap_blk);
}

/* More views than a frame of records holds: each is mapped, and asking again
 * gives the same address. */
static void test_hh_phys_views_are_kept(void)
{
    uint64_t pa = kimage_phys_start(), n = (kimage_phys_end() - pa) / VMM_PAGE_SIZE, lost = 0, moved = 0;
    uint64_t want = 4096u / 40u + 8u;

    if (n > want)
        n = want;
    for (uint64_t i = 0; i < n; i++)
        lost += vmm_phys_view_ro(pa + i * VMM_PAGE_SIZE, 64) == (const void *)0;
    TEST_ASSERT_EQ(lost, 0ULL, "every extent gets a view");
    for (uint64_t i = 0; i < n; i++) {
        const void *a = vmm_phys_view_ro(pa + i * VMM_PAGE_SIZE, 64);

        moved += a != vmm_phys_view_ro(pa + i * VMM_PAGE_SIZE, VMM_PAGE_SIZE) ||
                 (hh_leaf(vmm_get_kernel_cr3(), (uint64_t)(uintptr_t)a) & PTE_ADDR_MASK) != pa + i * VMM_PAGE_SIZE;
    }
    TEST_ASSERT_EQ(moved, 0ULL, "and keeps it, showing that memory");
    TEST_ASSERT(vmm_phys_view_rw(BOOT_INFO_PHYS_ADDR, 64) != vmm_phys_view_ro(BOOT_INFO_PHYS_ADDR, 64),
                "a writable view is another one");
}

/* Ring 0 is not stopped by a missing User bit, so the copy must ask. */
static void test_hh_user_copies_need_a_user_page(void)
{
    uintptr_t root = vmm_create_user_pml4(), frame, second;
    uint8_t buf[16] = {0}, before[16];
    const uint8_t *window = (const uint8_t *)USER_ELF_BASE;

    memcpy(before, window, sizeof(before));
    TEST_ASSERT_EQ(try_copy_from_user(buf, window, sizeof(buf)), STATUS_ACCESS_VIOLATION,
                   "a kernel-only page below the limit is not read for a caller");
    TEST_ASSERT_EQ(try_copy_to_user((void *)(uintptr_t)window, buf, sizeof(buf)), STATUS_ACCESS_VIOLATION,
                   "nor written");
    TEST_ASSERT_EQ(copy_from_user(buf, window, sizeof(buf)), -1, "by either copy");
    TEST_ASSERT_EQ(copy_to_user((void *)(uintptr_t)window, buf, sizeof(buf)), -1, "in either direction");
    TEST_ASSERT_EQ(memcmp(before, window, sizeof(before)), 0, "and the page is as it was");
    if (!root) {
        TEST_SKIP("no memory for a user root");
        return;
    }
    frame = pmm_alloc_frame();
    second = pmm_alloc_frame();
    if (frame && second &&
        vmm_map_user_leaf(root, USER_ELF_BASE, frame, VMM_USER_RW) == 0 &&
        vmm_map_user_leaf(root, USER_ELF_BASE + VMM_PAGE_SIZE, second, VMM_KERNEL_RW) == 0) {
        TEST_ASSERT_EQ(vmm_user_range_ok(root, USER_ELF_BASE, 4096), 1, "a user page is the caller's");
        TEST_ASSERT_EQ(vmm_user_range_ok(root, USER_ELF_BASE, 4097), 0, "a supervisor page after it is not");
        TEST_ASSERT_EQ(vmm_user_range_ok(root, USER_VM_BASE, USER_VM_LIMIT - USER_VM_BASE), 1,
                       "what is absent is left to the fault");
        TEST_ASSERT_EQ(vmm_user_range_ok(root, (uintptr_t)-16, 32), 0, "a range that wraps is refused");
    }
    if (frame)
        pmm_free_frame(frame);
    if (second)
        pmm_free_frame(second);
    vmm_destroy_user_pml4(root);
}

/* A process's root: the kernel's upper half, supervisor only and shared, and
 * a lower half of its own that starts empty. */
static void test_hh_user_root_shares_the_kernel(void)
{
    const uintptr_t va = 0xFFFFFFFF70000000ULL;     /* unused by the kernel */
    const uint64_t *kernel = (const uint64_t *)mm_phys_to_hhdm(vmm_get_kernel_cr3());
    uint64_t free0 = pmm_get_free_frames(), low = 0, differ = 0, user = 0;
    uintptr_t root = vmm_create_user_pml4(), frame, stack;
    const uint64_t *pml4;

    if (!root) {
        TEST_SKIP("no memory for a user root");
        return;
    }
    TEST_ASSERT_EQ(pmm_get_free_frames(), free0 - 1u, "a root is one frame");
    pml4 = (const uint64_t *)mm_phys_to_hhdm(root);
    for (uint32_t i = 0; i < 512; i++) {
        low += i < 256 && pml4[i] != 0;
        differ += i >= 256 && pml4[i] != kernel[i];
        user += i >= 256 && (pml4[i] & VMM_FLAG_USER) != 0;
    }
    TEST_ASSERT_EQ(low, 0ULL, "nothing in the lower half");
    TEST_ASSERT_EQ(differ, 0ULL, "the kernel's upper half");
    TEST_ASSERT_EQ(user, 0ULL, "closed to ring 3");
    vmm_destroy_user_pml4(root);
    TEST_ASSERT_EQ(pmm_get_free_frames(), free0, "whose tables the end of a process leaves alone");

    /* What the kernel maps or unmaps while a process exists, it sees. */
    root = vmm_create_user_pml4();
    frame = pmm_alloc_frame();
    if (!root || !frame) {
        TEST_SKIP("no memory for a kernel mapping");
    } else if (vmm_map_page(va, frame, VMM_KERNEL_RW) != 0) {
        TEST_ASSERT(0, "the kernel maps a page");
    } else {
        TEST_ASSERT_EQ(hh_leaf(root, va) & PTE_ADDR_MASK, (uint64_t)frame, "a later kernel mapping is there");
        vmm_unmap_page(va, 0);
        TEST_ASSERT_EQ(hh_leaf(root, va), 0ULL, "until it goes");
    }
    if (frame)
        pmm_free_frame(frame);
    stack = kstack_alloc(1, "GUARD: user root test");
    if (root && stack) {
        TEST_ASSERT_EQ(hh_leaf(root, stack - KSTACK_PAGE_SIZE), 0ULL, "a new stack's guard stands in it");
        TEST_ASSERT(hh_leaf(root, stack) != 0, "under the stack");
    }
    if (stack)
        (void)kstack_free(stack, 1);
    vmm_destroy_user_pml4(root);
}

void test_register_highhalf(void)
{
    test_suite_register_cat("HigherHalf: a user root shares the kernel half", test_hh_user_root_shares_the_kernel,
                            TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: user copies need a user page", test_hh_user_copies_need_a_user_page,
                            TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: physical views are kept", test_hh_phys_views_are_kept, TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: address space", test_hh_address_space, TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: image extent", test_hh_image_extent, TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: DMA translator", test_hh_dma_translator, TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: image permissions", test_hh_image_permissions, TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: no low alias", test_hh_no_low_alias, TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: boot stack runs high", test_hh_boot_stack_runs_high, TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: BSP frame chain reaches kernel_main", test_hh_bsp_chain_reaches_kernel_main,
                            TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: stack walkers use the boot stack run", test_hh_walkers_use_boot_stack_run,
                            TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: identity map gone", test_hh_identity_map_gone, TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: firmware root survives a switch",
                            test_hh_firmware_root_survives_a_switch, TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: firmware still answers", test_hh_firmware_still_answers, TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: stack guard refusals", test_hh_stack_guard_refusals, TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: proof virtio-blk", test_hh_proof_virtio_blk, TEST_CAT_MM);
    test_suite_register_cat("HigherHalf: proof USB mass storage", test_hh_proof_usb_msc, TEST_CAT_MM);
}
