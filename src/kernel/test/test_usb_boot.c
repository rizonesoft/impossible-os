/* Unit tests for the xHCI / USB-MSC boot path -- TODO-17.
 *
 * USB boot is almost entirely live-MMIO + hardware-dependent: controller
 * bring-up, 9-step enumeration, BOT SCSI read/write, and hot-plug all touch a
 * real (or emulated) xHCI controller, which WSL has none of. The only
 * test-safe surface is the read-only controller/device-count query and the
 * MSC geometry it exposes; everything else is validated via make run-usb-ci on
 * QEMU TCG and manually on bare metal. See the TODO-17 Unit Tests section. */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/drivers/xhci.h"
#include "kernel/drivers/xhci_dev.h"
#include "kernel/drivers/usb_msc.h"
#include "kernel/drivers/xhci_ring.h"
#include "kernel/drivers/usb_legacy.h"
#include "kernel/drivers/usb_boot_report.h"
#include "kernel/sched/task.h"
#include "kernel/timer.h"

/* Read-only query: safe with or without a controller. When a USB MSC device is
 * present, READ CAPACITY validation (usb_msc.c) guarantees an active device
 * exposes a supported sector size; unsupported sizes leave the device
 * unregistered. */
static void test_usb_count_and_geometry(void)
{
    TEST_ASSERT(xhci_controller_count() >= 0,
                "xHCI controller count is non-negative");
    TEST_ASSERT(xhci_msc_device_count() >= 0,
                "USB MSC device count is non-negative");

    if (xhci_controller_count() == 0) {
        TEST_SKIP("no xHCI controller -- enumeration/BOT paths need hardware");
        return;
    }

    if (xhci_msc_device_count() > 0) {
        struct xhci_device *dev = xhci_get_device(xhci_msc_device_index(0));
        const struct usb_msc_info *info = dev ? usb_msc_get_info(dev) : NULL;
        if (info && info->valid)
            TEST_ASSERT(info->sector_size == 512 || info->sector_size == 1024 ||
                        info->sector_size == 2048 || info->sector_size == 4096,
                        "MSC device has a supported sector size");
    }
}

/* Build a fixed-format sense buffer with a given sense key in byte 2. */
static void make_sense(uint8_t *sense, uint8_t key)
{
    int i;
    for (i = 0; i < SCSI_SENSE_LEN; i++)
        sense[i] = 0;
    sense[0] = 0x70;              /* fixed-format, current error */
    sense[2] = (uint8_t)(key & 0x0F);
}

/* msc_sense_classify maps a SCSI sense key to the MSC BOT retry policy class:
 * UNIT ATTENTION -> retry now, NOT READY -> wait + retry, MEDIUM/other ->
 * unrecoverable, NO SENSE / RECOVERED -> ok. Pure -- no hardware needed. */
static void test_usb_boot_sense_classify(void)
{
    uint8_t sense[SCSI_SENSE_LEN];

    make_sense(sense, SCSI_SK_UNIT_ATTENTION);
    TEST_ASSERT_EQ(msc_sense_classify(sense), MSC_ERR_RETRY_NOW,
                   "UNIT ATTENTION -> retry now");

    make_sense(sense, SCSI_SK_NOT_READY);
    TEST_ASSERT_EQ(msc_sense_classify(sense), MSC_ERR_WAIT_RETRY,
                   "NOT READY -> wait + retry");

    make_sense(sense, SCSI_SK_MEDIUM_ERROR);
    TEST_ASSERT_EQ(msc_sense_classify(sense), MSC_ERR_UNRECOVERABLE,
                   "MEDIUM ERROR -> unrecoverable");

    make_sense(sense, SCSI_SK_HARDWARE_ERROR);
    TEST_ASSERT_EQ(msc_sense_classify(sense), MSC_ERR_UNRECOVERABLE,
                   "HARDWARE ERROR -> unrecoverable");

    /* Every other named key + a reserved low key must NOT retry (default
     * branch): a future change that retried write-protected / illegal / blank /
     * aborted failures would otherwise pass the suite silently. */
    make_sense(sense, SCSI_SK_ILLEGAL_REQUEST);
    TEST_ASSERT_EQ(msc_sense_classify(sense), MSC_ERR_UNRECOVERABLE,
                   "ILLEGAL REQUEST -> unrecoverable");
    make_sense(sense, SCSI_SK_DATA_PROTECT);
    TEST_ASSERT_EQ(msc_sense_classify(sense), MSC_ERR_UNRECOVERABLE,
                   "DATA PROTECT -> unrecoverable");
    make_sense(sense, SCSI_SK_BLANK_CHECK);
    TEST_ASSERT_EQ(msc_sense_classify(sense), MSC_ERR_UNRECOVERABLE,
                   "BLANK CHECK -> unrecoverable");
    make_sense(sense, SCSI_SK_ABORTED_COMMAND);
    TEST_ASSERT_EQ(msc_sense_classify(sense), MSC_ERR_UNRECOVERABLE,
                   "ABORTED COMMAND -> unrecoverable");
    make_sense(sense, 0x0F);   /* reserved low key */
    TEST_ASSERT_EQ(msc_sense_classify(sense), MSC_ERR_UNRECOVERABLE,
                   "reserved key 0x0F -> unrecoverable");

    make_sense(sense, SCSI_SK_NO_SENSE);
    TEST_ASSERT_EQ(msc_sense_classify(sense), MSC_ERR_OK, "NO SENSE -> ok");

    make_sense(sense, SCSI_SK_RECOVERED);
    TEST_ASSERT_EQ(msc_sense_classify(sense), MSC_ERR_OK, "RECOVERED -> ok");

    /* Only the low 4 bits are the sense key; high bits (FILEMARK/EOM/ILI) are
     * ignored, so UNIT ATTENTION with status bits set still classifies. */
    make_sense(sense, SCSI_SK_UNIT_ATTENTION);
    sense[2] |= 0xE0;
    TEST_ASSERT_EQ(msc_sense_classify(sense), MSC_ERR_RETRY_NOW,
                   "sense-key high bits ignored");

    /* NULL sense -> unrecoverable (defensive). */
    TEST_ASSERT_EQ(msc_sense_classify((const uint8_t *)0), MSC_ERR_UNRECOVERABLE,
                   "NULL sense -> unrecoverable");

    /* Malformed/short reply: a zero-filled buffer (response code != 0x70/0x71)
     * must NOT misread as NO SENSE/OK -- the bulk path reports SHORT_PKT as
     * success without a byte count, so the format byte is the only guard. */
    make_sense(sense, SCSI_SK_NO_SENSE);
    sense[0] = 0x00;          /* invalid response code (zero-filled short reply) */
    TEST_ASSERT_EQ(msc_sense_classify(sense), MSC_ERR_UNRECOVERABLE,
                   "invalid response code -> unrecoverable");
    /* Deferred-format sense (0x71) is still parsed. */
    make_sense(sense, SCSI_SK_UNIT_ATTENTION);
    sense[0] = 0x71;
    TEST_ASSERT_EQ(msc_sense_classify(sense), MSC_ERR_RETRY_NOW,
                   "deferred-format (0x71) sense parsed");
}

/* Tiny dependency-free string compare. */
static int sk_streq(const char *a, const char *b)
{
    int i = 0;
    while (a[i] && a[i] == b[i]) i++;
    return a[i] == b[i];
}

/* msc_sense_key_name names every defined sense key (no defined key falls to
 * "OTHER"); high bits are masked; an unknown key -> "OTHER". Pure. */
static void test_usb_boot_sense_key_name(void)
{
    TEST_ASSERT(sk_streq(msc_sense_key_name(SCSI_SK_NO_SENSE), "NO SENSE"), "0x0 name");
    TEST_ASSERT(sk_streq(msc_sense_key_name(SCSI_SK_RECOVERED), "RECOVERED"), "0x1 name");
    TEST_ASSERT(sk_streq(msc_sense_key_name(SCSI_SK_NOT_READY), "NOT READY"), "0x2 name");
    TEST_ASSERT(sk_streq(msc_sense_key_name(SCSI_SK_MEDIUM_ERROR), "MEDIUM ERROR"), "0x3 name");
    TEST_ASSERT(sk_streq(msc_sense_key_name(SCSI_SK_HARDWARE_ERROR), "HARDWARE ERROR"), "0x4 name");
    TEST_ASSERT(sk_streq(msc_sense_key_name(SCSI_SK_ILLEGAL_REQUEST), "ILLEGAL REQUEST"), "0x5 name");
    TEST_ASSERT(sk_streq(msc_sense_key_name(SCSI_SK_UNIT_ATTENTION), "UNIT ATTENTION"), "0x6 name");
    TEST_ASSERT(sk_streq(msc_sense_key_name(SCSI_SK_DATA_PROTECT), "DATA PROTECT"), "0x7 name");
    TEST_ASSERT(sk_streq(msc_sense_key_name(SCSI_SK_BLANK_CHECK), "BLANK CHECK"), "0x8 name");
    TEST_ASSERT(sk_streq(msc_sense_key_name(SCSI_SK_ABORTED_COMMAND), "ABORTED COMMAND"), "0xB name");
    /* High bits masked off (the sense byte carries FILEMARK/EOM/ILI flags). */
    TEST_ASSERT(sk_streq(msc_sense_key_name(0xE6), "UNIT ATTENTION"), "high bits masked");
    /* Unknown/reserved key. */
    TEST_ASSERT(sk_streq(msc_sense_key_name(0x0F), "OTHER"), "unknown key -> OTHER");
}

/* A wrapper is complete only at its exact size: a 12-byte CSW (status byte
 * missing) must not read as PASS. */
static void test_msc_wrapper_complete(void)
{
    TEST_ASSERT_EQ((uint64_t)msc_wrapper_complete(XHCI_TRB_CC_SUCCESS, 13, USB_MSC_CSW_SIZE), 1u,
                   "full CSW accepted");
    TEST_ASSERT_EQ((uint64_t)msc_wrapper_complete(XHCI_TRB_CC_SHORT_PKT, 12, USB_MSC_CSW_SIZE), 0u,
                   "CSW missing its status byte refused");
    TEST_ASSERT_EQ((uint64_t)msc_wrapper_complete(XHCI_TRB_CC_SUCCESS, 0, USB_MSC_CSW_SIZE), 0u,
                   "empty CSW refused");
    TEST_ASSERT_EQ((uint64_t)msc_wrapper_complete(XHCI_TRB_CC_STALL, 13, USB_MSC_CSW_SIZE), 0u,
                   "stalled transfer refused");
}

/* msc_tur_decide(rc, rs_rc, cls) maps a TEST UNIT READY result (+ REQUEST SENSE
 * status and sense class on FAIL) to the readiness-poll action. PASS -> READY;
 * any non-FAIL TUR failure (phase 2, transport < 0, out-of-range) -> ABORT (BOT
 * pipe desync); FAIL with a REQUEST SENSE phase/transport failure (rs_rc neither
 * PASS nor FAIL) -> ABORT (pipe desynced during recovery); FAIL + rs_rc FAIL
 * (framed command failure, pipe synced) -> GIVEUP; FAIL + rs_rc PASS +
 * UNRECOVERABLE -> GIVEUP (hard SCSI error, pipe healthy, init continues); FAIL
 * + rs_rc PASS + transient -> WAIT. The ABORT/GIVEUP split is load-bearing:
 * only a desynced pipe aborts init, a hard sense error must not strand a device
 * whose pipe is still usable. Pure -- no hardware needed. */
static void test_usb_boot_tur_decide(void)
{
    /* Ready: sense + rs_rc are irrelevant on PASS. */
    TEST_ASSERT_EQ(msc_tur_decide(USB_CSW_STATUS_PASS, USB_CSW_STATUS_PASS,
                                  MSC_ERR_UNRECOVERABLE),
                   MSC_TUR_READY, "CSW PASS -> READY (sense ignored)");

    /* Non-FAIL TUR failures are a desynced BOT pipe -> ABORT, never a retry. */
    TEST_ASSERT_EQ(msc_tur_decide(USB_CSW_STATUS_PHASE, USB_CSW_STATUS_PASS,
                                  MSC_ERR_OK),
                   MSC_TUR_ABORT, "CSW PHASE error -> ABORT");
    TEST_ASSERT_EQ(msc_tur_decide(-1, USB_CSW_STATUS_PASS, MSC_ERR_OK),
                   MSC_TUR_ABORT, "transport error (rc<0) -> ABORT");
    TEST_ASSERT_EQ(msc_tur_decide(99, USB_CSW_STATUS_PASS, MSC_ERR_WAIT_RETRY),
                   MSC_TUR_ABORT, "out-of-range status -> ABORT");

    /* TUR FAIL but REQUEST SENSE itself desynced the pipe (phase/transport, NOT
     * a plain CSW FAIL) -> ABORT, even though the collapsed class reads
     * UNRECOVERABLE. */
    TEST_ASSERT_EQ(msc_tur_decide(USB_CSW_STATUS_FAIL, USB_CSW_STATUS_PHASE,
                                  MSC_ERR_UNRECOVERABLE),
                   MSC_TUR_ABORT, "FAIL + REQUEST SENSE phase error -> ABORT");
    TEST_ASSERT_EQ(msc_tur_decide(USB_CSW_STATUS_FAIL, -1,
                                  MSC_ERR_UNRECOVERABLE),
                   MSC_TUR_ABORT, "FAIL + REQUEST SENSE transport fail -> ABORT");
    /* REQUEST SENSE returned a framed CSW FAIL (anomalous, but pipe synced):
     * GIVEUP (continue), not ABORT -- the pipe is not desynced. */
    TEST_ASSERT_EQ(msc_tur_decide(USB_CSW_STATUS_FAIL, USB_CSW_STATUS_FAIL,
                                  MSC_ERR_UNRECOVERABLE),
                   MSC_TUR_GIVEUP, "FAIL + REQUEST SENSE CSW FAIL -> GIVEUP");

    /* FAIL + REQUEST SENSE PASS: the sense class drives the action. A hard
     * error gives up but the pipe stays healthy (GIVEUP) so init continues. */
    TEST_ASSERT_EQ(msc_tur_decide(USB_CSW_STATUS_FAIL, USB_CSW_STATUS_PASS,
                                  MSC_ERR_UNRECOVERABLE),
                   MSC_TUR_GIVEUP, "FAIL + sense UNRECOVERABLE -> GIVEUP");
    TEST_ASSERT_EQ(msc_tur_decide(USB_CSW_STATUS_FAIL, USB_CSW_STATUS_PASS,
                                  MSC_ERR_WAIT_RETRY),
                   MSC_TUR_WAIT, "FAIL + NOT READY -> WAIT");
    TEST_ASSERT_EQ(msc_tur_decide(USB_CSW_STATUS_FAIL, USB_CSW_STATUS_PASS,
                                  MSC_ERR_RETRY_NOW),
                   MSC_TUR_WAIT, "FAIL + UNIT ATTENTION -> WAIT");
    TEST_ASSERT_EQ(msc_tur_decide(USB_CSW_STATUS_FAIL, USB_CSW_STATUS_PASS,
                                  MSC_ERR_OK),
                   MSC_TUR_WAIT, "FAIL + NO SENSE/recovered -> WAIT");
}

/* msc_cc_is_halt flags exactly the four endpoint-halting xHCI completion codes
 * (STALL, BABBLE, USB transaction, data buffer) as recoverable; everything else
 * (success, short packet, the CC-5 hole, timeout, all other codes) is not.
 * Exhaustive over the full 0..255 completion-code domain so a range-bug
 * (e.g. cc >= DATA_BUFFER && cc <= STALL, which would wrongly include CC 5)
 * cannot pass; the predicate gates whether endpoint halt recovery runs. Pure. */
static void test_usb_boot_cc_is_halt(void)
{
    /* Named positives/negatives first for readability. */
    TEST_ASSERT(msc_cc_is_halt(XHCI_TRB_CC_STALL), "STALL is a recoverable halt");
    TEST_ASSERT(msc_cc_is_halt(XHCI_TRB_CC_BABBLE), "BABBLE is a recoverable halt");
    TEST_ASSERT(msc_cc_is_halt(XHCI_TRB_CC_USB_TXN), "USB txn err is a recoverable halt");
    TEST_ASSERT(msc_cc_is_halt(XHCI_TRB_CC_DATA_BUFFER),
                "data buffer err is a recoverable halt");
    TEST_ASSERT(!msc_cc_is_halt(XHCI_TRB_CC_SUCCESS), "SUCCESS is not a halt");
    TEST_ASSERT(!msc_cc_is_halt(5), "CC 5 (between USB_TXN and STALL) is not a halt");

    /* Exhaustive: assert the iff contract for every completion-code value. */
    int cc;
    for (cc = 0; cc <= 0xFF; cc++) {
        int expected = (cc == XHCI_TRB_CC_STALL || cc == XHCI_TRB_CC_BABBLE ||
                        cc == XHCI_TRB_CC_USB_TXN || cc == XHCI_TRB_CC_DATA_BUFFER);
        TEST_ASSERT_EQ(msc_cc_is_halt((uint8_t)cc) ? 1 : 0, expected,
                       "msc_cc_is_halt matches the halt-CC set over 0..255");
    }
}

/* msc_residue_short: a CSW residue is a disallowed short transfer only for an
 * exact-length command (residue != 0); allocation-length commands tolerate a
 * short reply. Pure. */
static void test_usb_boot_residue_short(void)
{
    TEST_ASSERT(!msc_residue_short(1, 0), "exact-len, residue 0 -> not short");
    TEST_ASSERT(msc_residue_short(1, 1), "exact-len, residue 1 -> short");
    TEST_ASSERT(msc_residue_short(1, 4096), "exact-len, large residue -> short");
    TEST_ASSERT(!msc_residue_short(0, 0), "alloc-len, residue 0 -> not short");
    TEST_ASSERT(!msc_residue_short(0, 8), "alloc-len, residue 8 -> tolerated");
}

/* The command gate's wait ends after 30 s on the clock even when each sleep
 * lasted a whole 10 ms tick, and after 30000 sleeps when the clock stood still. */
static void test_msc_gate_wait_bound(void)
{
    const uint64_t s = 5000000000ull, ms = 1000000ull;

    TEST_ASSERT_EQ(msc_gate_wait_over(s, s + 29999 * ms, 2999), 0,
                   "29.999 s, 2999 tick-long sleeps: still waiting");
    TEST_ASSERT_EQ(msc_gate_wait_over(s, s + 30000 * ms, 3000), 1,
                   "30 s of 10 ms ticks ends the wait at 3000 sleeps, not 30000");
    TEST_ASSERT_EQ(msc_gate_wait_over(s, s, 29999), 0, "a stopped clock: 29999 sleeps still wait");
    TEST_ASSERT_EQ(msc_gate_wait_over(s, s, 30000), 1, "a stopped clock: 30000 measured sleeps end it");
    TEST_ASSERT_EQ(msc_gate_wait_over(s, s - 1, 10), 0, "a clock reading before the start is no time passed");
}

/* Before the scheduler there is no thread, so the gate knows its holder by CPU:
 * the same CPU matches, another CPU (real contention) does not, and no CPU token
 * equals a thread's. */
static void test_msc_gate_owner_before_scheduler(void)
{
    static uint64_t fake_thread[4];
    const struct thread *t = (const struct thread *)(void *)fake_thread;

    TEST_ASSERT(msc_gate_owner_token(NULL, 0) != 0, "CPU 0 with no thread has a holder token");
    TEST_ASSERT_EQ(msc_gate_owner_token(NULL, 3) & 1u, (uintptr_t)1, "a CPU token carries bit 0");
    TEST_ASSERT(msc_gate_owner_token(NULL, 0) != msc_gate_owner_token(NULL, 1), "another CPU is contention");
    TEST_ASSERT_EQ(msc_gate_owner_token(t, 0), (uintptr_t)t, "once threads run, the thread is the holder");
    TEST_ASSERT(msc_gate_owner_token(t, 0) != msc_gate_owner_token(NULL, 0), "a CPU token is never a thread's");
}

/* A command issued from inside a held command on the same device (a log line
 * reaching a file on that drive) is refused at once, not left waiting. */
static void test_msc_gate_refuses_its_holder(void)
{
    const int idx = XHCI_MAX_DEVICES - 1;
    uint64_t t0;

    if (!thread_current()) {
        TEST_SKIP("no current thread");
        return;
    }
    TEST_ASSERT_EQ(msc_gate_acquire(idx), 0, "the free gate is taken");
    t0 = uptime_ns();
    TEST_ASSERT_EQ(msc_gate_acquire(idx), -1, "the holder's nested command is refused");
    TEST_ASSERT(uptime_ns() - t0 < 1000000000ull, "at once, without waiting out the budget");
    msc_gate_release(idx);
    TEST_ASSERT_EQ(msc_gate_acquire(idx), 0, "released, it is taken again");
    msc_gate_release(idx);
    TEST_ASSERT_EQ(msc_gate_acquire(-1), -1, "a bad index is refused");
}

/* msc_host_short: the host-observed byte count is the authoritative short-
 * transfer guard for exact-length commands (transferred < requested), catching
 * a flaky device that under-delivers data but misreports the CSW residue.
 * Allocation-length commands tolerate a host short. Pure. */
static void test_usb_boot_host_short(void)
{
    TEST_ASSERT(!msc_host_short(1, 512, 512), "exact-len, full transfer -> not short");
    TEST_ASSERT(msc_host_short(1, 512, 256), "exact-len, half transfer -> short");
    TEST_ASSERT(msc_host_short(1, 512, 0), "exact-len, nothing -> short");
    TEST_ASSERT(!msc_host_short(0, 36, 18), "alloc-len, short transfer -> tolerated");
    TEST_ASSERT(!msc_host_short(1, 0, 0), "exact-len, no-data command -> not short");
    TEST_ASSERT(!msc_host_short(1, 512, 513), "exact-len, over-transfer -> not short");
}

/* msc_scsi_retry_decide(rc, rs_rc, cls, exact_short) maps a BOT result (+ the
 * REQUEST SENSE status/class on FAIL) to the whole-command retry action. The
 * `_OK` shorthand below means rs_rc = USB_CSW_STATUS_PASS (REQUEST SENSE not
 * issued or read cleanly). Pure. */
static void test_usb_boot_scsi_retry_decide(void)
{
    const int P = USB_CSW_STATUS_PASS;   /* rs_rc when no/clean REQUEST SENSE */

    /* PASS: residue policy drives DONE vs fail-safe FAIL. */
    TEST_ASSERT_EQ(msc_scsi_retry_decide(USB_CSW_STATUS_PASS, P, MSC_ERR_OK, 0),
                   MSC_CMD_DONE, "PASS, not short -> DONE");
    TEST_ASSERT_EQ(msc_scsi_retry_decide(USB_CSW_STATUS_PASS, P, MSC_ERR_OK, 1),
                   MSC_CMD_FAIL, "PASS, exact-short -> FAIL (fail-safe)");

    /* Phase error: msc_bot_command already verified the BOT reset -> retry. */
    TEST_ASSERT_EQ(msc_scsi_retry_decide(USB_CSW_STATUS_PHASE, P, MSC_ERR_OK, 0),
                   MSC_CMD_RETRY, "PHASE -> RETRY");

    /* Transport / out-of-range: pipe state unknown -> reset before retry. */
    TEST_ASSERT_EQ(msc_scsi_retry_decide(-1, P, MSC_ERR_OK, 0),
                   MSC_CMD_RESET_RETRY, "transport <0 -> RESET_RETRY");
    TEST_ASSERT_EQ(msc_scsi_retry_decide(99, P, MSC_ERR_OK, 0),
                   MSC_CMD_RESET_RETRY, "out-of-range -> RESET_RETRY");

    /* CSW FAIL with a cleanly-read sense: the sense class drives the action. */
    TEST_ASSERT_EQ(msc_scsi_retry_decide(USB_CSW_STATUS_FAIL, P, MSC_ERR_UNRECOVERABLE, 0),
                   MSC_CMD_FAIL, "FAIL + UNRECOVERABLE -> FAIL");
    TEST_ASSERT_EQ(msc_scsi_retry_decide(USB_CSW_STATUS_FAIL, P, MSC_ERR_WAIT_RETRY, 0),
                   MSC_CMD_RETRY_WAIT, "FAIL + NOT READY -> RETRY_WAIT");
    TEST_ASSERT_EQ(msc_scsi_retry_decide(USB_CSW_STATUS_FAIL, P, MSC_ERR_RETRY_NOW, 0),
                   MSC_CMD_RETRY, "FAIL + UNIT ATTENTION -> RETRY");
    /* The load-bearing case: a CSW FAIL whose sense is benign (NO SENSE /
     * recovered) must RETRY, never report success. */
    TEST_ASSERT_EQ(msc_scsi_retry_decide(USB_CSW_STATUS_FAIL, P, MSC_ERR_OK, 0),
                   MSC_CMD_RETRY, "FAIL + NO SENSE -> RETRY (never DONE)");

    /* CSW FAIL but the REQUEST SENSE probe itself hit a phase/transport failure
     * (rs_rc neither PASS nor a framed FAIL) -> the pipe may be desynced, so
     * RESET_RETRY regardless of the collapsed (unreadable) sense class. A framed
     * REQUEST SENSE CSW FAIL (rs_rc == FAIL) keeps the pipe synced -> the class
     * (UNRECOVERABLE) drives -> FAIL. */
    TEST_ASSERT_EQ(msc_scsi_retry_decide(USB_CSW_STATUS_FAIL, USB_CSW_STATUS_PHASE,
                                         MSC_ERR_UNRECOVERABLE, 0),
                   MSC_CMD_RESET_RETRY, "FAIL + RS phase error -> RESET_RETRY");
    TEST_ASSERT_EQ(msc_scsi_retry_decide(USB_CSW_STATUS_FAIL, -1,
                                         MSC_ERR_UNRECOVERABLE, 0),
                   MSC_CMD_RESET_RETRY, "FAIL + RS transport fail -> RESET_RETRY");
    TEST_ASSERT_EQ(msc_scsi_retry_decide(USB_CSW_STATUS_FAIL, USB_CSW_STATUS_FAIL,
                                         MSC_ERR_UNRECOVERABLE, 0),
                   MSC_CMD_FAIL, "FAIL + RS framed FAIL (synced) -> FAIL");

    /* Invariant: on PASS the sense class is IRRELEVANT -- only exact_short
     * decides DONE vs FAIL (a regression that read cls before rc would break). */
    TEST_ASSERT_EQ(msc_scsi_retry_decide(USB_CSW_STATUS_PASS, P, MSC_ERR_UNRECOVERABLE, 0),
                   MSC_CMD_DONE, "PASS, UNRECOVERABLE sense ignored -> DONE");
    TEST_ASSERT_EQ(msc_scsi_retry_decide(USB_CSW_STATUS_PASS, P, MSC_ERR_WAIT_RETRY, 1),
                   MSC_CMD_FAIL, "PASS exact-short, sense ignored -> FAIL");

    /* Invariant: on a non-FAIL status, rs_rc/cls/exact_short are IRRELEVANT. */
    TEST_ASSERT_EQ(msc_scsi_retry_decide(USB_CSW_STATUS_PHASE, -1, MSC_ERR_UNRECOVERABLE, 1),
                   MSC_CMD_RETRY, "PHASE, other inputs ignored -> RETRY");
    TEST_ASSERT_EQ(msc_scsi_retry_decide(-1, -1, MSC_ERR_UNRECOVERABLE, 1),
                   MSC_CMD_RESET_RETRY, "transport, other inputs ignored -> RESET_RETRY");

    /* Invariant: on CSW FAIL with a synced sense, exact_short is IRRELEVANT --
     * the sense class drives the action. */
    TEST_ASSERT_EQ(msc_scsi_retry_decide(USB_CSW_STATUS_FAIL, P, MSC_ERR_WAIT_RETRY, 1),
                   MSC_CMD_RETRY_WAIT, "FAIL exact_short ignored -> RETRY_WAIT");
    TEST_ASSERT_EQ(msc_scsi_retry_decide(USB_CSW_STATUS_FAIL, P, MSC_ERR_RETRY_NOW, 1),
                   MSC_CMD_RETRY, "FAIL exact_short ignored -> RETRY");
}

/* usb_legacy_classify(cls, sub, prog_if) maps a PCI identity triple to the
 * legacy USB controller class used for the no-xHCI fallback diagnostic. Pure.
 * Class 0x0C / subclass 0x03 is the USB controller; prog-if selects the HCD
 * kind (0x00 UHCI, 0x10 OHCI, 0x20 EHCI, 0x30 xHCI -> NONE). */
static void test_usb_legacy_classify(void)
{
    TEST_ASSERT_EQ(usb_legacy_classify(0x0C, 0x03, USB_PROGIF_UHCI),
                   USB_LEGACY_UHCI, "0C/03/00 -> UHCI");
    TEST_ASSERT_EQ(usb_legacy_classify(0x0C, 0x03, USB_PROGIF_OHCI),
                   USB_LEGACY_OHCI, "0C/03/10 -> OHCI");
    TEST_ASSERT_EQ(usb_legacy_classify(0x0C, 0x03, USB_PROGIF_EHCI),
                   USB_LEGACY_EHCI, "0C/03/20 -> EHCI");
    /* xHCI is handled by the real driver, not the legacy fallback. */
    TEST_ASSERT_EQ(usb_legacy_classify(0x0C, 0x03, USB_PROGIF_XHCI),
                   USB_LEGACY_NONE, "0C/03/30 (xHCI) -> NONE");
    /* Unknown prog-if under the USB subclass is not a known legacy HCD. */
    TEST_ASSERT_EQ(usb_legacy_classify(0x0C, 0x03, 0xFE),
                   USB_LEGACY_NONE, "0C/03/FE (unknown) -> NONE");
    /* Wrong class / subclass is never a USB controller, even at a USB prog-if. */
    TEST_ASSERT_EQ(usb_legacy_classify(0x01, 0x06, USB_PROGIF_EHCI),
                   USB_LEGACY_NONE, "SATA (01/06) at EHCI prog-if -> NONE");
    TEST_ASSERT_EQ(usb_legacy_classify(0x0C, 0x05, USB_PROGIF_EHCI),
                   USB_LEGACY_NONE, "0C/05 (SMBus) at EHCI prog-if -> NONE");
    /* Class gate enforced INDEPENDENTLY of subclass/prog-if: a non-USB class
     * with the USB subclass + a legacy prog-if must still be NONE (guards a
     * regression that keyed only on subclass + prog-if). */
    TEST_ASSERT_EQ(usb_legacy_classify(0x01, 0x03, USB_PROGIF_EHCI),
                   USB_LEGACY_NONE, "01/03/20 (wrong class, USB subclass) -> NONE");

    /* Name mapping round-trips the four classes. */
    TEST_ASSERT(usb_legacy_class_name(USB_LEGACY_EHCI)[0] == 'E', "EHCI name");
    TEST_ASSERT(usb_legacy_class_name(USB_LEGACY_NONE)[0] == 'n', "NONE -> none");
}

/* usb_speed_name + usb_boot_report_device_class are the pure field formatters
 * for the USB boot diagnostic report. Pure -- no live controller needed. */
static void test_usb_boot_report_fields(void)
{
    /* Speed names: EXACT tokens (a regression to "LOW"/"FULL"/etc must fail). */
    TEST_ASSERT(sk_streq(usb_speed_name(USB_SPEED_LOW), "LS"), "LOW -> LS");
    TEST_ASSERT(sk_streq(usb_speed_name(USB_SPEED_FULL), "FS"), "FULL -> FS");
    TEST_ASSERT(sk_streq(usb_speed_name(USB_SPEED_HIGH), "HS"), "HIGH -> HS");
    TEST_ASSERT(sk_streq(usb_speed_name(USB_SPEED_SUPER), "SS"), "SUPER -> SS");
    TEST_ASSERT(sk_streq(usb_speed_name(USB_SPEED_SUPER_PLUS), "SS+"), "SUPER_PLUS -> SS+");
    TEST_ASSERT(sk_streq(usb_speed_name(0), "?"), "0 (unset) -> ?");
    TEST_ASSERT(sk_streq(usb_speed_name(99), "?"), "unknown -> ?");

    /* Class tag: MSC wins over HID, then HID, then other. EXACT tokens. */
    TEST_ASSERT(sk_streq(usb_boot_report_device_class(1, 0), "MSC"), "is_msc -> MSC");
    TEST_ASSERT(sk_streq(usb_boot_report_device_class(0, 1), "HID"), "is_hid -> HID");
    TEST_ASSERT(sk_streq(usb_boot_report_device_class(0, 0), "other"), "neither -> other");
    TEST_ASSERT(sk_streq(usb_boot_report_device_class(1, 1), "MSC"), "msc+hid -> MSC (msc first)");
}

void test_register_usb_boot(void)
{
    test_suite_register_cat("usb-msc: CBW/CSW complete only at exact size",
                            test_msc_wrapper_complete, TEST_CAT_STORAGE);
    test_suite_register_cat("usb-boot: report field formatters",
                            test_usb_boot_report_fields, TEST_CAT_STORAGE);
    test_suite_register_cat("usb-boot: legacy controller classification",
                            test_usb_legacy_classify, TEST_CAT_STORAGE);
    test_suite_register_cat("usb: controller count + MSC geometry",
                            test_usb_count_and_geometry, TEST_CAT_STORAGE);
    test_suite_register_cat("usb-boot: SCSI sense classification",
                            test_usb_boot_sense_classify, TEST_CAT_STORAGE);
    test_suite_register_cat("usb-boot: SCSI sense key names",
                            test_usb_boot_sense_key_name, TEST_CAT_STORAGE);
    test_suite_register_cat("usb-boot: TEST UNIT READY poll decision",
                            test_usb_boot_tur_decide, TEST_CAT_STORAGE);
    test_suite_register_cat("usb-boot: stall completion-code classification",
                            test_usb_boot_cc_is_halt, TEST_CAT_STORAGE);
    test_suite_register_cat("usb-boot: CSW residue short-transfer policy",
                            test_usb_boot_residue_short, TEST_CAT_STORAGE);
    test_suite_register_cat("usb-boot: the command gate waits 30 s by the clock",
                            test_msc_gate_wait_bound, TEST_CAT_STORAGE);
    test_suite_register_cat("usb-boot: the gate knows its holder before the scheduler",
                            test_msc_gate_owner_before_scheduler, TEST_CAT_STORAGE);
    test_suite_register_cat("usb-boot: a gate holder's own nested command is refused",
                            test_msc_gate_refuses_its_holder, TEST_CAT_STORAGE);
    test_suite_register_cat("usb-boot: host-observed short-transfer policy",
                            test_usb_boot_host_short, TEST_CAT_STORAGE);
    test_suite_register_cat("usb-boot: SCSI whole-command retry decision",
                            test_usb_boot_scsi_retry_decide, TEST_CAT_STORAGE);
}

#endif /* KERNEL_TESTS */
