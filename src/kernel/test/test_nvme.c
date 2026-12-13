/* Unit tests for the NVMe driver -- TODO-16.
 *
 * NVMe is almost entirely live-MMIO + hardware-dependent: discovery, queues,
 * read/write, flush (NVM Flush command), and shutdown (CC.SHN) all touch the
 * controller and require a real (or emulated) NVMe device, which WSL has none
 * of. blkdev_shutdown_all() operates on the GLOBAL device list and would shut
 * down the live boot disk -- forbidden in tests. The test-safe surfaces are
 * the read-only controller-count / namespace-geometry query and a private fake
 * controller built from RAM (nvme_test_read, nvme_test_flush) for the timeout path;
 * everything else is validated via scripts/test-smoke.sh on QEMU TCG (make run-nvme) and
 * manually on bare metal. See the TODO-16 Unit Tests section. */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/drivers/nvme.h"
#include "kernel/irq.h"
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

/* A private fake controller: registers and queues are RAM the test owns, the
 * completion queue never answers (a zeroed entry never carries the expected
 * phase), CAP.TO is 500 ms. It never enters the live discovery array. */
/* The fake is driven with interrupts off, as async storage discovery runs
 * its probes: each sleep_ms(1) of a poll loop is then a polled millisecond,
 * not a whole timer tick, and a 500 ms CAP.TO takes about 500 ms. */
static int fake_read(struct nvme_controller *nc, uint8_t *buf)
{
    uint64_t flags = local_irq_save();
    int rc = nvme_test_read(nc, 0, 1, buf);

    local_irq_restore(flags);
    return rc;
}

static int fake_flush(struct nvme_controller *nc)
{
    uint64_t flags = local_irq_save();
    int rc = nvme_test_flush(nc);

    local_irq_restore(flags);
    return rc;
}

struct fake_nvme {
    struct nvme_controller nc;
    uintptr_t              regs, sq, cq;
};

static void fake_nvme_free(struct fake_nvme *f)
{
    if (f->regs)
        pmm_free_contiguous(f->regs, 2);
    if (f->sq)
        pmm_free_frame(f->sq);
    if (f->cq)
        pmm_free_frame(f->cq);
    if (f->nc.dma_retained_last)
        pmm_free_frame(f->nc.dma_retained_last);   /* the fake will never DMA */
    memset(f, 0, sizeof(*f));                     /* it owns nothing now */
}

static int fake_nvme_init(struct fake_nvme *f)
{
    memset(f, 0, sizeof(*f));
    f->regs = pmm_alloc_contiguous(2);
    f->sq = pmm_alloc_contiguous(1);
    f->cq = pmm_alloc_contiguous(1);
    if (!f->regs || !f->sq || !f->cq) {
        fake_nvme_free(f);
        return -1;
    }
    memset(mm_phys_to_hhdm(f->regs), 0, 8192);
    memset(mm_phys_to_hhdm(f->sq), 0, 4096);
    memset(mm_phys_to_hhdm(f->cq), 0, 4096);
    f->nc.active = 1;
    f->nc.mmio_base = (volatile uint8_t *)mm_phys_to_hhdm(f->regs);
    f->nc.io_sq = (volatile struct nvme_sqe *)mm_phys_to_hhdm(f->sq);
    f->nc.io_cq = (volatile struct nvme_cqe *)mm_phys_to_hhdm(f->cq);
    f->nc.io_queue_depth = 2;
    f->nc.io_cq_phase = 1;
    f->nc.io_queue_active = 1;
    f->nc.to = 1;
    f->nc.ns_lba_count = 8;
    f->nc.ns_sector_size = 512;
    return 0;
}

/* A read whose command times out keeps its DMA page: nothing cancels the
 * command, so a late completion would DMA into a page the allocator had
 * handed to someone else. */
static void test_nvme_timeout_keeps_dma_page(void)
{
    static struct fake_nvme f;
    static uint8_t buf[512];
    int rc = fake_nvme_init(&f);

    TEST_ASSERT_EQ(rc, 0, "fake controller memory allocated");
    if (rc != 0)
        return;
    TEST_KLOG_EXPECT("nvme", "I/O timeout -- queue poisoned, no further I/O");
    TEST_KLOG_EXPECT("nvme", "read failed: LBA=0 count=1");
    TEST_ASSERT_EQ(fake_read(&f.nc, buf), -1, "a read that never completes fails");
    TEST_ASSERT_EQ(f.nc.dma_retained, 1u, "and its DMA page is kept, not freed");
    TEST_ASSERT(!f.nc.io_queue_active, "and the queue is poisoned");
    TEST_ASSERT_EQ(fake_read(&f.nc, buf), -1, "a later read is refused");
    TEST_ASSERT_EQ(f.nc.dma_retained, 1u, "without keeping another page");
    fake_nvme_free(&f);
}

/* A poll is asked once more after its last sleep: a completion or a status
 * change that lands during the final millisecond is not a timeout. */
struct poll_probe {
    uint32_t calls;
    uint32_t answer_on;   /* the call that answers; 0 = never */
    int      answer;
};

static int poll_probe_cond(struct nvme_controller *nc, void *arg)
{
    struct poll_probe *p = (struct poll_probe *)arg;

    (void)nc;
    return ++p->calls == p->answer_on ? p->answer : 0;
}

static void test_nvme_poll_checks_after_last_sleep(void)
{
    struct poll_probe p = { 0, 4, 1 };

    TEST_ASSERT_EQ(nvme_poll_ms(poll_probe_cond, NULL, &p, 3), 1,
                   "a change seen only after the third and last sleep is not a timeout");
    TEST_ASSERT_EQ(p.calls, 4u, "the condition is asked once per sleep and once more");
    p = (struct poll_probe){ 0, 0, 1 };
    TEST_ASSERT_EQ(nvme_poll_ms(poll_probe_cond, NULL, &p, 3), 0, "a condition that never answers times out");
    TEST_ASSERT_EQ(p.calls, 4u, "after the same four checks");
    p = (struct poll_probe){ 0, 2, -1 };
    TEST_ASSERT_EQ(nvme_poll_ms(poll_probe_cond, NULL, &p, 3), -1, "a fatal answer ends the poll at once");
    TEST_ASSERT_EQ(p.calls, 2u, "with no further checks");
}

/* A completion already posted is taken by the spin, with no sleep: a wait
 * that sleeps first pays a whole timer tick per command. */
static void test_nvme_posted_completion_does_not_sleep(void)
{
    static struct fake_nvme f;
    static uint8_t buf[512];
    int rc = fake_nvme_init(&f);

    TEST_ASSERT_EQ(rc, 0, "fake controller memory allocated");
    if (rc != 0)
        return;
    f.nc.io_cq[0].status = 1;                     /* phase 1, success */
    TEST_ASSERT_EQ(fake_read(&f.nc, buf), 0, "a read whose completion is posted succeeds");
    TEST_ASSERT_EQ(f.nc.io_slept, 0u, "without sleeping");
    TEST_KLOG_EXPECT("nvme", "I/O timeout -- queue poisoned, no further I/O");
    TEST_KLOG_EXPECT("nvme", "read failed: LBA=0 count=1");
    TEST_ASSERT_EQ(fake_read(&f.nc, buf), -1, "a read that never completes fails");
    TEST_ASSERT_EQ(f.nc.io_slept, 1u, "after the spin, by sleeping");
    fake_nvme_free(&f);
}

/* A flush that times out reports -1, the block-device contract, not the
 * driver's private timeout code. */
static void test_nvme_flush_timeout_is_minus_one(void)
{
    static struct fake_nvme f;
    int rc = fake_nvme_init(&f);

    TEST_ASSERT_EQ(rc, 0, "fake controller memory allocated");
    if (rc != 0)
        return;

    TEST_KLOG_EXPECT("nvme", "I/O timeout -- queue poisoned, no further I/O");
    TEST_ASSERT_EQ(fake_flush(&f.nc), -1, "a flush that times out reports -1");
    fake_nvme_free(&f);
}

/* A read that cannot get the queue gate within its deadline fails without
 * submitting: the controller stays healthy and no DMA page is kept. */
static void test_nvme_gate_timeout_does_not_poison(void)
{
    static struct fake_nvme f;
    static uint8_t buf[512];
    int rc = fake_nvme_init(&f);

    TEST_ASSERT_EQ(rc, 0, "fake controller memory allocated");
    if (rc != 0)
        return;
    TEST_KLOG_EXPECT("nvme", "read failed: LBA=0 count=1");
    atomic_set(&f.nc.io_busy, 1);               /* another command holds the gate */
    TEST_ASSERT_EQ(fake_read(&f.nc, buf), -1, "a read that cannot get the gate fails");
    TEST_ASSERT(f.nc.io_queue_active, "and the queue is not poisoned");
    TEST_ASSERT_EQ(f.nc.dma_retained, 0u, "and no DMA page is kept");
    TEST_ASSERT_EQ(f.nc.io_sq_tail, 0u, "and nothing was submitted");
    atomic_set(&f.nc.io_busy, 0);
    fake_nvme_free(&f);
}

/* The wait for the queue gate and the wait for the completion share one
 * deadline: a read whose gate frees just before it, and whose completion then
 * never comes, sleeps no longer than the deadline in all. */
static void test_nvme_gate_and_completion_share_one_deadline(void)
{
    static struct fake_nvme f;
    static uint8_t buf[512];
    int rc = fake_nvme_init(&f);

    TEST_ASSERT_EQ(rc, 0, "fake controller memory allocated");
    if (rc != 0)
        return;
    TEST_KLOG_EXPECT("nvme", "I/O timeout -- queue poisoned, no further I/O");
    TEST_KLOG_EXPECT("nvme", "read failed: LBA=0 count=1");
    atomic_set(&f.nc.io_busy, 1);               /* another command holds the gate */
    f.nc.test_gate_frees_on = 400u;             /* and lets go after 399 of the 500 ms */
    TEST_ASSERT_EQ(fake_read(&f.nc, buf), -1, "a read whose completion never comes fails");
    TEST_ASSERT(f.nc.poll_sleeps <= 500u, "after sleeping no longer than its 500 ms deadline in all");
    TEST_ASSERT(f.nc.poll_sleeps >= 399u, "having waited for the gate first");
    fake_nvme_free(&f);
}

/* A gate taken only once the deadline is spent submits nothing: the read fails,
 * the queue stays healthy and the gate is free again. */
static void test_nvme_gate_taken_at_deadline_submits_nothing(void)
{
    static struct fake_nvme f;
    static uint8_t buf[512];
    int rc = fake_nvme_init(&f);

    TEST_ASSERT_EQ(rc, 0, "fake controller memory allocated");
    if (rc != 0)
        return;
    TEST_KLOG_EXPECT("nvme", "read failed: LBA=0 count=1");
    atomic_set(&f.nc.io_busy, 1);
    f.nc.test_gate_frees_on = 501u;             /* the try after the 500th sleep */
    TEST_ASSERT_EQ(fake_read(&f.nc, buf), -1, "a read whose deadline passed in the queue fails");
    TEST_ASSERT_EQ(f.nc.io_sq_tail, 0u, "without submitting");
    TEST_ASSERT(f.nc.io_queue_active, "the queue is not poisoned");
    TEST_ASSERT_EQ(atomic_read(&f.nc.io_busy), 0, "and the gate is free again");
    fake_nvme_free(&f);
}

void test_register_nvme(void)
{
    test_suite_register_cat("nvme: the gate and the completion share one deadline",
                            test_nvme_gate_and_completion_share_one_deadline, TEST_CAT_STORAGE);
    test_suite_register_cat("nvme: a gate taken at the deadline submits nothing",
                            test_nvme_gate_taken_at_deadline_submits_nothing, TEST_CAT_STORAGE);
    test_suite_register_cat("nvme: a timed-out read keeps its DMA page",
                            test_nvme_timeout_keeps_dma_page, TEST_CAT_STORAGE);
    test_suite_register_cat("nvme: a poll checks once more after its last sleep",
                            test_nvme_poll_checks_after_last_sleep, TEST_CAT_STORAGE);
    test_suite_register_cat("nvme: a posted completion is taken without a sleep",
                            test_nvme_posted_completion_does_not_sleep, TEST_CAT_STORAGE);
    test_suite_register_cat("nvme: a flush that times out reports -1",
                            test_nvme_flush_timeout_is_minus_one, TEST_CAT_STORAGE);
    test_suite_register_cat("nvme: a gate timeout fails without poisoning the queue",
                            test_nvme_gate_timeout_does_not_poison, TEST_CAT_STORAGE);
    test_suite_register_cat("nvme: controller count + namespace geometry",
                            test_nvme_count_and_geometry, TEST_CAT_STORAGE);
}

#endif /* KERNEL_TESTS */
