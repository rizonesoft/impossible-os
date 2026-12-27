/* ============================================================================
 * test_storage.c -- Storage driver unit tests (AHCI, VirtIO-blk)
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/scratch.h"
#include "kernel/test/test.h"
#include "kernel/test/klog_suppress.h"
#include "kernel/drivers/ahci.h"
#include "kernel/sched/event.h"
#include "kernel/time/mono_clock.h"
#include "kernel/timer.h"
#include "kernel/mm/kimage.h"   /* MM_DMA_INVALID */
#include "kernel/drivers/ahci_internal.h"  /* NCQ completion helpers under test */
#include "kernel/drivers/virtio_blk.h"
#include "kernel/drivers/virtio/virtio.h"
#include "kernel/drivers/virtio/blk_internal.h"   /* virtio_blk_fence */
#include "libc/string.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/mm/memmap.h"
#include "kernel/grow_table.h"
#include "kernel/drivers/blkdev.h"
#include "kernel/drivers/ata.h"
#include "kernel/sched/sched.h"
#include "registry.h"
#include "kernel/sched/task.h"
#include "kernel/fs/partition.h"
#include "kernel/fs/mbr.h"

/* ---- AHCI sector 0 read ---- */

static void test_ahci_read(void)
{
    if (!ahci_present()) {
        TEST_SKIP("no AHCI controller");
        return;
    }

    /* One logical sector, in a heap buffer as every filesystem caller
     * passes: a 4 KiB-sector disk transfers 4096 bytes. */
    uint32_t ss = ahci_sector_size(0);
    if (ss == 0 || ss > 4096u) {
        TEST_SKIP("AHCI port 0 sector size outside 512..4096");
        return;
    }
    TEST_SCRATCH_KBUF(ahci_mem, 4096u);
    uint8_t *buf = (uint8_t *)ahci_mem;
    for (uint32_t i = 0; i < 4096u; i++) buf[i] = 0;

    int rc = ahci_read(0, 0, 1, buf);
    TEST_ASSERT(rc == 0, "AHCI sector 0 read succeeds");
}

/* ---- VirtIO-blk sector 0 read ---- */

static void test_virtio_read(void)
{
    if (!virtio_blk_present()) {
        TEST_SKIP("no VirtIO-blk device");
        return;
    }

    /* One logical block, in a heap buffer as every filesystem caller passes
     * (the DMA-address model for other memory is 02-kernel-core TODO-33's). */
    if (virtio_blk_sectors_per_block() * 512u > 4096u) {
        TEST_SKIP("VirtIO-blk logical block larger than 4 KiB");
        return;
    }
    TEST_SCRATCH_KBUF(blk_mem, 4096u);
    uint8_t *buf = (uint8_t *)blk_mem;
    for (uint32_t i = 0; i < 4096u; i++) buf[i] = 0;

    int rc = virtio_blk_read(0, 1, buf);
    TEST_ASSERT(rc == 0, "VirtIO-blk block 0 read succeeds");
}

/* ---- Registration ---- */

/* ATAPI capacity outcome -> usable: an empty, spinning-up or swapped drive is
 * healthy; a hardware, sense, transport or command failure is not. */
/* Which live links count as attempted AHCI storage devices: an enclosure
 * bridge must not turn a clean boot into DEGRADED. */
static void test_ahci_link_storage_attempt(void)
{
    TEST_ASSERT_EQ(ahci_link_is_storage_attempt(AHCI_SSTS_DET_OK, AHCI_SIG_ATA),
                   1, "SATA disk on a live link is an attempt");
    TEST_ASSERT_EQ(ahci_link_is_storage_attempt(AHCI_SSTS_DET_OK, AHCI_SIG_ATAPI),
                   1, "ATAPI device on a live link is an attempt");
    TEST_ASSERT_EQ(ahci_link_is_storage_attempt(AHCI_SSTS_DET_OK, AHCI_SIG_PM),
                   1, "port multiplier is an attempt (drives behind it)");
    TEST_ASSERT_EQ(ahci_link_is_storage_attempt(AHCI_SSTS_DET_OK | 0x100u,
                                                AHCI_SIG_ATA),
                   1, "IPM bits above DET do not hide a link");
    TEST_ASSERT_EQ(ahci_link_is_storage_attempt(AHCI_SSTS_DET_OK, AHCI_SIG_SEMB),
                   0, "enclosure bridge is not a storage attempt");
    TEST_ASSERT_EQ(ahci_link_is_storage_attempt(0x1u, AHCI_SIG_ATA),
                   0, "device without PHY link is not an attempt");
    TEST_ASSERT_EQ(ahci_link_is_storage_attempt(0u, 0xFFFFFFFFu),
                   0, "empty port is not an attempt");
}

static void test_atapi_capacity_usable(void)
{
    TEST_ASSERT_EQ(atapi_capacity_rc_usable(0), 1, "capacity read -> usable");
    TEST_ASSERT_EQ(atapi_capacity_rc_usable(ATAPI_ERR_NOMEDIUM), 1,
                   "no medium -> usable");
    TEST_ASSERT_EQ(atapi_capacity_rc_usable(ATAPI_ERR_BECOMING), 1,
                   "becoming ready -> usable");
    TEST_ASSERT_EQ(atapi_capacity_rc_usable(ATAPI_ERR_MEDIACHANGE), 1,
                   "media change -> usable");
    TEST_ASSERT_EQ(atapi_capacity_rc_usable(ATAPI_ERR_IO), 0,
                   "hardware error -> unusable");
    TEST_ASSERT_EQ(atapi_capacity_rc_usable(ATAPI_ERR_SENSE_FAIL), 0,
                   "sense failure -> unusable");
    TEST_ASSERT_EQ(atapi_capacity_rc_usable(-1), 0, "transport failure -> unusable");
    TEST_ASSERT_EQ(atapi_capacity_rc_usable(ATAPI_ERR_NOT_ISSUED), 0, "a command never issued -> unusable");
    /* A failed command is never success, whatever the sense says. */
    TEST_ASSERT_EQ(atapi_failure_rc(-1, ATAPI_OK), ATAPI_ERR_IO, "failed read with NO SENSE is an I/O error");
    TEST_ASSERT_EQ(atapi_failure_rc(-1, ATAPI_ERR_NOMEDIUM), ATAPI_ERR_NOMEDIUM, "the sense code is kept");
    TEST_ASSERT_EQ(atapi_failure_rc(ATAPI_ERR_NOT_ISSUED, ATAPI_OK), ATAPI_ERR_NOT_ISSUED,
                   "a refused buffer is reported as not issued");
    TEST_ASSERT_EQ(atapi_issue_wants_sense(-1), 1, "a task-file error asks the drive for sense");
    TEST_ASSERT_EQ(atapi_issue_wants_sense(ATAPI_ERR_TIMEOUT), 0,
                   "a timeout does not: the reset lost the sense, and asking would cost a second timeout");
    TEST_ASSERT_EQ(atapi_issue_wants_sense(ATAPI_ERR_NOT_ISSUED), 0, "nor does a command never issued");
    TEST_ASSERT_EQ(atapi_failure_rc(ATAPI_ERR_TIMEOUT, ATAPI_OK), ATAPI_ERR_TIMEOUT,
                   "a timeout is reported as a timeout");
    TEST_ASSERT_EQ(atapi_capacity_rc_usable(ATAPI_ERR_TIMEOUT), 0, "a drive that timed out -> unusable");
    TEST_ASSERT_EQ(atapi_capacity_rc_usable(ATAPI_ERR_INVALID), 0,
                   "invalid command -> unusable");
}

/* Fill a port slot the way port_init does: raw allocations, with the DMA
 * pointers rounded up inside them so they differ from the allocation bases.
 * Allocates `tables` of the 32 command tables (a partial port). Returns 1 on
 * success. */
static int ahci_fixture_fill(struct ahci_port *p, int tables)
{
    int i;

    for (i = 0; i < (int)sizeof *p; i++)
        ((uint8_t *)p)[i] = 0;
    p->active = 1;
    p->cmdlist_raw = kmalloc(1024 + 1024);
    p->fis_raw = kmalloc(256 + 256);
    if (!p->cmdlist_raw || !p->fis_raw)
        return 0;
    p->cmdlist = (struct ahci_cmd_header *)
        (((uintptr_t)p->cmdlist_raw + 1024) & ~(uintptr_t)1023);
    p->fis_base = (void *)(((uintptr_t)p->fis_raw + 256) & ~(uintptr_t)255);
    for (i = 0; i < tables; i++) {
        p->cmdtbl_raw[i] = kmalloc(256 + 128);
        if (!p->cmdtbl_raw[i])
            return 0;
        p->cmdtbl[i] = (struct ahci_cmd_tbl *)
            (((uintptr_t)p->cmdtbl_raw[i] + 128) & ~(uintptr_t)127);
    }
    return 1;
}

static int ahci_slot_clear(const struct ahci_port *p)
{
    int i;

    if (p->cmdlist_raw || p->cmdlist || p->fis_raw || p->fis_base)
        return 0;
    for (i = 0; i < 32; i++)
        if (p->cmdtbl_raw[i] || p->cmdtbl[i])
            return 0;
    return 1;
}

/* A rejected port's buffers are freed through their allocation BASES (the
 * aligned DMA pointers are interior and distinct), and the slot is cleared.
 * The leak column fails the test if a base is not freed; freeing an interior
 * pointer is not a valid kfree. Buffers a still-running engine owns are kept
 * allocated, and a later port reusing the slot cannot free them. */
static void test_ahci_port_release_frees(void)
{
    static struct ahci_port p;
    void *held_list, *held_fis, *held_tbl[32];
    uint64_t used0, used1;
    int i;

    TEST_ASSERT(ahci_fixture_fill(&p, 32), "fixture buffers allocated");
    TEST_ASSERT(p.cmdlist != (void *)p.cmdlist_raw, "DMA pointer is interior");
    p.errors.cmd_failures = 1;
    p.retired = p.ncq_closed = 1;
    ahci_port_release(&p);   /* regs NULL: no device, buffers freed */
    for (i = 0; i < (int)sizeof(p) && ((const uint8_t *)&p)[i] == 0; i++) { }
    TEST_ASSERT_EQ(i, (int)sizeof(p), "the next port finds the slot as at boot: not retired, no error counts");
    TEST_ASSERT_EQ(p.active, 0, "released port is inactive");
    TEST_ASSERT(ahci_slot_clear(&p), "released slot is cleared");
    ahci_port_release(&p);   /* idempotent */
    TEST_ASSERT(ahci_slot_clear(&p), "second release is a no-op");

    /* Port A's engines did not stop: its buffers stay allocated, the slot
     * is cleared anyway. */
    TEST_ASSERT(ahci_fixture_fill(&p, 32), "port A buffers allocated");
    held_list = p.cmdlist_raw;
    held_fis = p.fis_raw;
    for (i = 0; i < 32; i++)
        held_tbl[i] = p.cmdtbl_raw[i];
    used0 = heap_get_used();
    ahci_port_drop_buffers(&p, 0);
    TEST_ASSERT_EQ(heap_get_used(), used0, "retained buffers are not freed");
    TEST_ASSERT(ahci_slot_clear(&p), "retained buffers leave the slot");

    /* Port B reuses the slot and fails part-way through allocation: its own
     * release frees exactly B's buffers and none of A's. */
    used1 = heap_get_used();
    p.cmdlist_raw = kmalloc(1024 + 1024);
    p.cmdlist = (struct ahci_cmd_header *)p.cmdlist_raw;
    TEST_ASSERT_NOT_NULL(p.cmdlist_raw, "port B partial allocation");
    ahci_port_release(&p);
    TEST_ASSERT_EQ(heap_get_used(), used1, "B's release frees only B's buffer");
    TEST_ASSERT(ahci_slot_clear(&p), "slot clear after B");

    kfree(held_list);
    kfree(held_fis);
    for (i = 0; i < 32; i++)
        kfree(held_tbl[i]);
}

/* NCQ completion is read from the HBA, not inferred from an interrupt.
 * Before 2026-11-11 the sync wait trusted only the ISR's bit, so a panic owner
 * on an AP (its MSI aimed at the parked BSP) timed out three times and
 * disabled NCQ while writing the crash dump. */
static void test_ahci_ncq_tag_hw_state(void)
{
    const uint32_t bit = 1u << 5;

    TEST_ASSERT_EQ(ahci_ncq_tag_hw_state(bit, 0u, 0u, bit), 0,
                   "a tag still in PxSACT is outstanding");
    TEST_ASSERT_EQ(ahci_ncq_tag_hw_state(0u, bit, 0u, bit), 0,
                   "a tag still in PxCI is outstanding");
    TEST_ASSERT_EQ(ahci_ncq_tag_hw_state(~bit, ~bit, 0u, bit), 1,
                   "gone from both, other tags busy: finished, theirs untouched");
    TEST_ASSERT_EQ(ahci_ncq_tag_hw_state(0u, 0u, AHCI_PxIS_SDBS, bit), 1,
                   "gone from both with only SDBS raised: finished OK");
    TEST_ASSERT_EQ(ahci_ncq_tag_hw_state(0u, 0u, AHCI_PxIS_TFES, bit), -1,
                   "gone from both under a task file error: failed");
    /* Every bit the ISR treats as fatal, one at a time: the poller must never
     * call success what the ISR would have recorded as a failure. */
    TEST_ASSERT_EQ(ahci_ncq_tag_hw_state(0u, 0u, AHCI_PxIS_HBFS, bit), -1,
                   "a host bus fatal error fails the tag");
    TEST_ASSERT_EQ(ahci_ncq_tag_hw_state(0u, 0u, AHCI_PxIS_HBDS, bit), -1,
                   "a host bus data error fails the tag");
    TEST_ASSERT_EQ(ahci_ncq_tag_hw_state(0u, 0u, AHCI_PxIS_IFS, bit), -1,
                   "an interface fatal error fails the tag");
    TEST_ASSERT_EQ(ahci_ncq_tag_hw_state(0u, 0u, AHCI_PxIS_INFS | AHCI_PxIS_OFS, bit), 1,
                   "non-fatal errors alone leave a finished tag a success, as the ISR does");
}

/* A tag completes ONCE however the ISR and the waiter race: the claim returns
 * only the pending bits this caller cleared. */
static void test_ahci_tags_claim_once(void)
{
    static struct ahci_port p;   /* static: the port struct is large for a stack */

    ahci_memset(&p, 0, sizeof p);
    p.tags_pending = (1u << 2) | (1u << 7);
    TEST_ASSERT_EQ(ahci_tags_claim(&p, 1u << 7), 1u << 7, "the first claim of tag 7 owns it");
    TEST_ASSERT_EQ(ahci_tags_claim(&p, 1u << 7), 0u, "a second claim of tag 7 owns nothing");
    TEST_ASSERT_EQ(p.tags_pending, 1u << 2, "tag 2 is still pending");
    TEST_ASSERT_EQ(ahci_tags_claim(&p, ~(1u << 2)), 0u,
                   "an SDB claim over SACT=tag 2 takes nothing more");
    TEST_ASSERT_EQ(ahci_tags_claim(&p, 0xFFFFFFFFu), 1u << 2, "a fatal-error sweep takes the rest");
    ahci_tags_complete(&p, 1u << 2);
    TEST_ASSERT_EQ(p.tags_completed, 1u << 2, "completion sets exactly the claimed bit");
}

/* Async completions are detached under the completion lock and run after it:
 * after the unlock a waiter may reissue the tag, so the slots must already be
 * empty and nothing may read them again. Each callback runs exactly once. */
static int s_cb_calls;
static int s_cb_last_status;
static void test_ahci_cb(int port, int tag, int status, void *ctx)
{
    (void)port; (void)tag; (void)ctx;
    s_cb_calls++;
    s_cb_last_status = status;
}

static void test_ahci_tags_detach_then_run(void)
{
    static struct ahci_port p;
    static struct ahci_tag_done done[32];

    ahci_memset(&p, 0, sizeof p);
    p.tag_callbacks[3] = test_ahci_cb;
    p.tag_status[3] = 0;
    p.tag_callbacks[9] = test_ahci_cb;   /* not claimed: must be left alone */
    s_cb_calls = 0;
    ahci_tags_detach(&p, 1u << 3, 1, done);
    TEST_ASSERT(p.tag_callbacks[3] == (ahci_callback_t)0,
                "the claimed tag's slot is empty before the lock is released");
    TEST_ASSERT(p.tag_callbacks[9] == test_ahci_cb, "an unclaimed tag's callback is untouched");
    TEST_ASSERT_EQ(s_cb_calls, 0, "nothing runs under the lock");
    p.tag_callbacks[3] = test_ahci_cb;   /* a reissue after the unlock */
    ahci_tags_run(0, done);
    TEST_ASSERT_EQ(s_cb_calls, 1, "the captured callback runs once");
    TEST_ASSERT_EQ(s_cb_last_status, -1, "with the failure the claim recorded");
    TEST_ASSERT(p.tag_callbacks[3] == test_ahci_cb, "and the reissued request's slot is not touched");
}

/* The completion lock refuses, rather than spins on, a holder on this same
 * CPU: an NMI that lands inside the section and writes the crash dump through
 * this driver must not wait forever on the code it interrupted. */
static void test_ahci_tag_lock_refuses_own_cpu(void)
{
    static struct ahci_port p;
    uint64_t flags, inner;

    ahci_memset(&p, 0, sizeof p);
    TEST_ASSERT_EQ(ahci_tag_lock(&p, &flags), 1, "a free completion lock is taken");
    TEST_ASSERT_EQ(p.tag_owner, ahci_tag_owner_id(), "the lock word names this CPU");
    TEST_ASSERT_EQ(ahci_tag_lock(&p, &inner), 0, "re-entry on the holder's CPU is refused, not spun on");
    TEST_ASSERT_EQ(p.tag_owner, ahci_tag_owner_id(), "a refusal leaves the holder's lock intact");
    ahci_tag_unlock(&p, flags);
    TEST_ASSERT_EQ(p.tag_owner, 0u, "unlock frees the lock word");
    TEST_ASSERT_EQ(ahci_tag_lock(&p, &flags), 1, "and it is taken again");
    ahci_tag_unlock(&p, flags);
}

/* COMRESET decides "device present" from PxSSTS.DET, not from its loop
 * counter: the old `while (wait--)` left `wait` at UINT32_MAX when the bound ran
 * out, so its `wait == 0` test reported a missing device as present. Run against
 * a plain memory block standing in for the port registers. */
static void test_ahci_comreset_reports_missing_device(void)
{
    static uint32_t regs[0x80 / 4];

    ahci_memset(regs, 0, sizeof regs);
    TEST_ASSERT_EQ(port_comreset_regs((volatile uint8_t *)regs), -1,
                   "no device on the link (DET=0) after COMRESET reports -1");
    ahci_memset(regs, 0, sizeof regs);
    regs[AHCI_PxSSTS / 4] = AHCI_SSTS_DET_OK;
    TEST_ASSERT_EQ(port_comreset_regs((volatile uint8_t *)regs), 0,
                   "a device on the link (DET=3) with BSY clear reports 0");
}

/* A legacy slot poll OBSERVES completion: a command that never leaves PxCI is a
 * timeout (not success, which an exhausted `while (n--)` counter once implied),
 * TFD.ERR is an error, and a cleared slot is done. */
static void test_ahci_poll_slot_reports_timeout(void)
{
    static uint32_t regs[0x80 / 4];

    ahci_memset(regs, 0, sizeof regs);
    regs[AHCI_PxCI / 4] = 1U << 3;
    TEST_ASSERT_EQ(ahci_poll_slot((volatile uint8_t *)regs, 3, 1000), AHCI_POLL_TIMEOUT,
                   "a slot that stays set with TFD.ERR clear times out");
    TEST_ASSERT_EQ(ahci_poll_slot((volatile uint8_t *)regs, 2, 1000), AHCI_POLL_DONE,
                   "another slot's bit does not hold this one");
    regs[AHCI_PxTFD / 4] = AHCI_PxTFD_ERR;
    TEST_ASSERT_EQ(ahci_poll_slot((volatile uint8_t *)regs, 3, 1000), AHCI_POLL_ERR,
                   "TFD.ERR with the slot still set is an error");
    regs[AHCI_PxCI / 4] = 0;
    TEST_ASSERT_EQ(ahci_poll_slot((volatile uint8_t *)regs, 3, 1000), AHCI_POLL_DONE,
                   "a cleared slot is done");
    TEST_ASSERT_EQ(ahci_poll_slot((volatile uint8_t *)regs, 3, 0), AHCI_POLL_TIMEOUT,
                   "a zero budget observes nothing and times out");
}

/* An ATAPI wait takes the slot as its authority: a port event that keeps
 * firing (a link change, a stale signal) while PxCI stays set is no completion,
 * and the wait ends at its deadline as a timeout. */
static void test_atapi_wait_slot_event_is_wakeup(void)
{
    static uint32_t regs[0x80 / 4];
    static struct ahci_port port;
    int saved = use_events;

    ahci_memset(regs, 0, sizeof regs);
    ahci_memset(&port, 0, sizeof port);
    port.regs = (volatile uint8_t *)regs;
    event_init(&port.completion, "atapi_test", EVENT_MANUAL_RESET, 1);
    use_events = 1;
    regs[AHCI_PxCI / 4] = 1U << 4;
    TEST_ASSERT_EQ(atapi_wait_slot(&port, 4, 30), AHCI_POLL_TIMEOUT,
                   "a signalled event with the slot still set times out");
    regs[AHCI_PxCI / 4] = 0;
    TEST_ASSERT_EQ(atapi_wait_slot(&port, 4, 30), AHCI_POLL_DONE, "a cleared slot is done");
    regs[AHCI_PxCI / 4] = 1U << 4;
    regs[AHCI_PxTFD / 4] = AHCI_PxTFD_ERR;
    TEST_ASSERT_EQ(atapi_wait_slot(&port, 4, 30), AHCI_POLL_TIMEOUT,
                   "a stale TFD.ERR (the previous command's) is not this command's error");
    regs[AHCI_PxIS / 4] = AHCI_PxIS_TFES;
    TEST_ASSERT_EQ(atapi_wait_slot(&port, 4, 30), AHCI_POLL_ERR, "PxIS.TFES is an error");
    regs[AHCI_PxIS / 4] = 0;
    TEST_ASSERT_EQ(ahci_slot_state(&port, 4), AHCI_POLL_TIMEOUT,
                   "a port never armed has no latched error");
    ahci_slot_arm(&port);
    TEST_ASSERT_EQ(regs[AHCI_PxIS / 4], AHCI_PxIS_TFES, "arming writes 1 to clear PxIS.TFES");
    regs[AHCI_PxIS / 4] = 0;   /* what the write-1-to-clear leaves on an HBA */
    TEST_ASSERT_EQ(ahci_slot_state(&port, 4), AHCI_POLL_TIMEOUT, "the armed slot is running");
    regs[AHCI_PxIS / 4] = AHCI_PxIS_TFES;   /* the device fails the command */
    TEST_ASSERT_EQ(ahci_isr_take_pxis(&port), AHCI_PxIS_TFES, "the ISR samples TFES");
    TEST_ASSERT_EQ(port.tfes_latch, 1u, "and latches it for the waiter");
    regs[AHCI_PxIS / 4] = 0;   /* what its write-1-to-clear leaves */
    TEST_ASSERT_EQ(ahci_slot_state(&port, 4), AHCI_POLL_ERR,
                   "a TFES the ISR acknowledged and latched is the command's error");
    ahci_slot_arm(&port);
    regs[AHCI_PxIS / 4] = 0;
    TEST_ASSERT_EQ(port.tfes_latch, 0u, "the next arm clears the latch");
    TEST_ASSERT_EQ(port.tag_owner, 0u, "and releases the tag lock it took");
    TEST_ASSERT_EQ(ahci_slot_state(&port, 4), AHCI_POLL_TIMEOUT, "so the next command starts clean");

    /* Polled, the budget is time: a fast register does not cut it short. */
    use_events = 0;
    regs[AHCI_PxIS / 4] = 0;
    port.tfes_latch = 0;
    regs[AHCI_PxCI / 4] = 1U << 4;
    {
        uint64_t t0 = uptime_ns();

        TEST_ASSERT_EQ(atapi_wait_slot(&port, 4, 200), AHCI_POLL_TIMEOUT, "a polled slot still set times out");
        TEST_ASSERT_EQ(atapi_poll_expired(5, 1000, 2000, 30000000000ULL), 0,
                       "a moving clock with budget left keeps polling, however fast the register");
        TEST_ASSERT_EQ(atapi_poll_expired(5, 1000, 1000 + 30000000000ULL, 30000000000ULL), 1,
                       "a slow one ends at 30 s, after only a few reads");
        TEST_ASSERT_EQ(atapi_poll_expired(5, 1000, 1000, 30000000000ULL), 0, "a stopped clock keeps polling");
        TEST_ASSERT_EQ(atapi_poll_expired(30000000u, 1000, 1000, 30000000000ULL), 1,
                       "until the read bound, its only end");
        TEST_ASSERT_EQ(atapi_poll_expired(30000000u, 1000, 2000, 30000000000ULL), 1,
                       "a clock that ticked once and stalled still ends at the read bound");
        if (t0 != 0)
            TEST_ASSERT_EQ(uptime_ns() - t0 >= 200000000ULL, 1, "after its 200 ms, not after a read count");
    }
    use_events = saved;
}

/* A 256-sector optical read (512 KiB) into a buffer starting 2 bytes before
 * a 64 KiB boundary is one command: the ATAPI PRDs use the AHCI 4 MiB rule,
 * not the PCI IDE 64 KiB rule that made eight PRDs hold under 512 KiB. */
static void test_atapi_read_fits_prd_table(void)
{
    static struct ahci_cmd_tbl table;
    uint32_t bytes = 256u * 2048u;
    uintptr_t phys = pmm_alloc_contiguous(130);
    uint64_t start;

    if (!phys) {
        TEST_SKIP("no 520 KiB contiguous run for the PRD test");
        return;
    }
    start = (uint64_t)phys + 0xFFFEu - ((uint64_t)phys & 0xFFFFu);
    if (start + bytes > (uint64_t)phys + 130u * PMM_FRAME_SIZE)
        start -= 0x10000u;
    ahci_memset(&table, 0, sizeof table);
    TEST_ASSERT_EQ(ahci_prdt_fill(&table, mm_phys_to_hhdm(start), bytes, 1), 1,
                   "the whole read is one PRD, across the 64 KiB boundary");
    TEST_ASSERT_EQ(table.prdt[0].dba, (uint32_t)start, "at the buffer's bus address");
    TEST_ASSERT_EQ(table.prdt[0].dbc & 0x3FFFFFu, bytes - 1u, "for all 512 KiB");
    TEST_ASSERT_EQ(ahci_prdt_fill(&table, mm_phys_to_hhdm(start),
                                  ATAPI_READ_MAX_BYTES + 2u, 1), -1,
                   "a command past a full table is refused, so atapi_do_read splits there");
    pmm_free_contiguous(phys, 130);
}

/* A retired port (an engine that would not stop) issues nothing. */
static void test_ahci_retired_port_refuses(void)
{
    static uint32_t regs[0x80 / 4];
    static struct ahci_port port;

    ahci_memset(regs, 0, sizeof regs);
    ahci_memset(&port, 0, sizeof port);
    port.regs = (volatile uint8_t *)regs;
    port.retired = 1;
    TEST_ASSERT_EQ(port_issue_cmd(&port, 3), -1, "a retired port refuses the command");
    TEST_ASSERT_EQ(regs[AHCI_PxCI / 4], 0u, "without issuing it");
}

/* An issue drains the previous command's signal and evidence BEFORE it sets
 * PxCI, so nothing that arrives after the issue is thrown away as stale. */
static void test_ahci_issue_slot_order(void)
{
    static uint32_t regs[0x80 / 4];
    static struct ahci_port port;
    int saved = use_events;

    ahci_memset(regs, 0, sizeof regs);
    ahci_memset(&port, 0, sizeof port);
    port.regs = (volatile uint8_t *)regs;
    event_init(&port.completion, "ahci_test", EVENT_AUTO_RESET, 1);   /* the last command's signal */
    port.tfes_latch = 1;                                               /* and its error */
    use_events = 1;
    ahci_issue_slot(&port, 5);
    use_events = saved;
    TEST_ASSERT_EQ(event_is_set(&port.completion), 0, "the previous signal is drained");
    TEST_ASSERT_EQ(port.tfes_latch, 0u, "and its error evidence cleared");
    TEST_ASSERT_EQ(regs[AHCI_PxCI / 4], 1U << 5, "then the slot is issued");
    TEST_ASSERT_EQ(regs[AHCI_PxIS / 4], AHCI_PxIS_TFES, "after a write-1-to-clear of PxIS.TFES");
    regs[AHCI_PxIS / 4] = 0;   /* what that write does on the HBA; RAM keeps the 1 */
    TEST_ASSERT_EQ(ahci_slot_state(&port, 5), AHCI_POLL_TIMEOUT, "and reads as running, not failed");
    /* Another waiter took the signal first: the issue does not wait for one. */
    regs[AHCI_PxCI / 4] = 0;
    use_events = 1;
    ahci_issue_slot(&port, 6);
    use_events = saved;
    TEST_ASSERT_EQ(regs[AHCI_PxCI / 4], 1U << 6, "with no signal pending the slot is issued at once");
}

/* A legacy command woken while still running (a link-change wakeup) waits
 * out the rest of its deadline; it is not cut short into a poll. */
static void test_ahci_wakeup_keeps_deadline(void)
{
    static uint32_t regs[0x80 / 4];
    static struct ahci_port port;
    uint64_t t0;

    ahci_memset(regs, 0, sizeof regs);
    ahci_memset(&port, 0, sizeof port);
    port.regs = (volatile uint8_t *)regs;
    event_init(&port.completion, "ahci_test", EVENT_MANUAL_RESET, 1);   /* always awake */
    regs[AHCI_PxCI / 4] = 1U << 2;
    t0 = uptime_ns();
    TEST_ASSERT_EQ(ahci_wait_wakeups(&port, 2, 100), AHCI_POLL_TIMEOUT, "woken but still running is a timeout");
    if (t0 != 0)
        TEST_ASSERT_EQ(uptime_ns() - t0 >= 100000000ULL, 1, "only once its whole 100 ms has passed");
    regs[AHCI_PxCI / 4] = 0;
    TEST_ASSERT_EQ(ahci_wait_wakeups(&port, 2, 100), AHCI_POLL_DONE, "a cleared slot after a wakeup is done");
    regs[AHCI_PxCI / 4] = 1U << 2;
    regs[AHCI_PxTFD / 4] = AHCI_PxTFD_ERR;   /* the last command's status */
    TEST_ASSERT_EQ(ahci_wait_wakeups(&port, 2, 30), AHCI_POLL_TIMEOUT,
                   "a stale PxTFD.ERR does not fail a command still running");
    port.tfes_latch = 1;
    TEST_ASSERT_EQ(ahci_wait_wakeups(&port, 2, 100), AHCI_POLL_ERR, "the command's own TFES does");
    port.tfes_latch = 0;
    regs[AHCI_PxTFD / 4] = 0;
    event_init(&port.completion, "ahci_test", EVENT_MANUAL_RESET, 0);
    TEST_ASSERT_EQ(ahci_wait_wakeups(&port, 2, 20), AHCI_WAIT_NO_EVENT, "no wakeup at all is reported as such");
    /* One wakeup, then silence: the deadline ends it, with the slot's state,
     * not a fallback poll on a fresh budget. */
    event_init(&port.completion, "ahci_test", EVENT_AUTO_RESET, 1);
    t0 = uptime_ns();
    TEST_ASSERT_EQ(ahci_wait_wakeups(&port, 2, 50), AHCI_POLL_TIMEOUT, "one wakeup then silence is a timeout");
    if (t0 != 0)
        TEST_ASSERT_EQ(uptime_ns() - t0 >= 50000000ULL, 1, "at its deadline");
}

/* A stand-in for the device transfer: records each command and fills a
 * read with a pattern of its LBA, or checks a write carries it. */
static struct {
    uint32_t calls, sectors, misaligned, bad_write;
    uint64_t next_lba;
    int lba_gap, fua_seen;
} g_bounce_io;

static int bounce_test_io(struct ahci_port *p, uint64_t lba, uint32_t count,
                          void *buffer, int is_write, int fua)
{
    uint8_t *b = (uint8_t *)buffer;
    uint32_t i, bytes = count * p->sector_size;

    g_bounce_io.calls++;
    if (((uintptr_t)buffer & 1u) != 0)
        g_bounce_io.misaligned++;
    if (g_bounce_io.calls > 1 && lba != g_bounce_io.next_lba)
        g_bounce_io.lba_gap = 1;
    g_bounce_io.next_lba = lba + count;
    g_bounce_io.sectors += count;
    g_bounce_io.fua_seen |= fua;
    for (i = 0; i < bytes; i++) {
        uint8_t want = (uint8_t)(lba * 7u + i / p->sector_size * 7u + i);

        if (is_write) {
            if (b[i] != want)
                g_bounce_io.bad_write++;
        } else {
            b[i] = want;
        }
    }
    return 0;
}

static const uint8_t g_bounce_ro[1026] = { 1 };

/* An odd-addressed block buffer goes through an aligned bounce instead of
 * being refused (a PRD cannot name an odd address): the data arrives intact
 * across bounce chunks, a buffer the transfer may not store to is refused
 * before any I/O, a failed command leaves the caller's bytes alone, and the
 * bounce is given back. */
static void test_ahci_unaligned_read_bounces(void)
{
    static uint32_t regs[0x80 / 4];
    static struct ahci_port port;
    static uint8_t buf[AHCI_BOUNCE_BYTES + 4096 + 4];
    static struct ahci_cmd_header list[32];
    static struct ahci_cmd_tbl table;
    uint64_t before = pmm_get_free_frames();
    uint32_t sectors = AHCI_BOUNCE_BYTES / 512u + 8u, i, bad = 0;
    int k;

    ahci_memset(regs, 0, sizeof regs);
    ahci_memset(&port, 0, sizeof port);
    ahci_memset(buf, 0x5A, sizeof buf);
    port.regs = (volatile uint8_t *)regs;
    port.cmdlist = list;
    for (k = 0; k < 32; k++)
        port.cmdtbl[k] = &table;
    port.sector_size = 0;
    TEST_ASSERT_EQ(ahci_io_bounced(&port, ahci_rw_direct, 0, 2, buf + 1, 0, 0), -1,
                   "no sector size, no bounce");
    port.sector_size = 512;

    ahci_memset(&g_bounce_io, 0, sizeof g_bounce_io);
    TEST_ASSERT_EQ(ahci_io_bounced(&port, bounce_test_io, 100, sectors, buf + 1, 0, 0), 0,
                   "a read into buf + 1 across two bounce chunks succeeds");
    TEST_ASSERT_EQ(g_bounce_io.calls, 2u, "in two commands");
    TEST_ASSERT_EQ(g_bounce_io.sectors, sectors, "covering every sector");
    TEST_ASSERT_EQ(g_bounce_io.misaligned, 0u, "each into an aligned buffer");
    TEST_ASSERT_EQ(g_bounce_io.lba_gap, 0, "at successive LBAs");
    for (i = 0; i < sectors * 512u; i++)
        if (buf[1 + i] != (uint8_t)(100u * 7u + i / 512u * 7u + i))
            bad++;
    TEST_ASSERT_EQ(bad, 0u, "the caller gets the device's bytes");
    TEST_ASSERT_EQ(buf[0], 0x5A, "and the byte before stays");
    TEST_ASSERT_EQ(buf[1 + sectors * 512u], 0x5A, "and the byte after");

    ahci_memset(&g_bounce_io, 0, sizeof g_bounce_io);
    TEST_ASSERT_EQ(ahci_io_bounced(&port, bounce_test_io, 100, sectors, buf + 1, 1, 1), 0,
                   "writing the same bytes back with FUA succeeds");
    TEST_ASSERT_EQ(g_bounce_io.bad_write, 0u, "the device receives them unchanged");
    TEST_ASSERT_EQ(g_bounce_io.fua_seen, 1, "with FUA on each command");

    /* The request-sized run (two frames for 12 sectors) is refused: the
     * same request goes through a one-frame bounce, a frame's worth of
     * sectors (8) per command. */
    ahci_memset(buf, 0x5A, sizeof buf);
    ahci_memset(&g_bounce_io, 0, sizeof g_bounce_io);
    pmm_alloc_fail_next();
    TEST_ASSERT_EQ(ahci_io_bounced(&port, bounce_test_io, 100, 12, buf + 1, 0, 0), 0,
                   "with no two-frame run free, the read still succeeds");
    pmm_alloc_fail_countdown_clear();
    TEST_ASSERT_EQ(g_bounce_io.calls, 2u, "a whole frame per command, not a sector");
    TEST_ASSERT_EQ(g_bounce_io.sectors, 12u, "covering every sector");
    TEST_ASSERT_EQ(g_bounce_io.lba_gap, 0, "at successive LBAs");
    bad = 0;
    for (i = 0; i < 12u * 512u; i++)
        if (buf[1 + i] != (uint8_t)(100u * 7u + i / 512u * 7u + i))
            bad++;
    TEST_ASSERT_EQ(bad, 0u, "with the device's bytes");
    TEST_ASSERT_EQ(buf[1 + 12u * 512u], 0x5A, "and nothing past them");

    ahci_memset(&g_bounce_io, 0, sizeof g_bounce_io);
    TEST_KLOG_SUPPRESS("ahci");   /* the refusal below logs its reason */
    TEST_ASSERT_EQ(ahci_io_bounced(&port, bounce_test_io, 0, 2, (void *)(g_bounce_ro + 1), 0, 0), -1,
                   "a read into read-only memory is refused");
    TEST_ASSERT_EQ(g_bounce_io.calls, 0u, "before any command is issued");
    TEST_ASSERT_EQ(g_bounce_ro[1], 0u, "and its bytes are unchanged");
    TEST_ASSERT_EQ(ahci_io_bounced(&port, bounce_test_io, 0, 2, (void *)(g_bounce_ro + 1), 1, 0), 0,
                   "a write from it only needs it mapped");

    ahci_memset(buf, 0x5A, sizeof buf);
    port.retired = 1;   /* the real command is refused before it reaches the HBA */
    TEST_ASSERT_EQ(ahci_io_bounced(&port, ahci_rw_direct, 0, 2, buf + 1, 0, 0), -1,
                   "a refused command fails the read");
    TEST_ASSERT_EQ(buf[1], 0x5A, "and leaves the caller's bytes as they were");
    TEST_ASSERT_EQ(regs[AHCI_PxCI / 4], 0u, "nothing was issued");
    TEST_ASSERT_EQ(pmm_get_free_frames(), before, "every bounce is given back");
}

/* The legacy retry decision: only a stuck device (BSY/DRQ) with retries left
 * is recovered and reissued, and never under a panic, whose DMA-stop check must
 * see PxCI as the failure left it. */
static void test_ahci_issue_retry_decision(void)
{
    TEST_ASSERT_EQ(port_issue_should_retry(-1, 3, AHCI_PxTFD_BSY, 0), 1, "a stuck BSY device is retried");
    TEST_ASSERT_EQ(port_issue_should_retry(-1, 3, AHCI_PxTFD_DRQ, 0), 1, "and a stuck DRQ one");
    TEST_ASSERT_EQ(port_issue_should_retry(-1, 3, AHCI_PxTFD_BSY, 1), 0, "never under a panic");
    TEST_ASSERT_EQ(port_issue_should_retry(-1, 3, AHCI_PxTFD_ERR, 0), 0, "an error with the device idle is not");
    TEST_ASSERT_EQ(port_issue_should_retry(-1, 0, AHCI_PxTFD_BSY, 0), 0, "nor once retries run out");
    TEST_ASSERT_EQ(port_issue_should_retry(0, 3, AHCI_PxTFD_BSY, 0), 0, "nor a command that succeeded");
}

/* An HBA reset clears every port's PxSACT/PxCI. On an open port a cleared
 * register reads as completion, which is why the reset closes every port first:
 * on a closed one the same registers publish nothing. */
static void test_ahci_reset_closed_port_publishes_nothing(void)
{
    static struct ahci_port p;
    static uint32_t regs[0x80 / 4];
    uint32_t bit = 1U << 5;

    ahci_memset(&p, 0, sizeof p);
    ahci_memset(regs, 0, sizeof regs);   /* SACT = CI = IS = 0: what a reset leaves */
    p.regs = (volatile uint8_t *)regs;
    p.tags_pending = bit;
    TEST_ASSERT_EQ(ahci_ncq_poll_tag(&p, bit), NCQ_POLL_DONE,
                   "on an open port cleared registers complete the tag");
    TEST_ASSERT_EQ(p.tag_status[5], 0, "as a success");

    ahci_memset(&p, 0, sizeof p);
    p.regs = (volatile uint8_t *)regs;
    p.tags_pending = bit;
    ahci_port_close_for_reset(&p);
    TEST_ASSERT_EQ(p.ncq_closed, 1, "the reset closes the port");
    TEST_ASSERT_EQ(p.tag_owner, 0u, "and releases its completion lock");
    TEST_ASSERT_EQ(ahci_ncq_poll_tag(&p, bit), NCQ_POLL_PENDING,
                   "a closed port publishes nothing from the cleared registers");
    TEST_ASSERT_EQ(p.tags_completed & bit, 0u, "the tag is not completed");
    TEST_ASSERT_EQ(p.tags_pending & bit, bit, "and is still pending for recovery to fail");
}

/* A panic HBA reset voids legacy commands on both sides of it: one issued
 * after the generation was bumped (even before HR lands) is refused, one in
 * flight across the bump fails, and only a command that saw no reset stands. */
static void test_ahci_reset_voids_legacy_cmd(void)
{
    TEST_ASSERT_EQ(ahci_reset_voids_cmd(0, 0), 0, "no reset: the command stands");
    TEST_ASSERT_EQ(ahci_reset_voids_cmd(0, 1), 1, "a reset during the command fails it");
    TEST_ASSERT_EQ(ahci_reset_voids_cmd(1, 1), 1,
                   "issued after the bump but before HR: refused, not trusted");
    TEST_ASSERT_EQ(ahci_reset_voids_cmd(1, 2), 1, "and across a second reset");
}

/* Exactly one owner per recovery: a second failed waiter that enters
 * ncq_abort_port while the first is between its locked steps must find it owned
 * (and wait) rather than run a second stop/COMRESET/restart over it. */
static void test_ahci_recovery_single_owner(void)
{
    static struct ahci_port p;

    ahci_memset(&p, 0, sizeof p);
    TEST_ASSERT_EQ(ahci_recovery_claim(&p), 1, "the first failed waiter owns recovery");
    TEST_ASSERT_EQ(ahci_recovery_claim(&p), 0, "a second finds it owned and does not take it");
    TEST_ASSERT_EQ(p.ncq_recovering, 1, "and leaves the owner's flag set");
    ahci_recovery_end(&p);
    TEST_ASSERT_EQ(p.ncq_recovering, 0, "the owner ends it");
    TEST_ASSERT_EQ(ahci_recovery_claim(&p), 1, "the next failure can own a new recovery");
    ahci_recovery_end(&p);
}

/* ---- Registries grow past the old 1024 ceiling ---- */

static void test_grow_table_past_old_ceiling(void)
{
    struct grow_table t = GROW_TABLE_INIT(uint64_t);
    struct grow_table_prep p;
    uint32_t i, ok = 1;

    for (i = 0; i < 1500u; i++) {
        if (grow_table_prepare(&t, i, &p) != 0 || grow_table_install(&t, i, &p) != 0) {
            grow_table_release(&p);
            ok = 0;
            break;
        }
        grow_table_release(&p);
        *(uint64_t *)grow_table_at(&t, i) = 0x1000u + i;
    }
    TEST_ASSERT_EQ(ok, 1u, "1500 entries backed, past the old 1024 ceiling");
    if (!ok) {
        grow_table_destroy(&t);   /* never read entries that were not backed */
        return;
    }
    TEST_ASSERT_EQ(*(uint64_t *)grow_table_at(&t, 0u), 0x1000u, "the first entry kept its value");
    TEST_ASSERT_EQ(*(uint64_t *)grow_table_at(&t, 1499u), 0x1000u + 1499u,
                   "the last entry kept its value");
    TEST_ASSERT(grow_table_at(&t, 1500u * 2u) == (void *)0, "an index never backed reads NULL");
    TEST_ASSERT_EQ(grow_table_prepare(&t, GROW_TABLE_MAX, &p), -1, "an index past the space is refused");
    TEST_ASSERT(grow_table_at(&t, GROW_TABLE_MAX) == (void *)0, "a lookup past the space reads NULL");
    grow_table_destroy(&t);
    TEST_ASSERT(grow_table_at(&t, 0u) == (void *)0, "a destroyed table holds nothing");

    /* Two registrars prepare the last slot of a chunk; one installs it, and
     * the other then finds the next index, which starts a chunk nobody
     * prepared. Its install fails without that storage and succeeds once it
     * prepares for the index it now sees (blkdev_register's retry). */
    {
        struct grow_table r = GROW_TABLE_INIT(uint64_t);
        struct grow_table_prep a, b;
        uint32_t last = GROW_TABLE_CHUNK - 1u;

        for (i = 0; i < last; i++) {
            if (grow_table_prepare(&r, i, &a) != 0 || grow_table_install(&r, i, &a) != 0) {
                grow_table_release(&a);
                TEST_ASSERT(0, "setup: back the first chunk");
                grow_table_destroy(&r);
                return;
            }
            grow_table_release(&a);
        }
        (void)grow_table_prepare(&r, last, &a);
        (void)grow_table_prepare(&r, last, &b);
        TEST_ASSERT_EQ(grow_table_install(&r, last, &a), 0, "the first registrar takes the slot");
        grow_table_release(&a);
        TEST_ASSERT_EQ(grow_table_install(&r, last + 1u, &b), -1,
                       "a stale preparation cannot back the next chunk");
        grow_table_release(&b);
        TEST_ASSERT_EQ(grow_table_prepare(&r, last + 1u, &b), 0, "re-prepared for the index seen");
        TEST_ASSERT_EQ(grow_table_install(&r, last + 1u, &b), 0, "and the retry installs it");
        grow_table_release(&b);
        grow_table_destroy(&r);
    }
}

/* ---- A partition never has a write path its parent lacks ---- */

static int t_part_write(uint64_t lba, uint32_t count, const void *buf, void *data)
{
    (void)lba; (void)count; (void)buf; (void)data;
    return 0;
}

static void test_partition_child_read_only(void)
{
    struct blkdev parent = {0};

    parent.write = t_part_write;
    TEST_ASSERT_EQ(partition_child_read_only(&parent, 0), 0, "child of a writable disk is writable");
    TEST_ASSERT_EQ(partition_child_read_only(&parent, 1), 1, "child from a stale map is read-only");
    parent.write = (blkdev_write_fn)0;
    TEST_ASSERT_EQ(partition_child_read_only(&parent, 0), 1, "child of a write-less disk is read-only");
}

/* One PRD names at most 4 MiB (a 22-bit DBC), so a larger transfer takes
 * several, each describing its own slice of the buffer. */
static void test_ahci_prdt_splits_at_4mib(void)
{
    static struct ahci_cmd_tbl tbl;
    uint64_t frames = (AHCI_PRD_MAX_BYTES / 4096u) + 1u;
    uintptr_t run = pmm_alloc_contiguous_in(0x100000u, 0x100000000ULL, frames);
    const uint8_t *buf;
    int n;

    TEST_ASSERT_EQ(ahci_prdt_set(&tbl.prdt[0], &tbl, AHCI_PRD_MAX_BYTES + 1u, 0), -1,
                   "one PRD refuses more than 4 MiB");
    TEST_ASSERT_EQ(ahci_prdt_fill(&tbl, &tbl, (uint64_t)AHCI_MAX_PRDT * AHCI_PRD_MAX_BYTES + 2u, 0), -1,
                   "a transfer past every PRD is refused");
    TEST_ASSERT_EQ(ahci_prdt_fill(&tbl, &tbl, 0u, 0), -1, "an empty transfer is refused");
    if (!run) {
        TEST_SKIP("no 4 MiB + 4 KiB run below 4 GiB");
        return;
    }
    buf = (const uint8_t *)(uintptr_t)(run + MM_HHDM_BASE);
    n = ahci_prdt_fill(&tbl, buf, (uint64_t)AHCI_PRD_MAX_BYTES + 512u, 1);
    TEST_ASSERT_EQ(n, 2, "4 MiB + 512 takes two PRDs");
    TEST_ASSERT_EQ(tbl.prdt[0].dbc, AHCI_PRD_MAX_BYTES - 1u, "the first names 4 MiB");
    TEST_ASSERT_EQ(tbl.prdt[0].dba, (uint32_t)run, "from the buffer's base");
    TEST_ASSERT_EQ(tbl.prdt[1].dbc, 511u, "the second names the remaining 512 bytes");
    TEST_ASSERT_EQ(tbl.prdt[1].dba, (uint32_t)(run + AHCI_PRD_MAX_BYTES), "4 MiB further on");
    /* DBA bit 0 is reserved and DBC bit 0 must be 1: word aligned, whole words. */
    TEST_KLOG_EXPECT("ahci", "is not word aligned");
    TEST_ASSERT_EQ(ahci_prdt_set(&tbl.prdt[0], buf + 1, 512u, 1), -1, "an odd buffer address is refused");
    TEST_ASSERT_EQ(ahci_prdt_set(&tbl.prdt[0], buf, 511u, 1), -1, "an odd byte count is refused");
    TEST_ASSERT_EQ(ahci_prdt_set(&tbl.prdt[0], buf + 2, 512u, 1), 0, "a word-aligned buffer is accepted");
    /* A PRD encoded from an address already translated (the ATAPI walk). */
    TEST_ASSERT_EQ(ahci_prdt_set_bus(&tbl.prdt[1], 0x123400ull, 0x1000u), 0, "a bus address is encoded");
    TEST_ASSERT_EQ(tbl.prdt[1].dba, 0x123400u, "as given");
    TEST_ASSERT_EQ(tbl.prdt[1].dbc, 0xFFFu, "with its count");
    TEST_ASSERT_EQ(ahci_prdt_set_bus(&tbl.prdt[1], MM_DMA_INVALID, 512u), -1, "no bus address is refused");
    pmm_free_contiguous(run, frames);
}

static uint32_t s_stop_asked, s_stop_yes_at;

/* A device that stops at the s_stop_yes_at-th asking; 0 is never. */
static int stand_in_stop(void)
{
    return ++s_stop_asked == s_stop_yes_at;
}

/* The register blocks a VirtIO function names are its own claim: a looping
 * capability list ends, and a block is used only where its BAR holds all of it. */
static void test_virtio_untrusted_layout(void)
{
    const volatile uint16_t used = 7;
    uint8_t cfg[256];
    uint32_t steps = 0, seen = 0;
    uint8_t at = 0;
    struct virtqueue vq;
    uint64_t where = 0;
    struct virtio_pci_dev dev;

    memset(cfg, 0, sizeof(cfg));
    cfg[0x06] = 0x10;               /* status: there is a list */
    cfg[0x34] = 0x40;
    cfg[0x41] = 0x50;
    cfg[0x51] = 0x40;               /* and it loops */
    while (seen < 1000u && (at = virtio_test_cap_next(cfg, at, &steps)) != 0)
        seen++;
    TEST_ASSERT_EQ(seen, 48u, "a looping list ends");
    cfg[0x51] = 0x20;
    steps = 0;
    TEST_ASSERT_EQ(virtio_test_cap_next(cfg, 0x50, &steps), 0, "so does one that points into the header");
    cfg[0x06] = 0;
    TEST_ASSERT_EQ(virtio_test_cap_next(cfg, 0, &steps), 0, "no list bit, no list");

    TEST_ASSERT_EQ(virtio_test_bar_size(0xFFFFC00Cu, 0xFFFFFFFFu, 1), 0x4000ULL, "a 16 KiB BAR");
    TEST_ASSERT_EQ(virtio_test_bar_size(0xFF800000u, 0, 0), 0x800000ULL, "an 8 MiB BAR keeps its size");
    TEST_ASSERT_EQ(virtio_test_bar_size(0x0000000Cu, 0xFFFFFFFCu, 1), 0x400000000ULL, "a 16 GiB BAR");
    TEST_ASSERT_EQ(virtio_test_bar_size(0x0000000Cu, 0xFFFFFFFFu, 1), 0x100000000ULL, "a 4 GiB BAR");
    TEST_ASSERT_EQ(virtio_test_bar_size(0x0000000Cu, 0, 1), 0ULL, "a 64-bit BAR that is not there");
    TEST_ASSERT_EQ(virtio_test_bar_size(0, 0xFFFFFFFFu, 0), 0ULL, "a BAR that is not there");

    {
        /* A 64-bit BAR in registers 0 and 1, whose upper half looks like a
         * 32-bit BAR, then a 32-bit one. */
        static const uint32_t regs[6] = { 0xE000000Cu, 0x00001000u, 0xD0000000u, 0, 0, 0 };

        TEST_ASSERT_EQ(virtio_test_bar_is_upper(regs, 0), 0, "a 64-bit BAR starts at its own register");
        TEST_ASSERT_EQ(virtio_test_bar_is_upper(regs, 1), 1, "its upper half is not a BAR");
        TEST_ASSERT_EQ(virtio_test_bar_is_upper(regs, 2), 0, "the one after is");
    }

    TEST_ASSERT_EQ(virtio_test_bar_holds(0x4000, 0x3FF0, 16), 1, "a block ending with its BAR");
    TEST_ASSERT_EQ(virtio_test_bar_holds(0x4000, 0x3FF0, 17), 0, "one byte more is outside");
    TEST_ASSERT_EQ(virtio_test_bar_holds(0x4000, 0x4000, 1), 0, "a block after its BAR");
    TEST_ASSERT_EQ(virtio_test_bar_holds(0x4000, 0, 0), 0, "an empty block");

    memset(&dev, 0, sizeof(dev));
    dev.notify_len = 8;
    dev.notify_off_multiplier = 4;
    TEST_ASSERT_EQ(virtio_test_notify_at(&dev, 1, 4, &where), 1, "queue 1 rings inside");
    TEST_ASSERT_EQ(where, 4ULL, "at offset 4");
    TEST_ASSERT_EQ(virtio_test_notify_at(&dev, 2, 2, &where), 0, "queue 2 would ring outside");
    dev.notify_len = 0x400000;
    dev.notify_off_multiplier = 0x10000;
    TEST_ASSERT_EQ(virtio_test_notify_at(&dev, 63, 2, &where), 1, "a block past 1 MiB is whole");
    TEST_ASSERT_EQ(where, 0x3F0000ULL, "and its last queue rings there");
    dev.notify_off_multiplier = 0xFFFFFFFFu;
    TEST_ASSERT_EQ(virtio_test_notify_at(&dev, 0xFFFFu, 2, &where), 0, "a huge multiplier rings outside");

    /* When a device may no longer write into the memory it was given. */
    TEST_ASSERT_EQ(virtio_test_dma_stopped(0x0006, 0x0F), 0, "a live device that ignores its reset");
    TEST_ASSERT_EQ(virtio_test_dma_stopped(0x0006, 0), 1, "one that took it");
    TEST_ASSERT_EQ(virtio_test_dma_stopped(0x0002, 0x0F), 1, "one whose bus mastering is off");
    TEST_ASSERT_EQ(virtio_test_dma_stopped(0xFFFF, 0xFF), 1, "one that is gone");

    /* A timed-out request's memory goes back only when that is certain. */
    s_stop_asked = 0;
    s_stop_yes_at = 4;
    TEST_ASSERT_EQ(virtio_blk_fence(stand_in_stop, &used, 7), 1, "a device that stops late");
    TEST_ASSERT_EQ(s_stop_asked, 4u, "is asked until it does");
    s_stop_asked = 0;
    s_stop_yes_at = 0;
    TEST_ASSERT_EQ(virtio_blk_fence(stand_in_stop, &used, 7), 0, "one that never stops is not trusted");
    TEST_ASSERT(s_stop_asked >= 2u, "and was asked again");
    s_stop_asked = 0;
    TEST_ASSERT_EQ(virtio_blk_fence(stand_in_stop, &used, 6), 1, "unless it finished the request");
    TEST_ASSERT_EQ(s_stop_asked, 1u, "at once");

    memset(&vq, 0, sizeof(vq));
    virtq_free(&vq);                    /* a queue that has no ring */
    vq.size = 256;
    vq.desc = (struct virtq_desc *)pmm_alloc_run(2);
    if (vq.desc) {
        virtq_free(&vq);
        TEST_ASSERT(vq.desc == (struct virtq_desc *)0, "a ring is given back once");
    }
}

/* A status sequence the ATA completion check reads, one byte a call; the last
 * byte repeats. */
static const uint8_t *ata_fake_seq;
static uint32_t ata_fake_len, ata_fake_pos;

static uint8_t ata_fake_status(void)
{
    uint8_t st = ata_fake_seq[ata_fake_pos < ata_fake_len ? ata_fake_pos : ata_fake_len - 1u];

    ata_fake_pos++;
    return st;
}

static int ata_fake_result(const uint8_t *seq, uint32_t len)
{
    ata_fake_seq = seq;
    ata_fake_len = len;
    ata_fake_pos = 0;
    return ata_command_result(ata_fake_status, 0);
}

/* A cache flush or write that ends with ERR or DF set is a failure, not a
 * success because BSY cleared; and the ATA disk's block device carries a
 * flush, so a sync reaches the drive instead of reporting success unasked. */
static void test_ata_command_result_reads_errors(void)
{
    static const uint8_t ok[] = { 0x80, 0x80, 0x50 };       /* BSY, BSY, DRDY|DSC */
    static const uint8_t err[] = { 0x80, 0x51 };            /* BSY, DRDY|DSC|ERR */
    static const uint8_t fault[] = { 0x70 };                /* DRDY|DF|DSC */
    static const uint8_t stuck[] = { 0x80 };                /* BSY forever */
    static const uint8_t drq[] = { 0x58, 0x58, 0x50 };      /* DRDY|DSC|DRQ twice, then done */
    static const uint8_t drq_err[] = { 0x58, 0x51 };        /* still in the data phase, then ERR */
    static const uint8_t absent[] = { 0x00 };               /* no device answering */
    static const uint8_t gone[] = { 0x80, 0x58, 0x00 };     /* BSY, DRQ, then nobody */
    static const uint8_t drq_stuck[] = { 0x58 };            /* a data phase never finished */
    const struct blkdev *ata = blkdev_get("ata0");

    TEST_ASSERT_EQ(ata_fake_result(ok, 3), 0, "a command that ends clean succeeds");
    TEST_ASSERT_EQ(ata_fake_pos, 3u, "once BSY clears");
    TEST_ASSERT_EQ(ata_fake_result(err, 2), -1, "a command that ends with ERR fails");
    TEST_ASSERT_EQ(ata_fake_result(fault, 1), -1, "a drive fault fails");
    TEST_ASSERT_EQ(ata_fake_result(stuck, 1), -1, "a drive that stays busy times out");
    TEST_ASSERT_EQ(ata_fake_result(drq, 3), 0, "a drive still asking for data has not finished");
    TEST_ASSERT_EQ(ata_fake_pos, 3u, "the command ends once DRQ clears");
    TEST_ASSERT_EQ(ata_fake_result(drq_err, 2), -1, "an error after the data phase fails the command");
    TEST_ASSERT_EQ(ata_fake_result(absent, 1), -1, "a status of zero (no device) is not a completion");
    TEST_ASSERT_EQ(ata_fake_result(gone, 3), -1, "nor is zero after the busy and data phases");
    ata_fake_seq = drq_stuck; ata_fake_len = 1; ata_fake_pos = 0;
    TEST_ASSERT_EQ(ata_channel_idle(ata_fake_status, 0), -1,
                   "a channel left mid-transfer is not ready for the next command");
    ata_fake_seq = drq; ata_fake_len = 3; ata_fake_pos = 0;
    TEST_ASSERT_EQ(ata_channel_idle(ata_fake_status, 0), 0, "it is once DRQ clears");
    TEST_ASSERT_EQ(ata_fake_pos, 3u, "and not before");
    if (!ata)
        TEST_SKIP("no ata0 disk on this machine");
    else
        TEST_ASSERT(ata->flush != NULL, "the ata0 block device flushes the drive's cache");
}

/* A channel that never goes idle. A test that forces a drive present runs its
 * transfers against it, so no command or data reaches a real disk even if the
 * channel it meant to find held is free. */
static int s_ata_busy_commands;
static uint8_t ata_busy_port_in(uint16_t port)
{
    (void)port;
    return 0x80u;
}

static void ata_busy_port_out(uint16_t port, uint8_t val)
{
    (void)val;
    if (port == 0x1F7u)
        s_ata_busy_commands++;
}
/* The wait of a reset, measured or not as the test says and not as the machine
 * can: only test_ata_reset_keeps_the_standard_times depends on its counters. */
static int s_ata_stall_fails;
static uint32_t s_ata_stalls;
static int ata_fake_stall(uint32_t us)
{
    s_ata_stalls++;
    if (s_ata_stall_fails)
        return -1;
    (void)timer_stall_us(us);
    return 0;
}

static const struct ata_test_io s_ata_busy_io = { ata_busy_port_in, ata_busy_port_out, ata_fake_stall, 0, 0 };

/* Start a holder thread and wait for it to own the channel; its tid, or -1
 * with no thread left behind, on which the caller must stop. */
static int ata_hold_channel(uint32_t hold_ms)
{
    int tid = ata_test_holder_start(hold_ms);
    uint32_t spin;

    TEST_ASSERT(tid >= 0, "a holder thread starts");
    if (tid < 0)
        return -1;
    for (spin = 0; spin < 100000u && !ata_test_holder_holding(); spin++)
        yield();
    TEST_ASSERT(ata_test_holder_holding(), "and owns the channel");
    if (!ata_test_holder_holding()) {
        ata_test_holder_release();
        thread_join((uint32_t)tid);
        return -1;
    }
    return tid;
}

static void ata_unhold_channel(int tid)
{
    if (tid < 0)
        return;
    ata_test_holder_release();
    thread_join((uint32_t)tid);
}

/* A read, write or flush programs the shared task file only while it holds
 * the channel: with another transaction holding it, a flush waits and, past
 * its bound, fails without reaching a register. */
static void test_ata_channel_serializes(void)
{
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    uint32_t before, after, commands;
    uint8_t buf[512] = { 0 };
    int tid = ata_hold_channel(0);
    int flush, write, read, busy;

    if (tid < 0)
        return;
    TEST_KLOG_SUPPRESS("ata");      /* a reset logged to a disk would meet the stand-in */
    ata_test_set_io(&s_ata_busy_io);
    before = ata_test_channel(1, ATA_TEST_SKEW_NONE, 0);
    flush = ata_flush();
    write = ata_write_sectors(0x1000000u, 1, buf);
    read = ata_read_sectors(0x1000000u, 1, buf);
    after = ata_test_channel(1, ATA_TEST_SKEW_NONE, 0);
    ata_unhold_channel(tid);

    /* The channel free, as a failed holder would leave it: the write stops at
     * the stand-in and issues nothing. */
    s_ata_busy_commands = 0;
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 20u);
    busy = ata_write_sectors(0x1000000u, 1, buf);
    commands = (uint32_t)s_ata_busy_commands;
    ata_test_set_io((const struct ata_test_io *)0);     /* before an assertion logs to a disk */
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);

    TEST_ASSERT_EQ((uint64_t)(int64_t)flush, (uint64_t)(int64_t)-1, "a flush against a held channel fails");
    TEST_ASSERT_EQ((uint64_t)(int64_t)write, (uint64_t)(int64_t)-1, "a write against a held channel fails");
    TEST_ASSERT_EQ((uint64_t)(int64_t)read, (uint64_t)(int64_t)-1, "a read against a held channel fails");
    TEST_ASSERT_EQ((uint64_t)after, (uint64_t)before,
                   "no transaction reached the task file while another held the channel");
    TEST_ASSERT_EQ((uint64_t)(int64_t)busy, (uint64_t)(int64_t)-1,
                   "a write to a channel that never goes idle fails");
    TEST_ASSERT_EQ((uint64_t)commands, 0ull, "without issuing a command");
}

/* The wait for a busy channel is bounded by elapsed time, not by a count of
 * 1 ms sleeps that each last a whole timer tick: a 30 ms budget ends within
 * a few ticks of 30 ms, never at 30 ticks. */
static void test_ata_channel_wait_is_elapsed_time(void)
{
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    uint64_t t0, waited_ms;
    int tid;

    if (system_get_freq() == 0) {
        TEST_SKIP("no system timer running");
        return;
    }
    tid = ata_hold_channel(0);
    if (tid < 0)
        return;
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 30u);
    t0 = uptime_ns();
    TEST_ASSERT_EQ((uint64_t)(int64_t)ata_flush(), (uint64_t)(int64_t)-1, "a flush against a held channel times out");
    waited_ms = (uptime_ns() - t0) / 1000000ull;
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    ata_unhold_channel(tid);
    TEST_ASSERT(waited_ms >= 30u, "after the whole budget");
    TEST_ASSERT(waited_ms < 30u + 4u * (1000u / system_get_freq() + 1u),
                "and within a few timer ticks of it, not one tick per millisecond");
}

/* A holder that lets go only after the waiter's budget is spent: the waiter
 * gives up at its budget, and no transaction starts after the time its
 * caller was promised. */
static void test_ata_channel_late_release_times_out(void)
{
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    uint32_t before, after;
    int tid;

    if (system_get_freq() == 0) {
        TEST_SKIP("no system timer running");
        return;
    }
    tid = ata_hold_channel(60u);
    if (tid < 0)
        return;
    before = ata_test_channel(1, ATA_TEST_SKEW_NONE, 20u);
    TEST_ASSERT_EQ((uint64_t)(int64_t)ata_flush(), (uint64_t)(int64_t)-1,
                   "a flush whose budget ran out while it waited fails");
    after = ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    ata_unhold_channel(tid);
    TEST_ASSERT_EQ((uint64_t)after, (uint64_t)before, "and never reached the task file");
}

/* A holder that lets go in time, and a waiter preempted past its budget
 * after it took the channel: the budget is judged after the take, so it
 * gives the channel back and the transaction never starts. */
static void test_ata_channel_preempted_past_budget(void)
{
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    uint32_t before, after;
    int tid;

    if (system_get_freq() == 0) {
        TEST_SKIP("no system timer running");
        return;
    }
    tid = ata_hold_channel(5u);
    if (tid < 0)
        return;
    before = ata_test_channel(1, ATA_TEST_SKEW_AFTER, 200u);
    TEST_ASSERT_EQ((uint64_t)(int64_t)ata_flush(), (uint64_t)(int64_t)-1,
                   "a flush that took the channel past its budget fails");
    after = ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    ata_unhold_channel(tid);
    TEST_ASSERT_EQ((uint64_t)after, (uint64_t)before, "and never reached the task file");
    TEST_ASSERT_EQ((uint64_t)(int64_t)ata_test_channel_cycle(), 0ull, "and gave the channel back");
}

/* A caller preempted between sampling its start and taking the channel
 * finds it free past its budget: it gives the channel back and fails. */
static void test_ata_channel_first_cas_past_budget(void)
{
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    uint32_t before, after;

    if (system_get_freq() == 0) {
        TEST_SKIP("no system timer running");
        return;
    }
    before = ata_test_channel(1, ATA_TEST_SKEW_BEFORE, 20u);
    TEST_ASSERT_EQ((uint64_t)(int64_t)ata_flush(), (uint64_t)(int64_t)-1,
                   "a flush preempted past its budget before taking the channel fails");
    after = ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    TEST_ASSERT_EQ((uint64_t)after, (uint64_t)before, "and never reached the task file");
    TEST_ASSERT_EQ((uint64_t)(int64_t)ata_test_channel_cycle(), 0ull, "and gave the channel back");
}

/* A waiter above the owner's priority does not starve it: the owner, still
 * runnable mid-transfer, gets the waiter's priority, finishes and lets go, so
 * the waiter takes the channel long before its budget (performance pass 5 P2:
 * a polling waiter stayed runnable and held the one dispatching CPU). */
static void test_ata_channel_owner_not_starved(void)
{
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    uint64_t t0, waited_ms;
    int tid, rc;

    if (system_get_freq() == 0) {
        TEST_SKIP("no system timer running");
        return;
    }
    tid = ata_hold_channel(30u);
    if (tid < 0)
        return;
    TEST_ASSERT_EQ((uint64_t)(int64_t)sched_set_thread_priority(task_current()->pid, (uint32_t)tid,
                                                                SCHED_PRIO_LOWEST - 1u), 0ull,
                   "the owner drops below the waiter");
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 2000u);
    t0 = uptime_ns();
    rc = ata_test_channel_cycle();
    waited_ms = (uptime_ns() - t0) / 1000000ull;
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    ata_unhold_channel(tid);
    TEST_ASSERT_EQ((uint64_t)(int64_t)rc, 0ull, "the waiter takes the channel");
    TEST_ASSERT(waited_ms < 500u, "once the owner finishes, not at its budget");
}

/* A waiter with interrupts off, as a system call entered through INT 0x2E
 * runs, against an owner preempted mid-transfer: it blocks and lets the
 * owner finish, rather than polling a clock that does not advance while
 * interrupts are off on this CPU (performance pass 6 P1). */
static void test_ata_channel_irqs_off_waiter_blocks(void)
{
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    uint64_t flags;
    int tid, rc;

    if (system_get_freq() == 0) {
        TEST_SKIP("no system timer running");
        return;
    }
    tid = ata_hold_channel(30u);
    if (tid < 0)
        return;
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 2000u);
    flags = local_irq_save();
    rc = ata_test_channel_cycle();
    local_irq_restore(flags);
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    ata_unhold_channel(tid);
    TEST_ASSERT_EQ((uint64_t)(int64_t)rc, 0ull,
                   "a waiter with interrupts off takes the channel once its owner lets go");
}

static int s_ata_fake_commands;   /* writes of the command register */
static void ata_late_port_out(uint16_t port, uint8_t val)
{
    (void)val;
    if (port == 0x1F7u)
        s_ata_fake_commands++;
}

/* The boot probe, by what the status register always reads: a master that stays busy, never
 * offers its data or refuses may still be at work, so the slave gets no command. */
static uint8_t s_ata_probe_status;
static uint8_t ata_probe_port_in(uint16_t port)
{
    return port == 0x1F7u ? s_ata_probe_status : 0x00u;
}

static uint16_t ata_probe_word(uint16_t port)
{
    (void)port;
    return 1u;
}

static void test_ata_probe_leaves_a_failed_channel(void)
{
    static const struct ata_test_io io = { ata_probe_port_in, ata_late_port_out, 0, ata_probe_word, 0 };
    static const struct { uint8_t status; int commands; uint32_t answered; } rows[] = {
        { 0x80u, 1, 1u },       /* busy for good */
        { 0x40u, 1, 1u },       /* ready, the data phase never comes */
        { 0x41u, 1, 1u },       /* refused */
        { 0x48u, 1, 1u },       /* its data read, and still asking to be read */
        { 0x00u, 2, 0u },       /* nothing there: the slave is asked too */
    };
    uint32_t answered[sizeof(rows) / sizeof(rows[0])], i;
    int commands[sizeof(rows) / sizeof(rows[0])];

    TEST_KLOG_SUPPRESS("ata");
    ata_test_set_io(&io);
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        s_ata_probe_status = rows[i].status;
        s_ata_fake_commands = 0;
        answered[i] = ata_test_probe();
        commands[i] = s_ata_fake_commands;
    }
    ata_test_set_io((const struct ata_test_io *)0);     /* before an assertion logs to a disk */
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        TEST_ASSERT_EQ(answered[i], rows[i].answered, "drives that answered");
        TEST_ASSERT_EQ((uint64_t)(int64_t)commands[i], (uint64_t)(int64_t)rows[i].commands, "IDENTIFY commands");
    }
}

/* A disk that offers a sector to every command and then shows s_ata_end_status. */
static uint32_t s_ata_words;
static uint8_t s_ata_end_status;
static uint8_t ata_ending_port_in(uint16_t port)
{
    if (port != 0x1F7u)
        return 0x00u;
    if (s_ata_fake_commands == 0)
        return 0x40u;
    return s_ata_words < 256u ? 0x48u : s_ata_end_status;
}

static uint16_t ata_ending_word(uint16_t port)
{
    (void)port;
    s_ata_words++;
    return 0x5A5Au;
}

static void test_ata_read_counts_once_it_ended(void)
{
    static const struct ata_test_io io = { ata_ending_port_in, ata_late_port_out, 0, ata_ending_word, 0 };
    static const struct { uint8_t end; int rc; const char *what; } rows[] = {
        { 0x50u, 0, "a read that ended is good" },
        { 0xFFu, -1, "one whose disk went away is not" },
        { 0x51u, -1, "nor one that ended in an error" },
        { 0x70u, -1, "or a fault" },
        { 0x48u, -1, "or that still asks to be read" },
    };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    static uint8_t sector[512];
    uint32_t words[sizeof(rows) / sizeof(rows[0])], i;
    int rc[sizeof(rows) / sizeof(rows[0])];

    TEST_KLOG_SUPPRESS("ata");
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 40u);
        ata_test_set_io(&io);
        s_ata_words = 0;
        s_ata_fake_commands = 0;
        s_ata_end_status = rows[i].end;
        rc[i] = ata_read_sectors(0, 1, sector);
        words[i] = s_ata_words;
    }
    ata_test_set_io((const struct ata_test_io *)0);
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        TEST_ASSERT_EQ((uint64_t)(int64_t)rc[i], (uint64_t)(int64_t)rows[i].rc, rows[i].what);
        TEST_ASSERT_EQ(words[i], 256u, "its sector was read");
    }
}

/* A disk that hands out each word's own index, and notes the commands it got. */
static uint32_t s_ata_asked, s_ata_lba, s_ata_count, s_ata_lbas[4];
static uint8_t ata_serving_port_in(uint16_t port)
{
    if (port != 0x1F7u)
        return 0x00u;
    return s_ata_words < s_ata_asked * 256u ? 0x48u : 0x50u;
}

static void ata_serving_port_out(uint16_t port, uint8_t val)
{
    if (port == 0x1F2u)
        s_ata_count = val ? val : 256u;
    if (port == 0x1F3u)
        s_ata_lba = val;
    if (port == 0x1F4u)
        s_ata_lba |= (uint32_t)val << 8;
    if (port != 0x1F7u)
        return;
    s_ata_asked += s_ata_count;
    if (s_ata_fake_commands < 4)
        s_ata_lbas[s_ata_fake_commands] = s_ata_lba;
    s_ata_fake_commands++;
}

/* The w-th word of the transfer: no two in a command are alike, nor two at one place in two commands. */
static uint16_t ata_pattern(uint32_t w)
{
    return (uint16_t)(w + (w >> 16) * 257u);
}

static uint16_t ata_serving_word(uint16_t port)
{
    (void)port;
    return ata_pattern(s_ata_words++);
}

/* The same disk written to: it checks every word is the one due, and refuses the
 * command numbered s_ata_refused, 0 for none. */
static uint32_t s_ata_wrong, s_ata_flushes;
static int s_ata_refused;
static uint8_t ata_storing_port_in(uint16_t port)
{
    if (port == 0x1F7u && s_ata_refused != 0 && s_ata_fake_commands == s_ata_refused)
        return 0x51u;
    return ata_serving_port_in(port);
}

static void ata_storing_port_out(uint16_t port, uint8_t val)
{
    if (port == 0x1F7u && val == 0xE7u)
        s_ata_flushes++;
    else
        ata_serving_port_out(port, val);
}

static void ata_storing_word(uint16_t port, uint16_t val)
{
    (void)port;
    if (val != ata_pattern(s_ata_words))
        s_ata_wrong++;
    s_ata_words++;
}

/* A stand-in takes the channel ready, and the disk gets back the state it had. */
static void test_ata_stand_in_keeps_state(void)
{
    static const struct ata_test_io io = { ata_serving_port_in, ata_serving_port_out, 0, ata_serving_word, 0 };
    int real = ata_test_state(-1), owed, seen, back;

    for (owed = 0; owed < 4 && owed == real; owed++)
        ;
    (void)ata_test_state(owed);
    ata_test_set_io(&io);
    seen = ata_test_state(-1);
    ata_test_set_io((const struct ata_test_io *)0);
    back = ata_test_state(real);
    TEST_ASSERT_EQ((uint64_t)back, (uint64_t)owed, "a state the disk was left in outlives the stand-in");
    ata_test_set_io(&io);
    back = ata_test_state(-1);
    ata_test_set_io((const struct ata_test_io *)0);
    TEST_ASSERT_EQ((uint64_t)seen, (uint64_t)back, "which starts the same whatever that was");
}

static void test_ata_write_of_any_count(void)
{
    static const struct ata_test_io io = { ata_storing_port_in, ata_storing_port_out, 0, 0, ata_storing_word };
    static const struct { uint32_t count; int refused; int rc; int commands; uint32_t words; } rows[] = {
        { 255u, 0, 0, 1, 255u * 256u },
        { 256u, 0, 0, 1, 256u * 256u },
        { 264u, 0, 0, 2, 264u * 256u },
        { 520u, 2, -1, 2, 256u * 256u },    /* the second of three refused: the third is not sent */
    };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    uint16_t *buf = (uint16_t *)pmm_alloc_run(65u);     /* 520 sectors */
    uint32_t i, k, words, wrong, flushes, second;
    int rc, commands;

    TEST_ASSERT(buf != 0, "a buffer");
    if (!buf)
        return;
    for (k = 0; k < 520u * 256u; k++)
        buf[k] = ata_pattern(k);
    TEST_KLOG_SUPPRESS("ata");
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        s_ata_words = s_ata_asked = s_ata_wrong = s_ata_flushes = 0;
        s_ata_fake_commands = 0;
        s_ata_refused = rows[i].refused;
        (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 5000u);
        ata_test_set_io(&io);
        rc = ata_write(1000u, rows[i].count, buf);
        ata_test_set_io((const struct ata_test_io *)0);
        (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
        commands = s_ata_fake_commands;
        words = s_ata_words;
        wrong = s_ata_wrong;
        flushes = s_ata_flushes;
        second = s_ata_lbas[1];
        TEST_ASSERT_EQ((uint64_t)(int64_t)rc, (uint64_t)(int64_t)rows[i].rc, "a write says how it ended");
        TEST_ASSERT_EQ((uint64_t)(int64_t)commands, (uint64_t)(int64_t)rows[i].commands, "in 256 sectors a command");
        TEST_ASSERT_EQ(words, rows[i].words, "every word of the commands taken is sent");
        TEST_ASSERT_EQ(wrong, 0u, "each word in its place");
        TEST_ASSERT_EQ(flushes, words / 256u == rows[i].count ? (uint32_t)commands : 1u, "each command flushed");
        TEST_ASSERT(commands < 2 || second == 1256u, "the second where the first ended");
    }
    pmm_free_run(buf, 65u);
}

static void test_ata_read_of_any_count(void)
{
    static const struct ata_test_io io = { ata_serving_port_in, ata_serving_port_out, 0, ata_serving_word, 0 };
    static const struct { uint32_t count; int commands; } rows[] = { { 255u, 1 }, { 256u, 1 }, { 264u, 2 } };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    uint16_t *buf = (uint16_t *)pmm_alloc_run(33u);     /* 264 sectors */
    uint32_t i, k, wrong, asked, second;
    int rc, past, more, commands;

    TEST_ASSERT(buf != 0, "a buffer");
    if (!buf)
        return;
    TEST_KLOG_SUPPRESS("ata");
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        for (k = 0; k < 264u * 256u; k++)
            buf[k] = (uint16_t)~ata_pattern(k);
        s_ata_words = s_ata_asked = 0;
        s_ata_fake_commands = 0;
        (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 5000u);
        ata_test_set_io(&io);
        rc = ata_read(1000u, rows[i].count, buf);
        commands = s_ata_fake_commands;
        asked = s_ata_asked;
        second = s_ata_lbas[1];
        past = ata_read(0x0FFFFFFFu, 2u, buf);
        more = ata_read_sectors(1000u, 257u, buf);
        ata_test_set_io((const struct ata_test_io *)0);
        (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
        for (wrong = 0, k = 0; k < rows[i].count * 256u; k++)
            wrong += buf[k] != ata_pattern(k);
        TEST_ASSERT_EQ((uint64_t)(int64_t)rc, 0ull, "a read of any count succeeds");
        TEST_ASSERT_EQ(asked, rows[i].count, "after asking for all of it");
        TEST_ASSERT_EQ((uint64_t)(int64_t)commands, (uint64_t)(int64_t)rows[i].commands, "in 256 sectors a command");
        TEST_ASSERT(commands < 2 || second == 1256u, "the second where the first ended");
        TEST_ASSERT_EQ(wrong, 0u, "each word in its place");
        TEST_ASSERT_EQ((uint64_t)(int64_t)past, (uint64_t)(int64_t)-1, "one past the last LBA28 sector is refused");
        TEST_ASSERT_EQ((uint64_t)(int64_t)more, (uint64_t)(int64_t)-1, "and one command of 257 sectors");
    }
    pmm_free_run(buf, 33u);
}

/* What a disk that passed its reset leaves in the task file: diagnostic code 1
 * and the ATA signature. Any other port reads idle and ready. */
static uint8_t s_ata_fake_diag = 0x01u;
static uint8_t s_ata_fake_head = 0xA0u;            /* master, head 0, the two obsolete bits set */
static uint8_t ata_after_reset_in(uint16_t port)
{
    switch (port) {
    case 0x1F1u: return s_ata_fake_diag;
    case 0x1F2u:
    case 0x1F3u: return 0x01u;
    case 0x1F4u:
    case 0x1F5u: return 0x00u;
    case 0x1F6u: return s_ata_fake_head;
    default:     return 0x40u;
    }
}

/* A channel that is busy until reset and ready after it. */
static int s_ata_fake_was_reset;
static uint8_t ata_fake_port_in(uint16_t port)
{
    return s_ata_fake_was_reset ? ata_after_reset_in(port) : 0x80u;
}

static void ata_fake_port_out(uint16_t port, uint8_t val)
{
    (void)port;
    if (val == 0x04u)                               /* SRST in the device control register */
        s_ata_fake_was_reset = 1;
}

/* A flush that finds the channel busy resets it, completes, and logs the
 * reset only once the channel is given back: with live disk logging klog
 * takes a volume lock, and that lock's holder may be waiting for the channel
 * (performance pass 7 P2). */
static void test_ata_reset_logged_after_channel_given(void)
{
    static const struct ata_test_io io = { ata_fake_port_in, ata_fake_port_out, ata_fake_stall, 0, 0 };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    int rc, held;

    TEST_KLOG_SUPPRESS("ata");
    s_ata_fake_was_reset = 0;
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 200u);
    ata_test_set_io(&io);
    rc = ata_flush();
    held = ata_test_reset_logged_held();
    ata_test_set_io((const struct ata_test_io *)0);
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    TEST_ASSERT_EQ((uint64_t)(int64_t)rc, 0ull, "a flush on a channel left busy completes");
    TEST_ASSERT(s_ata_fake_was_reset, "after resetting the channel");
    TEST_ASSERT_EQ((uint64_t)(int64_t)held, 0ull, "and logs the reset with the channel given back");
}

/* A disk that never offers the data asked for: it may yet. Until a reset its status is s_ata_quiet. */
static uint8_t s_ata_quiet;
static uint32_t s_ata_quiet_resets;
static int s_ata_reset_at_command;
static void ata_quiet_port_out(uint16_t port, uint8_t val)
{
    if (port == 0x3F6u && (val & 0x04u))
        s_ata_quiet_resets++;
    if (port == 0x1F7u) {
        s_ata_fake_commands++;
        s_ata_reset_at_command = (int)s_ata_quiet_resets;
    }
}

static uint8_t ata_quiet_port_in(uint16_t port)
{
    if (port == 0x1F7u && s_ata_fake_commands == 1 && s_ata_quiet_resets == 0)
        return s_ata_quiet;
    return ata_after_reset_in(port);
}

static void ata_late_data(uint8_t quiet)
{
    static const struct ata_test_io io = { ata_quiet_port_in, ata_quiet_port_out, ata_fake_stall, 0, 0 };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    static uint8_t sector[512];
    int first, second;

    TEST_KLOG_SUPPRESS("ata");
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 200u);
    ata_test_set_io(&io);
    s_ata_fake_diag = 0x01u;
    s_ata_fake_head = 0xA0u;
    s_ata_fake_commands = 0;
    s_ata_quiet_resets = 0;
    s_ata_quiet = quiet;
    first = ata_read_sectors(0, 1, sector);
    s_ata_quiet = 0x40u;                            /* ready again, its data still to come */
    second = ata_flush();
    ata_test_set_io((const struct ata_test_io *)0);
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    TEST_ASSERT_EQ((uint64_t)(int64_t)first, (uint64_t)(int64_t)-1, "a read with no data fails");
    TEST_ASSERT_EQ((uint64_t)(int64_t)second, 0ull, "the next command runs");
    TEST_ASSERT_EQ((uint64_t)(int64_t)s_ata_fake_commands, 2ull, "each was sent once");
    TEST_ASSERT_EQ((uint64_t)(int64_t)s_ata_reset_at_command, 1ull, "after the channel was reset");
}

static void test_ata_late_data_answers_no_other_command(void)
{
    ata_late_data(0x40u);       /* ready all the while */
    ata_late_data(0x80u);       /* busy until the time ran out */
}

/* A disk that moves all the data of a command and then reads s_ata_quiet until it is reset. */
static uint32_t s_ata_unended_words;                /* of the first command, still to be moved */
static uint32_t s_ata_unended_reads;                /* of the status, before a reset */
static uint8_t ata_unended_port_in(uint16_t port)
{
    if (port != 0x1F7u || s_ata_fake_commands != 1 || s_ata_quiet_resets != 0)
        return ata_after_reset_in(port);
    s_ata_unended_reads++;
    return s_ata_unended_words ? 0x48u : s_ata_quiet;
}

static uint16_t ata_unended_word_in(uint16_t port)
{
    (void)port;
    s_ata_unended_words--;
    return 0;
}

static void ata_unended_word_out(uint16_t port, uint16_t val)
{
    (void)port;
    (void)val;
    s_ata_unended_words--;
}

/* What only a reset can end is reset by the next command at once. A write or a flush the disk is
 * still busy with is left to end: here it does, and no reset cuts it off. */
static void test_ata_unended_command(void)
{
    static const struct ata_test_io io = { ata_unended_port_in, ata_quiet_port_out, ata_fake_stall,
                                           ata_unended_word_in, ata_unended_word_out };
    static const struct { char op; uint8_t status; uint32_t resets, looks; } rows[] = {
        { 'r', 0x80u, 1u, 0u }, { 'r', 0x48u, 1u, 0u }, { 'w', 0x48u, 1u, 0u }, { 'f', 0x48u, 1u, 0u },
        /* An error with data still asked for: after the data, and ('e') in place of it. The second
         * look is for the log. */
        { 'r', 0x49u, 1u, 2u }, { 'w', 0x68u, 1u, 2u }, { 'f', 0x49u, 1u, 2u }, { 'e', 0x49u, 1u, 2u },
        { 'w', 0x80u, 0u, 0u }, { 'f', 0x80u, 0u, 0u }, { 'r', 0x41u, 0u, 0u }, { 'r', 0x49u, 0u, 0u },
        { 'e', 0x49u, 0u, 0u },
    };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    static uint8_t sector[512];
    uint32_t i, reads;
    int first, second;

    TEST_KLOG_SUPPRESS("ata");
    s_ata_fake_diag = 0x01u;
    s_ata_fake_head = 0xA0u;
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 100u);
        ata_test_set_io(&io);
        s_ata_fake_commands = 0;
        s_ata_quiet_resets = 0;
        s_ata_quiet = rows[i].status;
        s_ata_unended_words = rows[i].op == 'f' || rows[i].op == 'e' ? 0u : 256u;
        first = rows[i].op == 'r' || rows[i].op == 'e' ? ata_read_sectors(0, 1, sector)
              : rows[i].op == 'w' ? ata_write_sectors(0, 1, sector) : ata_flush();
        if (rows[i].resets == 0)
            s_ata_quiet = 0x40u;                    /* it ended after all */
        s_ata_unended_reads = 0;
        second = ata_flush();
        reads = s_ata_unended_reads;
        ata_test_set_io((const struct ata_test_io *)0);
        (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
        TEST_ASSERT_EQ((uint64_t)(int64_t)first, (uint64_t)(int64_t)-1, "a command that did not end fails");
        TEST_ASSERT_EQ((uint64_t)(int64_t)second, 0ull, "the next one runs");
        TEST_ASSERT_EQ(s_ata_quiet_resets, rows[i].resets, "after a reset only where nothing else ends it");
        TEST_ASSERT(rows[i].resets == 0 || reads == rows[i].looks, "and with no wait before that reset");
    }
}

/* A disk that reads 0 for s_ata_blank reads of the status once a sector has moved. */
static uint32_t s_ata_blank;
static uint32_t s_ata_blank_ms;                     /* how long such a read takes */
static uint8_t ata_gone_port_in(uint16_t port)
{
    if (port != 0x1F7u)
        return s_ata_blank ? 0x00u : ata_after_reset_in(port);
    s_ata_unended_reads++;
    if (s_ata_unended_words <= 256u && s_ata_blank) {
        uint64_t until = uptime_ns() + s_ata_blank_ms * 1000000ull;

        s_ata_blank--;
        while (uptime_ns() < until)
            ;
        return 0x00u;
    }
    return s_ata_unended_words && s_ata_fake_commands ? 0x48u : 0x40u;
}

/* A disk gone between two sectors is not waited for, and gets no other command. One that reads 0
 * in passing is still there, and is not given up when the time runs out on that read. */
static void test_ata_vanished_disk_is_not_waited_for(void)
{
    static const struct ata_test_io io = { ata_gone_port_in, ata_quiet_port_out, ata_fake_stall,
                                           ata_unended_word_in, ata_unended_word_out };
    static const struct { int write; uint32_t blank, ms; int rc; } rows[] = {
        { 0, 0xFFFFFFFFu, 0u, -1 }, { 1, 0xFFFFFFFFu, 0u, -1 }, { 0, 1u, 0u, 0 }, { 1, 1u, 0u, 0 },
        { 0, 1u, 120u, 0 }, { 1, 1u, 120u, 0 },
    };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    static uint8_t sectors[1024];
    uint32_t i, reads;
    int first, second, commands;

    TEST_KLOG_SUPPRESS("ata");
    s_ata_fake_diag = 0x01u;
    s_ata_fake_head = 0xA0u;
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 100u);
        ata_test_set_io(&io);
        s_ata_fake_commands = 0;
        s_ata_quiet_resets = 0;
        s_ata_unended_reads = 0;
        s_ata_unended_words = 512u;
        s_ata_blank = rows[i].blank;
        s_ata_blank_ms = rows[i].ms;
        first = rows[i].write ? ata_write_sectors(0, 2, sectors) : ata_read_sectors(0, 2, sectors);
        reads = s_ata_unended_reads;
        s_ata_fake_commands = 0;
        second = ata_flush();
        commands = s_ata_fake_commands;
        ata_test_set_io((const struct ata_test_io *)0);
        (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
        TEST_ASSERT_EQ((uint64_t)(int64_t)first, (uint64_t)(int64_t)rows[i].rc, "a disk that went away fails");
        TEST_ASSERT_EQ((uint64_t)(int64_t)second, (uint64_t)(int64_t)rows[i].rc, "and so does what comes next");
        TEST_ASSERT_EQ(s_ata_quiet_resets, rows[i].rc ? 1u : 0u, "after a reset");
        TEST_ASSERT_EQ((uint64_t)(int64_t)commands, rows[i].rc ? 0ull : 1ull, "with no command sent to it");
        TEST_ASSERT(rows[i].rc == 0 || reads <= 4u, "and nothing is waited for");
    }
}

/* A good master with a slave that shows s_ata_quiet, before its data (s_ata_unended_words 0) or after. */
static int s_ata_slave_selected;
static uint32_t s_ata_pair_words;                   /* of the command under way, still to be read */
static uint8_t ata_pair_port_in(uint16_t port)
{
    if (s_ata_quiet_resets != 0)
        return ata_after_reset_in(port);
    if (port != 0x1F7u)
        return 0x00u;
    s_ata_unended_reads++;
    if (s_ata_pair_words)
        return 0x48u;
    return s_ata_slave_selected ? s_ata_quiet : 0x40u;
}

static void ata_pair_port_out(uint16_t port, uint8_t val)
{
    ata_quiet_port_out(port, val);
    if (port == 0x1F6u)
        s_ata_slave_selected = (val & 0x10u) != 0;
    if (port == 0x1F7u)
        s_ata_pair_words = val != 0xECu ? 0u : s_ata_slave_selected ? s_ata_unended_words : 256u;
}

static uint16_t ata_pair_word_in(uint16_t port)
{
    (void)port;
    s_ata_pair_words--;
    return 1u;
}

/* What the probe of the slave leaves behind does not hold up the master's first command. */
static void test_ata_failed_slave_holds_up_no_master(void)
{
    static const struct ata_test_io io = { ata_pair_port_in, ata_pair_port_out, ata_fake_stall, ata_pair_word_in, 0 };
    static const struct { uint8_t status; uint32_t words, answered, resets, looks; } rows[] = {
        { 0x80u, 0u, 2u, 1u, 0u },          /* busy for good */
        { 0x40u, 0u, 2u, 1u, 0u },          /* its data never comes */
        { 0x49u, 0u, 2u, 1u, 2u },          /* refused, and asking for data: before it, and after */
        { 0x49u, 256u, 2u, 1u, 2u },
        { 0x48u, 256u, 2u, 1u, 0u },        /* read, and still asking to be read */
        { 0x80u, 256u, 2u, 1u, 0u },        /* read, and then busy for good */
        { 0x41u, 0u, 2u, 0u, 1u },          /* refused, and done */
        { 0xFFu, 0u, 1u, 0u, 1u },          /* not there, on a floating bus */
    };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    uint32_t i, answered, reads;
    int rc;

    TEST_KLOG_SUPPRESS("ata");
    s_ata_fake_diag = 0x01u;
    s_ata_fake_head = 0xA0u;
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        ata_test_set_io(&io);
        (void)ata_test_state(0);
        s_ata_quiet_resets = 0;
        s_ata_pair_words = 0;
        s_ata_quiet = rows[i].status;
        s_ata_unended_words = rows[i].words;
        answered = ata_test_probe();
        (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 100u);
        s_ata_unended_reads = 0;
        rc = ata_flush();
        reads = s_ata_unended_reads;
        ata_test_set_io((const struct ata_test_io *)0);
        (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
        TEST_ASSERT_EQ(answered, rows[i].answered, "drives that answered");
        TEST_ASSERT_EQ((uint64_t)(int64_t)rc, 0ull, "the master's first command runs");
        TEST_ASSERT_EQ(s_ata_quiet_resets, rows[i].resets, "after a reset where the slave needs one");
        TEST_ASSERT(rows[i].resets == 0 || reads == rows[i].looks, "with no wait before it");
    }
}

/* A channel busy until reset that notes when the reset was asserted, when it
 * was released, and when a status register was first read after that. With
 * s_ata_srst_slow set it stays busy after the reset until that is cleared, or
 * until s_ata_slow_until. */
static int s_ata_srst_slow;
static uint64_t s_ata_slow_until;
static uint32_t s_ata_resets;
static uint64_t s_ata_srst_at, s_ata_srst_off_at, s_ata_srst_read_at;
static uint32_t s_ata_reads_before_srst;   /* status reads while it was busy */
static uint8_t ata_timed_port_in(uint16_t port)
{
    if (port != 0x1F7u && port != 0x3F6u)
        return s_ata_srst_off_at ? ata_after_reset_in(port) : 0x80u;
    if (s_ata_srst_off_at == 0) {
        s_ata_reads_before_srst++;
        return 0x80u;
    }
    if (s_ata_srst_read_at == 0)
        s_ata_srst_read_at = mono_ns();
    return s_ata_srst_slow && (s_ata_slow_until == 0 || mono_ns() < s_ata_slow_until) ? 0x80u : 0x40u;
}

static void ata_timed_port_out(uint16_t port, uint8_t val)
{
    if (port != 0x3F6u)
        return;
    if (val & 0x04u) {
        s_ata_resets++;
        s_ata_srst_at = mono_ns();
    } else {
        s_ata_srst_off_at = mono_ns();
    }
}

/* An idle status after a reset is not yet a working disk: its diagnostic says
 * whether it passed. One that failed gets no command, from this caller or the
 * next. One that only needed longer than the first caller had is taken as it
 * is, without a second reset. */
static void test_ata_reset_is_proven_by_the_diagnostic(void)
{
    static const struct ata_test_io bad_io = { ata_fake_port_in, ata_fake_port_out, ata_fake_stall, 0, 0 };
    static const struct ata_test_io slow_io = { ata_timed_port_in, ata_timed_port_out, ata_fake_stall, 0, 0 };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    int first, second, head, passed, slow, slow2, aged, after, late;
    uint32_t resets_slow, resets_aged, resets_late;

    TEST_KLOG_SUPPRESS("ata");
    s_ata_fake_was_reset = 0;
    s_ata_fake_diag = 0x02u;
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 200u);
    ata_test_set_io(&bad_io);
    first = ata_flush();
    second = ata_flush();
    s_ata_fake_diag = 0x01u;
    s_ata_fake_head = 0xB0u;                        /* the slave still selected */
    head = ata_flush();
    s_ata_fake_head = 0xA0u;
    s_ata_fake_diag = 0x81u;                        /* this disk passed; the other one did not */
    passed = ata_flush();
    s_ata_fake_diag = 0x01u;

    s_ata_srst_at = s_ata_srst_off_at = s_ata_srst_read_at = 0;
    s_ata_resets = 0;
    s_ata_srst_slow = 1;
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 40u);
    ata_test_set_io(&slow_io);
    slow = ata_flush();
    slow2 = ata_flush() | ata_flush();
    resets_slow = s_ata_resets;
    ata_test_reset_due_in(1u);                      /* it has had as long as a reset may take */
    aged = ata_flush();
    resets_aged = s_ata_resets;
    s_ata_srst_slow = 0;
    after = ata_flush();

    s_ata_srst_at = s_ata_srst_off_at = s_ata_srst_read_at = 0;
    s_ata_resets = 0;
    s_ata_srst_slow = 1;
    ata_test_set_io(&slow_io);
    (void)ata_flush();
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 1000u);
    s_ata_slow_until = mono_ns() + 20000000ull;     /* done in 20 ms, overdue in 500 */
    ata_test_reset_due_in(500u);
    late = ata_flush();
    resets_late = s_ata_resets;
    s_ata_slow_until = 0;
    s_ata_srst_slow = 0;
    ata_test_set_io((const struct ata_test_io *)0);
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    TEST_ASSERT_EQ((uint64_t)(int64_t)first, (uint64_t)(int64_t)-1, "a failed diagnostic refuses the flush");
    TEST_ASSERT_EQ((uint64_t)(int64_t)second, (uint64_t)(int64_t)-1, "and the next one, though the status is idle");
    TEST_ASSERT_EQ((uint64_t)(int64_t)head, (uint64_t)(int64_t)-1, "a signature with the wrong disk selected too");
    TEST_ASSERT_EQ((uint64_t)(int64_t)passed, 0ull, "a passed one lets it through");
    TEST_ASSERT_EQ((uint64_t)(int64_t)slow, (uint64_t)(int64_t)-1,
                   "a disk still resetting at the deadline fails the flush");
    TEST_ASSERT_EQ((uint64_t)(int64_t)after, 0ull, "and serves the next once it is done");
    TEST_ASSERT_EQ((uint64_t)(int64_t)slow2, (uint64_t)(int64_t)-1, "as do the callers right behind it");
    TEST_ASSERT_EQ(resets_slow, 1u, "none of which starts its reset over");
    TEST_ASSERT_EQ((uint64_t)(int64_t)aged, (uint64_t)(int64_t)-1, "past the longest a reset takes it still fails");
    TEST_ASSERT_EQ(resets_aged, 2u, "the caller that finds it overdue having reset it again");
    TEST_ASSERT_EQ((uint64_t)(int64_t)late, 0ull, "one that ends before it is overdue serves the caller waiting");
    TEST_ASSERT_EQ(resets_late, 1u, "with no second reset");
}

/* A reset whose times could not be measured is no reset: until one is, every
 * owner resets again, and none reads a status or issues a command. */
static void test_ata_unmeasured_reset_is_not_trusted(void)
{
    static const struct ata_test_io io = { ata_timed_port_in, ata_timed_port_out, ata_fake_stall, 0, 0 };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    int first, second, third;
    uint64_t read_at;
    uint32_t resets, stalls;

    TEST_KLOG_SUPPRESS("ata");
    s_ata_srst_at = s_ata_srst_off_at = s_ata_srst_read_at = 0;
    s_ata_resets = 0;
    s_ata_srst_slow = 0;
    s_ata_stall_fails = 1;
    s_ata_stalls = 0;
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 200u);
    ata_test_set_io(&io);
    first = ata_flush();
    second = ata_flush();
    read_at = s_ata_srst_read_at;
    resets = s_ata_resets;
    stalls = s_ata_stalls;
    s_ata_stall_fails = 0;
    third = ata_flush();
    ata_test_set_io((const struct ata_test_io *)0);
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    TEST_ASSERT_EQ((uint64_t)(int64_t)first, (uint64_t)(int64_t)-1, "an unmeasured reset fails the flush");
    TEST_ASSERT_EQ((uint64_t)(int64_t)second, (uint64_t)(int64_t)-1, "and the next caller's");
    TEST_ASSERT_EQ(read_at, 0ull, "with no status read after either");
    TEST_ASSERT_EQ(resets, 2u, "each having reset the channel");
    TEST_ASSERT_EQ(stalls, 2u, "and waited once, no longer on a reset whose first wait failed");
    TEST_ASSERT_EQ((uint64_t)(int64_t)third, 0ull, "a measured one is trusted");
}

/* The software reset keeps the times the ATA standard sets: SRST asserted for
 * at least 5 us, and no status read until 2 ms after it is released. A
 * controller may ignore a shorter reset or show a passing idle status. */
static void test_ata_reset_keeps_the_standard_times(void)
{
    static const struct ata_test_io io = { ata_timed_port_in, ata_timed_port_out, 0, 0, 0 };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    int rc;

    TEST_KLOG_SUPPRESS("ata");
    s_ata_srst_at = s_ata_srst_off_at = s_ata_srst_read_at = 0;
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 200u);
    ata_test_set_io(&io);
    rc = ata_flush();
    ata_test_set_io((const struct ata_test_io *)0);
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    if (timer_stall_us(1u) != 0) {
        TEST_ASSERT_EQ((uint64_t)(int64_t)rc, (uint64_t)(int64_t)-1, "with no hardware counter the flush fails");
        TEST_ASSERT_EQ(s_ata_srst_read_at, 0ull, "and the status is not read");
        return;
    }
    TEST_ASSERT_EQ((uint64_t)(int64_t)rc, 0ull, "a flush on a channel left busy completes");
    TEST_ASSERT(s_ata_srst_off_at - s_ata_srst_at >= 5000u, "the reset is held for 5 us");
    TEST_ASSERT(s_ata_srst_read_at - s_ata_srst_off_at >= 2000000u, "and the status left alone for 2 ms after it");
}

/* A reset is not begun with less time left than it takes: the channel would be
 * held past the caller's deadline for a command that can no longer start. The
 * next caller resets at once instead of waiting on a channel known stuck. */
static void test_ata_reset_fits_the_deadline(void)
{
    static const struct ata_test_io io = { ata_timed_port_in, ata_timed_port_out, ata_fake_stall, 0, 0 };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    uint64_t late_reset;
    int late, next;

    TEST_KLOG_SUPPRESS("ata");
    s_ata_srst_at = s_ata_srst_off_at = s_ata_srst_read_at = 0;
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 14u);
    ata_test_set_io(&io);
    late = ata_flush();
    late_reset = s_ata_srst_at;
    s_ata_srst_at = s_ata_srst_off_at = s_ata_srst_read_at = 0;
    s_ata_reads_before_srst = 0;
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 200u);
    next = ata_flush();
    ata_test_set_io((const struct ata_test_io *)0);
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    TEST_ASSERT_EQ((uint64_t)(int64_t)late, (uint64_t)(int64_t)-1, "half of 14 ms is too little: the flush fails");
    TEST_ASSERT_EQ(late_reset, 0ull, "without starting a reset it cannot finish in time");
    TEST_ASSERT_EQ((uint64_t)(int64_t)next, 0ull, "the next flush completes");
    TEST_ASSERT(s_ata_reads_before_srst <= 2u, "having looked once and reset the channel, not waited on it");

    /* The device finishes by itself between the two callers. */
    s_ata_srst_at = s_ata_srst_off_at = s_ata_srst_read_at = 0;
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 14u);
    ata_test_set_io(&io);
    late = ata_flush();
    s_ata_srst_off_at = 1u;                         /* the fake reads idle from here on */
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 200u);
    next = ata_flush();
    ata_test_set_io((const struct ata_test_io *)0);
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    TEST_ASSERT_EQ((uint64_t)(int64_t)late, (uint64_t)(int64_t)-1, "a flush with no time for a reset fails");
    TEST_ASSERT_EQ((uint64_t)(int64_t)next, 0ull, "the next one completes");
    TEST_ASSERT_EQ(s_ata_srst_at, 0ull, "and does not reset a channel that became idle");
}

/* A device that raises DRQ while it is still busy, then fails the command. */
static uint32_t s_ata_busy_drq_reads;
static uint8_t ata_busy_drq_port_in(uint16_t port)
{
    if (port != 0x1F7u || s_ata_fake_commands == 0)
        return 0x40u;
    return ++s_ata_busy_drq_reads <= 3u ? 0x88u : 0x41u;
}

/* While BSY is set no other status bit means anything: a DRQ seen with it
 * starts no data phase, so the read reports the error that follows instead of
 * returning 512 bytes the device never offered. */
static void test_ata_drq_while_busy_moves_no_data(void)
{
    static const struct ata_test_io io = { ata_busy_drq_port_in, ata_late_port_out, ata_fake_stall, 0, 0 };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    uint8_t buf[512] = { 0 };
    int rc;

    s_ata_fake_commands = 0;
    s_ata_busy_drq_reads = 0;
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 100u);
    ata_test_set_io(&io);
    rc = ata_read_sectors(0u, 1, buf);
    ata_test_set_io((const struct ata_test_io *)0);
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    TEST_ASSERT_EQ((uint64_t)(int64_t)rc, (uint64_t)(int64_t)-1, "the read fails with the device's error");
    TEST_ASSERT(s_ata_busy_drq_reads > 3u, "seen once BSY cleared");
}

/* A device that is idle until it is given a command, then busy for
 * s_ata_fake_busy_ns (0 = for ever). */
static uint64_t s_ata_fake_busy_ns;
static uint64_t s_ata_fake_cmd_at;
static uint32_t s_ata_fake_reads;
static uint8_t ata_slow_port_in(uint16_t port)
{
    (void)port;
    if (s_ata_fake_cmd_at == 0)
        return 0x40u;
    /* The clock is read every 64th time: a status read costs about what a
     * port read does, not what a clock read does. */
    if (s_ata_fake_busy_ns && (++s_ata_fake_reads & 63u) == 0u &&
        uptime_ns() - s_ata_fake_cmd_at >= s_ata_fake_busy_ns)
        s_ata_fake_cmd_at = 0;
    return s_ata_fake_cmd_at ? 0x80u : 0x40u;
}

static void ata_slow_port_out(uint16_t port, uint8_t val)
{
    (void)val;
    if (port == 0x1F7u)
        s_ata_fake_cmd_at = uptime_ns();
}

/* A healthy drive may take far longer over a cache flush than a fixed number
 * of status reads: the flush is bounded by time, not by the read count. */
static void test_ata_slow_flush_completes(void)
{
    static const struct ata_test_io io = { ata_slow_port_in, ata_slow_port_out, ata_fake_stall, 0, 0 };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    int rc;

    s_ata_fake_cmd_at = 0;
    s_ata_fake_busy_ns = 300ull * 1000000ull;
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 5000u);
    ata_test_set_io(&io);
    rc = ata_flush();
    ata_test_set_io((const struct ata_test_io *)0);
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    TEST_ASSERT_EQ((uint64_t)(int64_t)rc, 0ull, "a flush the drive takes 300 ms over completes");
}

/* One deadline covers the wait for the channel and the command: a caller that
 * spent most of it waiting does not get a fresh one for a device that never
 * answers (performance pass at f29c23b1b, P2). */
static void test_ata_deadline_covers_the_command(void)
{
    static const struct ata_test_io io = { ata_slow_port_in, ata_slow_port_out, ata_fake_stall, 0, 0 };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    uint64_t start, ms;
    int rc, tid;

    s_ata_fake_cmd_at = 0;
    s_ata_fake_busy_ns = 0;
    tid = ata_hold_channel(300u);
    if (tid < 0)
        return;
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 400u);
    ata_test_set_io(&io);
    start = uptime_ns();
    rc = ata_flush();
    ms = (uptime_ns() - start) / 1000000ull;
    ata_test_set_io((const struct ata_test_io *)0);
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    ata_unhold_channel(tid);
    TEST_ASSERT_EQ((uint64_t)(int64_t)rc, (uint64_t)(int64_t)-1, "a command that never ends fails");
    TEST_ASSERT(s_ata_fake_cmd_at != 0, "after it was issued");
    TEST_ASSERT(ms >= 380u, "once the whole budget is spent");
    TEST_ASSERT(ms < 600u, "and not a second budget after the wait for the channel");
}

/* A device that answers ready, to a caller held up past its deadline while it
 * asked. */
static uint8_t ata_late_port_in(uint16_t port)
{
    uint64_t until = uptime_ns() + 80ull * 1000000ull;

    (void)port;
    while (s_ata_fake_commands == 0 && uptime_ns() < until)
        ;
    return 0x40u;
}

/* A caller preempted past its deadline after it took the channel starts no
 * command, though the device is ready for one. */
static void test_ata_no_command_after_the_deadline(void)
{
    static const struct ata_test_io io = { ata_late_port_in, ata_late_port_out, ata_fake_stall, 0, 0 };
    const struct ata_drive *d = ata_get_drive(0);
    int was_present = d ? d->present : 0;
    int rc;

    s_ata_fake_commands = 0;
    (void)ata_test_channel(1, ATA_TEST_SKEW_NONE, 40u);
    ata_test_set_io(&io);
    rc = ata_flush();
    ata_test_set_io((const struct ata_test_io *)0);
    (void)ata_test_channel(was_present, ATA_TEST_SKEW_NONE, 5000u);
    TEST_ASSERT_EQ((uint64_t)(int64_t)rc, (uint64_t)(int64_t)-1, "a flush past its deadline fails");
    TEST_ASSERT_EQ((uint64_t)s_ata_fake_commands, 0ull, "without starting a command");
}

/* A partition the table places past its disk, or over another, is not
 * registered: its file system would count clusters that do not exist, or be
 * mounted twice with two locks and two caches. */
static uint8_t s_ebr_disk[64 * 512];
static uint32_t s_ebr_reads;

static int ebr_disk_read(uint64_t lba, uint32_t count, void *buf, void *data)
{
    (void)data;
    s_ebr_reads++;
    if (lba + count > 64u)
        return -1;
    memcpy(buf, s_ebr_disk + lba * 512u, (size_t)count * 512u);
    return 0;
}

/* An EBR at `lba`: entry 1 a FAT32 volume at start1/count1 (none when count1
 * is 0), entry 2 the next EBR at start2 from the first (none when 0). */
static void ebr_put(uint32_t lba, uint32_t start1, uint32_t count1, uint32_t start2)
{
    uint8_t *e = s_ebr_disk + lba * 512u;

    memset(e, 0, 512);
    if (count1) {
        e[446 + 4] = 0x0C;
        memcpy(e + 446 + 8, &start1, 4);
        memcpy(e + 446 + 12, &count1, 4);
    }
    if (start2) {
        e[462 + 4] = 0x05;
        memcpy(e + 462 + 8, &start2, 4);
        e[462 + 12] = 1;
    }
    e[510] = 0x55;
    e[511] = 0xAA;
}

/* The EBR walk ends on a cycle of empty EBRs, and takes no logical start or
 * next pointer that wraps past 32 bits to land elsewhere on the disk. */
static void test_mbr_ebr_walk_bounds(void)
{
    static struct blkdev d;
    struct mbr_entry out[8];

    memset(&d, 0, sizeof(d));
    d.sector_size = 512u;
    d.sector_count = 64u;
    d.read = ebr_disk_read;
    d.active = 1;
    memset(s_ebr_disk, 0, sizeof(s_ebr_disk));
    ebr_put(8u, 0u, 0u, 4u);     /* empty, next at 8 + 4 = 12 */
    ebr_put(12u, 0u, 0u, 0u);
    {
        uint8_t *e = s_ebr_disk + 12u * 512u;   /* empty, next back at 8 + 0 */
        uint32_t back = 0u;

        e[462 + 4] = 0x05;
        memcpy(e + 462 + 8, &back, 4);
        e[462 + 12] = 1;
    }
    s_ebr_reads = 0;
    TEST_ASSERT_EQ(mbr_walk_ebr(&d, 8u, 64u, out, 8), 0, "a cycle of empty EBRs ends, with no logical partition");
    TEST_ASSERT_EQ(s_ebr_reads, 2u, "once each EBR has been read");

    ebr_put(8u, 0xFFFFFFFCu, 8u, 0u);   /* 8 + start1 wraps to 4 in 32 bits */
    TEST_ASSERT_EQ(mbr_walk_ebr(&d, 8u, 64u, out, 8), 0, "a logical start past 32 bits is no partition");

    ebr_put(8u, 16u, 8u, 0xFFFFFFFCu);   /* next at 8 + 0xFFFFFFFC wraps to 4 */
    ebr_put(4u, 40u, 8u, 0u);
    TEST_ASSERT_EQ(mbr_walk_ebr(&d, 8u, 64u, out, 8), 1, "a next pointer past 32 bits ends the chain");
    TEST_ASSERT_EQ(out[0].start_lba, 24u, "after the one logical partition before it");
}

/* Two MBR entries for one extended container: the chain is walked once. */
static void test_mbr_duplicate_extended(void)
{
    static uint8_t mbr[512];
    struct mbr_table t;
    uint32_t start = 8u, count = 40u, other = 50u;

    memset(mbr, 0, sizeof(mbr));
    mbr[446 + 4] = 0x05;
    memcpy(mbr + 446 + 8, &start, 4);
    memcpy(mbr + 446 + 12, &count, 4);
    mbr[462 + 4] = 0x0F;
    memcpy(mbr + 462 + 8, &start, 4);
    memcpy(mbr + 462 + 12, &count, 4);
    mbr[478 + 4] = 0x05;
    memcpy(mbr + 478 + 8, &other, 4);
    memcpy(mbr + 478 + 12, &count, 4);
    mbr[510] = 0x55;
    mbr[511] = 0xAA;
    t = mbr_parse(mbr);
    TEST_ASSERT_EQ(t.count, 3, "three entries parsed");
    TEST_ASSERT_EQ(mbr_extended_first(&t, 0), 1, "the first entry for a container is walked");
    TEST_ASSERT_EQ(mbr_extended_first(&t, 1), 0, "a second entry for it is not");
    TEST_ASSERT_EQ(mbr_extended_first(&t, 2), 1, "a container elsewhere is");
}

static void test_partition_extent_rules(void)
{
    const uint64_t disk = 1000u;

    TEST_ASSERT_EQ(partition_extent_inside(disk, 0u, 1000u), 1, "the whole disk fits");
    TEST_ASSERT_EQ(partition_extent_inside(disk, 999u, 1u), 1, "and its last sector");
    TEST_ASSERT_EQ(partition_extent_inside(disk, 999u, 2u), 0, "one sector past the end does not");
    TEST_ASSERT_EQ(partition_extent_inside(disk, 1000u, 1u), 0, "nor a start at the end");
    TEST_ASSERT_EQ(partition_extent_inside(disk, 10u, 0u), 0, "nor an empty extent");
    TEST_ASSERT_EQ(partition_extent_inside(disk, 10u, ~0ull), 0, "nor a count that would wrap");
    TEST_ASSERT_EQ(partition_extents_overlap(0u, 100u, 100u, 100u), 0, "touching extents do not overlap");
    TEST_ASSERT_EQ(partition_extents_overlap(0u, 101u, 100u, 100u), 1, "one shared sector does");
    TEST_ASSERT_EQ(partition_extents_overlap(100u, 100u, 100u, 100u), 1, "and one extent twice");
    TEST_ASSERT_EQ(partition_extents_overlap(150u, 10u, 100u, 100u), 1, "and one inside another");
}

/* The worker writes what differs from what the registry last took. Whatever fails in one
 * run is written by the next: an open without handles, then each write of a key that is
 * deleted while it is written. */
#define TOLD_PORT "HARDWARE\\AHCI\\Port99"

static const struct ahci_port *s_told_port;
static uint32_t s_told_calls, s_told_whole;

static int told_level(const struct ahci_port *p);

/* Called after each write: all that is said of the port is of one state of it. */
static void told_cb(const char *key_path, uint32_t change_type, const char *value_name, void *ctx)
{
    (void)key_path; (void)change_type; (void)value_name; (void)ctx;
    s_told_calls++;
    s_told_whole += told_level(s_told_port) != 0;
}

static int told_level(const struct ahci_port *p)
{
    uint32_t size = 0, n[5] = { 0 };
    char model[41] = "", serial[21] = "", type[8] = "", event[12] = "";
    HKEY k = (HKEY)0;

    (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, TOLD_PORT "\\HotPlug", 0, KEY_READ, &k);
    (void)RegGetString(k, "Model", model, sizeof(model));
    (void)RegGetString(k, "Serial", serial, sizeof(serial));
    (void)RegGetString(k, "Type", type, sizeof(type));
    (void)RegGetString(k, "Event", event, sizeof(event));
    (void)RegGetDword(k, "SizeMB", &size);
    (void)RegCloseKey(k);
    k = (HKEY)0;
    (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, TOLD_PORT "\\Errors", 0, KEY_READ, &k);
    (void)RegGetDword(k, "FatalErrors", &n[0]);
    (void)RegGetDword(k, "NonfatalErrors", &n[1]);
    (void)RegGetDword(k, "CrcErrors", &n[2]);
    (void)RegGetDword(k, "LinkResets", &n[3]);
    (void)RegGetDword(k, "CmdFailures", &n[4]);
    (void)RegCloseKey(k);
    return strcmp(event, p->active ? "Inserted" : "Removed") == 0 &&
           (!p->active || (strcmp(model, p->model) == 0 && strcmp(serial, p->serial) == 0 &&
                           strcmp(type, "ATAPI") == 0 && size == 8)) &&
           __builtin_memcmp(n, &p->errors, sizeof(n)) == 0;
}

static void test_ahci_registry_told(void)
{
    static struct ahci_port port;
    struct ahci_told told = { 0 };
    char event[16] = "";
    uint32_t was;
    uint64_t id;
    HKEY k = (HKEY)0;

    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, TOLD_PORT);
    __builtin_memset(&port, 0, sizeof(port));
    port.port_num = 99;     /* no controller has it */
    port.sectors = 4096;
    port.sector_size = 2048;
    port.is_atapi = 1;
    __builtin_memcpy(port.model, "PLUGGED", 8);
    __builtin_memcpy(port.serial, "S1", 3);
    was = registry_test_value_pool_swap(REG_VALUE_POOL_SIZE - 4u);
    ahci_tell_port(&port, &told);
    (void)registry_test_value_pool_swap(was);
    TEST_ASSERT(RegOpenKeyEx(HKEY_LOCAL_MACHINE, TOLD_PORT "\\Errors", 0, KEY_READ, &k) != ERROR_SUCCESS,
                "room for four counts of five: none is told");
    ahci_tell_port(&port, &told);
    TEST_ASSERT(RegOpenKeyEx(HKEY_LOCAL_MACHINE, TOLD_PORT "\\HotPlug", 0, KEY_READ, &k) != ERROR_SUCCESS,
                "no drive has come or gone: no event");
    TEST_ASSERT_EQ(RegOpenKeyEx(HKEY_LOCAL_MACHINE, TOLD_PORT "\\Errors", 0, KEY_READ, &k), ERROR_SUCCESS,
                   "the counts are there when there is room");

    port.active = 1;
    port.changes++;
    port.errors = (struct ahci_error_counters){ 1, 2, 3, 4, 5 };
    was = registry_test_value_pool_swap(REG_VALUE_POOL_SIZE - 4u);
    ahci_tell_port(&port, &told);
    (void)registry_test_value_pool_swap(was);
    (void)RegCloseKey(k);
    TEST_ASSERT(RegOpenKeyEx(HKEY_LOCAL_MACHINE, TOLD_PORT "\\HotPlug", 0, KEY_READ, &k) != ERROR_SUCCESS,
                "room for four values of five: nothing is said of the drive");
    ahci_tell_port(&port, &told);
    TEST_ASSERT(told_level(&port), "the next run writes the drive, by its own sectors, and the counts");

    (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, TOLD_PORT "\\HotPlug", 0, KEY_ALL_ACCESS, &k);
    id = reg_notify_register(k, REG_NOTIFY_CHANGE_LAST_SET, 0, told_cb, NULL, 0);
    TEST_ASSERT(id != 0, "a watcher");
    s_told_port = &port;
    s_told_calls = s_told_whole = 0;
    port.changes++;
    port.model[0]++;
    port.serial[0]++;
    ahci_tell_port(&port, &told);
    TEST_ASSERT(s_told_calls == 1u && s_told_whole == 1u, "another drive is told in one step");
    port.errors.cmd_failures++;
    ahci_tell_port(&port, &told);
    TEST_ASSERT(s_told_calls == 1u && told_level(&port), "a count alone says nothing of the drive");
    (void)RegUnregisterNotify(id);
    (void)RegCloseKey(k);

    port.errors.link_resets++;
    was = port.changes;
    ahci_port_retire(&port);        /* as after a command that would not end */
    TEST_ASSERT(!port.active && port.retired == 1u && port.changes == was + 1u, "out of use for good, one change");
    TEST_ASSERT_EQ(port_issue_cmd(&port, 3), -1, "it takes no command");
    ahci_tell_port(&port, &told);
    (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, TOLD_PORT "\\HotPlug", 0, KEY_READ, &k);
    TEST_ASSERT(RegGetString(k, "Event", event, sizeof(event)) == ERROR_SUCCESS && strcmp(event, "Removed") == 0 &&
                    told_level(&port), "its drive is gone");
    (void)RegCloseKey(k);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, TOLD_PORT);
    ahci_tell_port(&port, &told);
    TEST_ASSERT(RegOpenKeyEx(HKEY_LOCAL_MACHINE, TOLD_PORT, 0, KEY_READ, &k) != ERROR_SUCCESS,
                "what has not changed is not written again");
}

/* A device may name the most bytes it takes in one request. */
static void test_virtio_blk_piece(void)
{
    TEST_ASSERT_EQ(virtio_blk_piece(0, 512u, 128u), 128u, "a device with no limit takes it whole");
    TEST_ASSERT_EQ(virtio_blk_piece(4096u, 512u, 128u), 8u, "one of 4 KiB takes eight sectors");
    TEST_ASSERT_EQ(virtio_blk_piece(4096u, 512u, 3u), 3u, "and a shorter rest whole");
    TEST_ASSERT_EQ(virtio_blk_piece(5000u, 4096u, 2u), 1u, "only whole blocks");
    TEST_ASSERT_EQ(virtio_blk_piece(100u, 512u, 2u), 2u, "a limit below one block leaves the driver to refuse it");
}

/* A disk request is timed by the clock's TSC rate and by no other. */
static void test_virtio_latency_follows_clock(void)
{
    const struct latency_hist *h = &lat_hists[LAT_TYPE_DISCARD];
    int had = mono_clock_source_stopped(MONO_SRC_TSC);
    uint64_t per_us, rate;
    uint32_t before, after;

    mono_clock_test_mark_stopped(MONO_SRC_TSC, 0);
    rate = boot_timing_tsc_freq() / 1000000u;
    per_us = blk_tsc_per_us();
    mono_clock_test_mark_stopped(MONO_SRC_TSC, 1);
    before = h->total_requests;
    latency_record(rdtsc_read(), LAT_TYPE_DISCARD);
    after = h->total_requests;
    mono_clock_test_mark_stopped(MONO_SRC_TSC, had);
    TEST_ASSERT_EQ(per_us, rate, "the disk driver has no rate of its own");
    TEST_ASSERT_EQ(after, before, "a refused TSC records no latency");
}

/* The spin saves an interrupt of a few microseconds. Without a rate it would end
 * by its looks, and take longer than the interrupt. */
static void test_hybrid_spin_needs_a_rate(void)
{
    static struct virtq_used used;
    struct virtqueue vq = { .size = 0 };
    int was = mono_clock_source_stopped(MONO_SRC_TSC), empty, done;
    unsigned long flags = local_irq_save();
    uint32_t reads, cpu = smp_cpu_id();

    vq.used = &used;
    used.idx = 0;
    mono_clock_test_mark_stopped(MONO_SRC_TSC, 1);
    smp_wait_test_freeze(cpu, 1000u);
    reads = smp_wait_test_reads();
    empty = hybrid_spin_poll(&vq, 4u);
    reads = smp_wait_test_reads() - reads;
    used.idx = 1u;
    done = hybrid_spin_poll(&vq, 4u);
    smp_wait_test_freeze(cpu, 0);
    mono_clock_test_mark_stopped(MONO_SRC_TSC, was);
    local_irq_restore(flags);
    TEST_ASSERT_EQ(empty, 0, "a request that is not done waits for its interrupt");
    TEST_ASSERT(reads <= 1u, "at once, without a spin");
    TEST_ASSERT_EQ(done, 1, "one that is done is seen");
}

void test_register_storage(void)
{
    test_suite_register_cat("VirtIO: a request is cut to the device's limit", test_virtio_blk_piece, TEST_CAT_STORAGE);
    test_suite_register_cat("AHCI: the registry is told of a port", test_ahci_registry_told, TEST_CAT_STORAGE);
    test_suite_register_cat("partition: one extended container is walked once",
                            test_mbr_duplicate_extended, TEST_CAT_STORAGE);
    test_suite_register_cat("partition: the EBR walk ends on cycles and wrapped pointers",
                            test_mbr_ebr_walk_bounds, TEST_CAT_STORAGE);
    test_suite_register_cat("partition: an extent past the disk or over another is refused",
                            test_partition_extent_rules, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: ATA channel serializes transactions",
                            test_ata_channel_serializes, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: ATA channel wait is elapsed time",
                            test_ata_channel_wait_is_elapsed_time, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: ATA channel freed after the budget is not taken",
                            test_ata_channel_late_release_times_out, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: ATA channel won past the budget is given back",
                            test_ata_channel_preempted_past_budget, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: ATA channel free past the budget at the first CAS is given back",
                            test_ata_channel_first_cas_past_budget, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: ATA channel owner is not starved by a higher-priority waiter",
                            test_ata_channel_owner_not_starved, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: ATA channel waiter with interrupts off blocks, not polls",
                            test_ata_channel_irqs_off_waiter_blocks, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: an ATA channel reset is logged after the channel is given back",
                            test_ata_reset_logged_after_channel_given, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: an ATA reset keeps the standard's times",
                            test_ata_reset_keeps_the_standard_times, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: an ATA reset is proven by the disk's diagnostic",
                            test_ata_reset_is_proven_by_the_diagnostic, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: an ATA reset that was not measured is not trusted",
                            test_ata_unmeasured_reset_is_not_trusted, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: an ATA reset fits the caller's deadline",
                            test_ata_reset_fits_the_deadline, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: an ATA DRQ seen while busy moves no data",
                            test_ata_drq_while_busy_moves_no_data, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: a slow ATA flush completes",
                            test_ata_slow_flush_completes, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: one deadline covers an ATA command",
                            test_ata_deadline_covers_the_command, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: no ATA command starts past the deadline",
                            test_ata_no_command_after_the_deadline, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: the ATA probe leaves a failed channel alone",
                            test_ata_probe_leaves_a_failed_channel, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: an ATA read counts once it ended",
                            test_ata_read_counts_once_it_ended, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: an ATA stand-in keeps the state", test_ata_stand_in_keeps_state,
                            TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: an ATA write of any count", test_ata_write_of_any_count, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: an ATA read of any count", test_ata_read_of_any_count, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: late ATA data answers no other command",
                            test_ata_late_data_answers_no_other_command, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: an ATA command that never ended", test_ata_unended_command, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: a failed ATA slave holds up no master",
                            test_ata_failed_slave_holds_up_no_master, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: a vanished ATA disk is not waited for",
                            test_ata_vanished_disk_is_not_waited_for, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: an ATA command ending in ERR fails", test_ata_command_result_reads_errors,
                            TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: VirtIO layout is checked", test_virtio_untrusted_layout,
                            TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: AHCI PRDs split at 4 MiB",
                            test_ahci_prdt_splits_at_4mib, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: registries grow past 1024 entries",
                            test_grow_table_past_old_ceiling, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: partition write path follows its parent",
                            test_partition_child_read_only, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: NCQ completion from HBA registers",
                            test_ahci_ncq_tag_hw_state, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: NCQ recovery has one owner",
                            test_ahci_recovery_single_owner, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: COMRESET reports a missing device",
                            test_ahci_comreset_reports_missing_device, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: HBA reset voids legacy commands",
                            test_ahci_reset_voids_legacy_cmd, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: HBA reset closes ports before clearing them",
                            test_ahci_reset_closed_port_publishes_nothing, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: legacy retry never runs under a panic",
                            test_ahci_issue_retry_decision, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: legacy slot poll observes completion",
                            test_ahci_poll_slot_reports_timeout, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: ATAPI wait takes the slot",
                            test_atapi_wait_slot_event_is_wakeup, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: AHCI retired port refuses commands",
                            test_ahci_retired_port_refuses, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: AHCI wakeup keeps the command deadline",
                            test_ahci_wakeup_keeps_deadline, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: AHCI issue drains the old signal first",
                            test_ahci_issue_slot_order, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: ATAPI 256-sector read fits the PRD table",
                            test_atapi_read_fits_prd_table, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: AHCI unaligned block buffer bounces",
                            test_ahci_unaligned_read_bounces, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: NCQ completion lock refuses its own CPU",
                            test_ahci_tag_lock_refuses_own_cpu, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: NCQ callbacks detach under the lock",
                            test_ahci_tags_detach_then_run, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: NCQ tag completes once",
                            test_ahci_tags_claim_once, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: AHCI port release",
                            test_ahci_port_release_frees, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: ATAPI capacity usability",
                            test_atapi_capacity_usable, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: AHCI link attempt",
                            test_ahci_link_storage_attempt, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: AHCI read", test_ahci_read, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: VirtIO read", test_virtio_read, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: no disk spin without a rate",
                            test_hybrid_spin_needs_a_rate, TEST_CAT_STORAGE);
    test_suite_register_cat("Storage: VirtIO latency follows the clock",
                            test_virtio_latency_follows_clock, TEST_CAT_STORAGE);
}

#endif /* KERNEL_TESTS */
