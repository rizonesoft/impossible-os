/* Unit tests for the NVMe driver -- TODO-16.
 *
 * NVMe is almost entirely live-MMIO + hardware-dependent: discovery, queues,
 * read/write, flush (NVM Flush command), and shutdown (CC.SHN) all touch the
 * controller and require a real (or emulated) NVMe device, which WSL has none
 * of. blkdev_shutdown_all() operates on the GLOBAL device list and would shut
 * down the live boot disk -- forbidden in tests. The test-safe surfaces are
 * the read-only controller-count / namespace-geometry query and a fake
 * controller built from RAM (nvme_test_install) for the timeout path;
 * everything else is validated via scripts/test-smoke.sh on QEMU TCG (make run-nvme) and
 * manually on bare metal. See the TODO-16 Unit Tests section. */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/drivers/nvme.h"
#include "kernel/mm/pmm.h"
#include "kernel/test/klog_suppress.h"   /* TEST_KLOG_EXPECT */
#include "libc/string.h"

/* Read-only query: safe with or without a controller. When a controller is
 * present, the lifecycle LBA-size validation guarantees an active namespace
 * has a PRP-encodable sector size (512 or 4096); unsupported sizes leave the
 * I/O queue inactive. */
static void test_nvme_count_and_geometry(void)
{
    TEST_ASSERT(nvme_controller_count() >= 0,
                "controller count is non-negative");

    if (nvme_controller_count() == 0) {
        TEST_SKIP("no NVMe controller -- flush/shutdown/LBA paths need hardware");
        return;
    }

    {
        struct nvme_controller *nc = nvme_get_controller(0);
        if (nc && nc->io_queue_active)
            TEST_ASSERT(nc->ns_sector_size == 512 || nc->ns_sector_size == 4096,
                        "active namespace has a PRP-encodable sector size");
    }
}

/* A read whose command times out keeps its DMA page: nothing cancels the
 * command, so a late completion would DMA into a page the allocator had
 * handed to someone else. A fake controller whose completion queue never
 * answers (registers and queues are RAM) times out after 500 ms. */
static void test_nvme_timeout_keeps_dma_page(void)
{
    struct nvme_controller fake;
    uintptr_t regs = pmm_alloc_contiguous(2), sq = pmm_alloc_contiguous(1), cq = pmm_alloc_contiguous(1);
    static uint8_t buf[512];
    int idx;

    TEST_ASSERT(regs && sq && cq, "fake controller memory allocated");
    if (!regs || !sq || !cq)
        goto out;
    memset(&fake, 0, sizeof(fake));
    memset(mm_phys_to_hhdm(regs), 0, 8192);
    memset(mm_phys_to_hhdm(sq), 0, 4096);
    memset(mm_phys_to_hhdm(cq), 0, 4096);
    fake.active = 1;
    fake.mmio_base = (volatile uint8_t *)mm_phys_to_hhdm(regs);
    fake.io_sq = (volatile struct nvme_sqe *)mm_phys_to_hhdm(sq);
    fake.io_cq = (volatile struct nvme_cqe *)mm_phys_to_hhdm(cq);
    fake.io_queue_depth = 2;
    fake.io_cq_phase = 1;          /* a zeroed entry never carries the expected phase */
    fake.io_queue_active = 1;
    fake.to = 1;                   /* 500 ms */
    fake.ns_lba_count = 8;
    fake.ns_sector_size = 512;
    idx = nvme_test_install(&fake);
    TEST_ASSERT(idx >= 0, "fake controller installed");
    if (idx < 0)
        goto out;
    TEST_KLOG_EXPECT("nvme", "I/O timeout -- queue poisoned, no further I/O");
    TEST_KLOG_EXPECT("nvme", "read failed: LBA=0 count=1");
    TEST_ASSERT_EQ(nvme_read_sectors(idx, 0, 1, buf), -1, "a read that never completes fails");
    {
        struct nvme_controller *nc = nvme_get_controller(idx);

        TEST_ASSERT_EQ(nc->dma_retained, 1u, "and its DMA page is kept, not freed");
        TEST_ASSERT(!nc->io_queue_active, "and the queue is poisoned");
        TEST_ASSERT_EQ(nvme_read_sectors(idx, 0, 1, buf), -1, "a later read is refused");
        TEST_ASSERT_EQ(nc->dma_retained, 1u, "without keeping another page");
        if (nc->dma_retained_last)
            pmm_free_frame(nc->dma_retained_last);   /* the fake will never DMA */
    }
    nvme_test_remove(idx);
out:
    if (regs)
        pmm_free_contiguous(regs, 2);
    if (sq)
        pmm_free_frame(sq);
    if (cq)
        pmm_free_frame(cq);
}

void test_register_nvme(void)
{
    test_suite_register_cat("nvme: a timed-out read keeps its DMA page",
                            test_nvme_timeout_keeps_dma_page, TEST_CAT_STORAGE);
    test_suite_register_cat("nvme: controller count + namespace geometry",
                            test_nvme_count_and_geometry, TEST_CAT_STORAGE);
}

#endif /* KERNEL_TESTS */
