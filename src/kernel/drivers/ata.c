/* ============================================================================
 * ata.c -- ATA PIO Disk Driver
 *
 * Detects ATA drives on the primary bus and provides PIO-mode sector
 * read/write using LBA28 addressing.
 *
 * Primary bus I/O ports:
 *   0x1F0 -- Data register (16-bit)
 *   0x1F1 -- Error / Features
 *   0x1F2 -- Sector count
 *   0x1F3 -- LBA low (bits 0-7)
 *   0x1F4 -- LBA mid (bits 8-15)
 *   0x1F5 -- LBA high (bits 16-23)
 *   0x1F6 -- Drive/Head (bits 24-27 of LBA + drive select)
 *   0x1F7 -- Status (read) / Command (write)
 *   0x3F6 -- Alternate status / Device control
 * ============================================================================ */

#include "kernel/drivers/ata.h"
#include "kernel/klog.h"
#include "kernel/boot_probe.h"
#include "kernel/timer.h"
#include "kernel/time/mono_clock.h"
#include "kernel/sched/mutex.h"
#include "kernel/sched/event.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/task.h"
/* Primary ATA bus ports */
#define ATA_DATA       0x1F0
#define ATA_ERROR      0x1F1
#define ATA_SECT_CNT   0x1F2
#define ATA_LBA_LO     0x1F3
#define ATA_LBA_MID    0x1F4
#define ATA_LBA_HI     0x1F5
#define ATA_DRIVE_HEAD 0x1F6
#define ATA_STATUS     0x1F7
#define ATA_COMMAND    0x1F7
#define ATA_ALT_STATUS 0x3F6
#define ATA_DEV_CTRL   0x3F6

/* ATA commands */
#define ATA_CMD_IDENTIFY     0xEC
#define ATA_CMD_READ_SECTORS 0x20
#define ATA_CMD_WRITE_SECTORS 0x30
#define ATA_CMD_CACHE_FLUSH  0xE7

/* Status register bits */
#define ATA_SR_BSY   0x80   /* Busy */
#define ATA_SR_DRDY  0x40   /* Drive ready */
#define ATA_SR_DF    0x20   /* Drive fault */
#define ATA_SR_DSC   0x10   /* Drive seek complete */
#define ATA_SR_DRQ   0x08   /* Data request */
#define ATA_SR_CORR  0x04   /* Corrected data */
#define ATA_SR_IDX   0x02   /* Index */
#define ATA_SR_ERR   0x01   /* Error */

#ifdef KERNEL_TESTS
/* A fake channel: while set, the byte ports go to it, not the hardware. */
static const struct ata_test_io *s_ata_test_io;
#endif

/* Inline port I/O */
static inline void outb(uint16_t port, uint8_t val)
{
#ifdef KERNEL_TESTS
    if (s_ata_test_io) {
        s_ata_test_io->out(port, val);
        return;
    }
#endif
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t ret;
#ifdef KERNEL_TESTS
    if (s_ata_test_io)
        return s_ata_test_io->in(port);
#endif
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline uint16_t inw(uint16_t port)
{
    uint16_t ret;
#ifdef KERNEL_TESTS
    if (s_ata_test_io)
        return s_ata_test_io->in16 ? s_ata_test_io->in16(port) : 0u;
#endif
    __asm__ volatile ("inw %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline void outw(uint16_t port, uint16_t val)
{
#ifdef KERNEL_TESTS
    if (s_ata_test_io) {
        if (s_ata_test_io->out16)
            s_ata_test_io->out16(port, val);
        return;
    }
#endif
    __asm__ volatile ("outw %0, %1" : : "a"(val), "Nd"(port));
}

/* Detected drives */
static struct ata_drive drives[2];  /* [0] = master, [1] = slave */

/* The primary channel's task file is one set of registers shared by every
 * command: a read, write or flush is a sequence of register writes, a command
 * and a data or completion phase, and another CPU's command landing inside
 * that sequence rewrites the drive/head register (LBA bits 24-27) under it,
 * so a write lands on the wrong sector. One transaction at a time holds the
 * channel, from its first register write to its completion. The channel is a
 * mutex: a waiter that can sleep blocks on it until its budget ends, and the
 * mutex lends the waiter's priority to the owner, so a higher-priority waiter
 * never keeps a preempted owner from finishing its transaction (a polling
 * waiter stays runnable and, on one CPU, starved the owner until the budget
 * ran out). A spinlock would hold IRQs off across a PIO transfer. */
#define ATA_COMMAND_SECTORS 256u         /* the most one command takes; its 8-bit count is then 0 */
#define ATA_LBA28_SECTORS   0x10000000u
#define ATA_TRANSACTION_MS 5000u   /* from the wait for the channel to the completion */
static mutex_t s_ata_channel = MUTEX_INIT("ata_channel");
static uint32_t s_ata_budget_ms = ATA_TRANSACTION_MS;
#ifdef KERNEL_TESTS
static uint32_t s_ata_test_transactions;   /* transactions that took the channel */
static uint8_t s_ata_test_skew_at;          /* ATA_TEST_SKEW_*: where the caller is preempted */
static uint64_t s_ata_test_skew_ns;         /* time the test says passed while preempted */
static volatile uint8_t s_ata_test_holding; /* the holder thread owns the channel */
static volatile uint8_t s_ata_test_release; /* the test lets the holder go */
static uint32_t s_ata_test_hold_ms;         /* the holder's own hold, 0 = until released */
static int s_ata_test_reset_held = -1;      /* the last reset log: 1 channel held, 0 given back */
#endif

/* The driver's one clock. uptime_ns() alone can be up to eight ticks behind
 * where the PM timer is the clock; it serves where there is no mono_ns(). */
static uint64_t ata_now_ns(void)
{
    uint64_t ns = mono_ns();

    return ns ? ns : uptime_ns();
}

/* Whether a take that started at `start` (ata_now_ns) has spent its budget.
 * With no clock running nothing was waited for, so nothing is spent. */
static int ata_channel_expired(uint64_t start, uint32_t wait_ms)
{
    uint64_t now = ata_now_ns();

#ifdef KERNEL_TESTS
    now += s_ata_test_skew_ns;
#endif
    if (start == 0 && now == 0)
        return 0;
    return now - start >= (uint64_t)wait_ms * 1000000ull;
}

/* A caller that can sleep: a thread at PASSIVE or APC level, with a clock
 * to bound the sleep. Interrupts may be off, as they are in a system call
 * entered through INT 0x2E or INT 0x80: the wait blocks the thread and
 * switches away, and the threads that run meanwhile have them on. */
static int ata_channel_can_block(uint64_t start)
{
    return start != 0 && KeGetCurrentIrql() <= APC_LEVEL && thread_current() != NULL;
}

/* One transaction: when it must be over (ata_now_ns; 0 for a caller that
 * cannot sleep, whose polls are counted instead), and the status a channel
 * reset found. The deadline is set once, as the caller starts to wait for the
 * channel, and covers the idle check, every data phase and the completion. It
 * bounds waiting: nothing waits past it for a device that is not ready. A
 * preemption can still make a step that waits for nothing run late, by the
 * length of that preemption. */
struct ata_txn {
    uint64_t deadline;
    int      reset;
};
#define ATA_NO_RESET (-1)

#define ATA_POLL_LIMIT 100000u   /* status reads allowed with no deadline */
#define ATA_POLL_SPIN  1000u     /* status reads (about 1 ms) before sleeping between them */
#define ATA_POLL_NAP_NS 1000000ull /* that sleep */

/* Whether to read the status again, asked after a read that decided nothing,
 * so a device that is ready passes however late it is asked. Past a short
 * spin the thread sleeps between reads: a drive may take seconds over a cache
 * flush, and spinning at the caller's priority would keep others off the CPU. */
static int ata_poll_again(uint64_t deadline, uint32_t *polls)
{
    uint64_t now;

    ++*polls;
    if (deadline == 0)
        return *polls < ATA_POLL_LIMIT;
    now = ata_now_ns();
    if (now >= deadline)
        return 0;
    if (*polls >= ATA_POLL_SPIN) {
        event_t nap;
        uint64_t wake = deadline - now < ATA_POLL_NAP_NS ? deadline : now + ATA_POLL_NAP_NS;

        event_init(&nap, "ata_poll", EVENT_MANUAL_RESET, 0);
        (void)event_wait_deadline(&nap, wake);
    }
    return 1;
}

static int ata_channel_take(struct ata_txn *txn)
{
    uint32_t wait_ms = s_ata_budget_ms;
    uint64_t start = ata_now_ns();
    int got;

    txn->reset = ATA_NO_RESET;
    txn->deadline = 0;

    /* The budget is elapsed time on the monotonic clock. A caller that gets
     * the channel past its budget gives it back even if it just came free:
     * the caller has been told how long a transaction may wait, and starting
     * one late breaks that. The budget is judged after the channel is taken,
     * not before: a caller preempted between a check and taking it would
     * otherwise start late. A caller that cannot sleep (early boot, a raised
     * IRQL) tries once and fails on contention: polling would hold the CPU
     * the owner needs, with a clock that may not advance while it polls. */
#ifdef KERNEL_TESTS
    if (s_ata_test_skew_at == ATA_TEST_SKEW_BEFORE)
        s_ata_test_skew_ns = (uint64_t)wait_ms * 1000000ull;
#endif
    if (wait_ms != 0 && ata_channel_can_block(start)) {
        txn->deadline = start + (uint64_t)wait_ms * 1000000ull;
        got = mutex_lock_deadline(&s_ata_channel, txn->deadline);
    }
    else
        got = mutex_trylock(&s_ata_channel);
    if (!got)
        return -1;
#ifdef KERNEL_TESTS
    if (s_ata_test_skew_at == ATA_TEST_SKEW_AFTER)
        s_ata_test_skew_ns = (uint64_t)wait_ms * 1000000ull;
#endif
    if (wait_ms != 0 && ata_channel_expired(start, wait_ms)) {
        mutex_unlock(&s_ata_channel);
        return -1;
    }
#ifdef KERNEL_TESTS
    s_ata_test_transactions++;
#endif
    return 0;
}

static void ata_channel_give(void)
{
    mutex_unlock(&s_ata_channel);
}

/* --- 400ns delay by reading alternate status 4 times --- */
static void ata_delay(void)
{
    inb(ATA_ALT_STATUS);
    inb(ATA_ALT_STATUS);
    inb(ATA_ALT_STATUS);
    inb(ATA_ALT_STATUS);
}

/* Software reset of the channel, by the times the ATA standard sets: SRST
 * held for 5 us, and no status register read until 2 ms after it is let go. A
 * controller may ignore a shorter one, or show a passing idle status. SRST is
 * let go whatever the clock did. The caller then waits for BSY to clear.
 * Returns -1 when the times could not be shown to have passed. */
#define ATA_SRST        0x04u
#define ATA_SRST_US     5u
#define ATA_SRST_OFF_US 2000u
/* More than a reset takes at worst: both waits run twice, when the clock moves to
 * another counter at their very end, each time after the old one is found dead. */
#define ATA_SRST_NEED_NS 8000000ull
_Static_assert(2u * (TIMER_STALL_DEAD_MAX_NS + (ATA_SRST_US + ATA_SRST_OFF_US) * 1000ull) <= ATA_SRST_NEED_NS,
               "a reset that loses its counter part way must fit the time it is admitted with");
static int ata_stall_us(uint32_t us)
{
#ifdef KERNEL_TESTS
    if (s_ata_test_io && s_ata_test_io->stall)
        return s_ata_test_io->stall(us);
#endif
    return timer_stall_us(us);
}

static int ata_soft_reset(void)
{
    int rc;

    outb(ATA_DEV_CTRL, ATA_SRST);
    rc = ata_stall_us(ATA_SRST_US);
    outb(ATA_DEV_CTRL, 0x00);
    /* A reset that was not held long enough, as when no counter can time it and
     * the wait failed at once, is done again before any status is read, so there
     * is nothing to wait for. */
    return rc != 0 ? -1 : ata_stall_us(ATA_SRST_OFF_US);
}

/* What one owner of the channel leaves for the next. Guarded by s_ata_channel.
 * READY      the last command ended, or the disk may still end it by itself.
 * STUCK      found busy with no time left for a reset, or asking for data after an
 *            error: looked at once, then reset.
 * RESET_DUE  a reset was not measured, not passed or overdue: no status is
 *            read and nothing is trusted before another, measured reset.
 * RESETTING  a measured reset is under way: waited for, never started over
 *            before ATA_RESET_MAX_MS, which the standard gives a disk (31 s). */
#define ATA_CH_READY     0u
#define ATA_CH_STUCK     1u
#define ATA_CH_RESET_DUE 2u
#define ATA_CH_RESETTING 3u
#define ATA_RESET_MAX_MS 31000u
static uint8_t  s_ata_channel_state;
static uint8_t  s_ata_stuck_status;   /* what it read when found stuck, for the log */
/* When the reset under way is overdue. */
static uint64_t s_ata_reset_by;

/* --- Wait for BSY to clear (with timeout; the init probe only) --- */
static int ata_wait_bsy(void)
{
    uint32_t timeout = ATA_POLL_LIMIT;
    while (inb(ATA_STATUS) & ATA_SR_BSY) {
        if (--timeout == 0)
            return -1;  /* timed out */
    }
    return 0;
}

static uint8_t ata_read_status(void)
{
    return inb(ATA_STATUS);
}

int ata_command_result(uint8_t (*read_status)(void), uint64_t deadline)
{
    uint32_t polls = 0;
    uint8_t status;

    /* Done is BSY and DRQ both clear with DRDY set: a device still asking
     * for data (DRQ) has not finished the command, whatever its error bits
     * say yet. An error or fault with BSY clear ends it at once, and so does
     * a status with DRDY clear (0x00 is no device answering at all): an ATA
     * device reports DRDY when it completes a command, so a done status
     * without it acknowledges nothing. */
    do {
        status = read_status();
        if (!(status & ATA_SR_BSY)) {
            if (status & (ATA_SR_ERR | ATA_SR_DF))
                return -1;
            if (!(status & ATA_SR_DRQ))
                return (status & ATA_SR_DRDY) ? 0 : -1;
        }
    } while (ata_poll_again(deadline, &polls));
    return -1;  /* timed out */
}

int ata_channel_idle(uint8_t (*read_status)(void), uint64_t deadline)
{
    uint32_t polls = 0;

    /* Ready for a new command is BSY and DRQ both clear: a DRQ left over from
     * a transaction that timed out is a data phase the device still expects
     * to finish, and a command written over it is lost or mixed into it. */
    do {
        if (!(read_status() & (ATA_SR_BSY | ATA_SR_DRQ)))
            return 0;
    } while (ata_poll_again(deadline, &polls));
    return -1;
}

/* What the master leaves in the task file after a reset it passed: diagnostic
 * code 1 (bit 7 is the slave's own failure) and the ATA signature, with the
 * master and head 0 selected (bits 5 and 7 of that register are obsolete and
 * may read 1). BSY clear alone says only that the diagnostic ended. */
static int ata_reset_passed(void)
{
    return (inb(ATA_ERROR) & 0x7Fu) == 0x01u && inb(ATA_SECT_CNT) == 0x01u && inb(ATA_LBA_LO) == 0x01u &&
           inb(ATA_LBA_MID) == 0x00u && inb(ATA_LBA_HI) == 0x00u && (inb(ATA_DRIVE_HEAD) & 0x5Fu) == 0x00u;
}

/* Judged once the channel is idle: a caller whose time went while it waited
 * sets no command up. One already set up runs on while the device answers at
 * once, since stopping it would tear a write the device is taking. */
static int ata_may_start(const struct ata_txn *txn)
{
    return (txn->deadline == 0 || ata_now_ns() < txn->deadline) ? 0 : -1;
}

/* Wait for the reset under way to end, as long as both the caller and the reset
 * have, and judge it: 0 the channel is ready, -1 it is not. The state says what
 * comes next: RESET_DUE after a reset that failed or is overdue. */
static int ata_finish_reset(const struct ata_txn *txn)
{
    uint64_t wait_by = txn->deadline;

    if (wait_by > s_ata_reset_by)
        wait_by = s_ata_reset_by;
    if (ata_channel_idle(ata_read_status, wait_by) != 0) {
        if (ata_now_ns() >= s_ata_reset_by)
            s_ata_channel_state = ATA_CH_RESET_DUE;
        return -1;
    }
    s_ata_channel_state = ata_reset_passed() ? ATA_CH_READY : ATA_CH_RESET_DUE;
    return s_ata_channel_state == ATA_CH_READY ? 0 : -1;
}

/* Wait until the channel can take a command. A channel left mid-transfer by
 * a timed-out transaction is reset once (SRST), which abandons that transfer
 * cleanly; if it is still not idle the command is refused, never issued. The
 * first wait takes at most half of the time left, so the reset has the rest to
 * work in. A caller with less left than a reset takes begins none, since it
 * would hold the channel past its deadline for a command it can no longer
 * start; it leaves the reset to the next one. No command is issued after a
 * reset before the disk's own diagnostic says it passed, however many owners
 * that takes (ATA_CH_*). The status found is left in the transaction for
 * ata_report_reset() to log once the channel is given back: klog can write the
 * live disk log, which takes a volume lock whose holder may be waiting for
 * this channel. */
static int ata_ready_for_command(struct ata_txn *txn)
{
    uint64_t idle_by = txn->deadline;
    uint64_t now = ata_now_ns();
    int ready = 0;

    switch (s_ata_channel_state) {
    case ATA_CH_READY:
        if (idle_by > now)
            idle_by = now + (idle_by - now) / 2u;
        ready = ata_channel_idle(ata_read_status, idle_by) == 0;
        break;
    case ATA_CH_STUCK:
        ready = !(ata_read_status() & (ATA_SR_BSY | ATA_SR_DRQ));
        break;
    case ATA_CH_RESETTING:
        ready = ata_finish_reset(txn) == 0;
        if (!ready && s_ata_channel_state == ATA_CH_RESETTING)
            return -1;              /* it still has time; this caller has none */
        break;
    default:
        break;
    }
    if (ready) {
        s_ata_channel_state = ATA_CH_READY;
        return ata_may_start(txn);
    }
    if (s_ata_channel_state != ATA_CH_RESET_DUE)
        s_ata_stuck_status = inb(ATA_STATUS);
    if (txn->deadline != 0 &&
        ata_now_ns() + ATA_SRST_NEED_NS >= txn->deadline) {
        if (s_ata_channel_state == ATA_CH_READY)
            s_ata_channel_state = ATA_CH_STUCK;
        return -1;
    }
    s_ata_channel_state = ATA_CH_RESET_DUE;
    txn->reset = s_ata_stuck_status;
    if (ata_soft_reset() != 0)
        return -1;
    s_ata_reset_by = ata_now_ns() + ATA_RESET_MAX_MS * 1000000ull;
    s_ata_channel_state = ATA_CH_RESETTING;
    return ata_finish_reset(txn) == 0 ? ata_may_start(txn) : -1;
}

/* Called with the channel given back. */
static void ata_report_reset(int reset)
{
    if (reset == ATA_NO_RESET)
        return;
#ifdef KERNEL_TESTS
    s_ata_test_reset_held = mutex_held_by_current(&s_ata_channel);
#endif
    klog(LOG_WARN, "ata", "channel was not idle (status 0x%x); reset it", (uint64_t)(uint32_t)reset);
}

/* Every command that fails, the probe's too, leaves the channel through one of these two, so that
 * the next command waits for nothing that cannot come. */

/* The disk is not busy and reports an error: the command has ended, unless the disk still asks for
 * data. That goes by itself or not at all, so the next command looks once and then resets. */
static int ata_command_failed(uint8_t status)
{
    if (status & ATA_SR_DRQ)
        s_ata_channel_state = ATA_CH_STUCK;
    return -1;
}

/* Only a reset ends the command. */
static int ata_command_abandoned(uint8_t status)
{
    s_ata_stuck_status = status;
    s_ata_channel_state = ATA_CH_RESET_DUE;
    return -1;
}

/* --- Wait for DRQ to set ---
 * A device that ran out of time, busy or ready, may still offer the data asked for: that would be
 * read as the answer to the next command, so the channel is reset first. A status of 0, read twice,
 * is no disk at all, and nothing is waited for. A bus left floating reads 0xFF, which a busy disk
 * may show too (the other bits mean nothing then), so that one has until the deadline. */
static int ata_wait_drq(uint64_t deadline)
{
    uint32_t polls = 0;
    uint8_t status;

    do {
        status = inb(ATA_STATUS);
        if (status == 0) {
            ata_delay();
            status = inb(ATA_STATUS);   /* the second read is the answer, whatever it says */
            if (status == 0)
                break;
        }
        if (status & ATA_SR_BSY)
            continue;   /* no other bit means anything while BSY is set */
        if (status & (ATA_SR_ERR | ATA_SR_DF))
            return ata_command_failed(status);
        if (status & ATA_SR_DRQ)
            return 0;
    } while (ata_poll_again(deadline, &polls));

    return ata_command_abandoned(status);
}

/* Wait for the command to end. One that ran out of time leaves the channel due for a reset when
 * only a reset can end it: a read, or data still asked for once all of it was moved. A disk busy
 * with a write or a flush may still be storing, and a flush may take longer than any caller waits,
 * so that one is left to end by itself. */
static int ata_end_command(const struct ata_txn *txn, int reading)
{
    uint8_t status;

    if (ata_command_result(ata_read_status, txn->deadline) == 0)
        return 0;
    status = inb(ATA_STATUS);
    if (status & ATA_SR_BSY) {
        if (!reading)
            return -1;
    } else if (!(status & ATA_SR_DRQ) || (status & (ATA_SR_ERR | ATA_SR_DF))) {
        return ata_command_failed(status);
    }
    return ata_command_abandoned(status);
}


/* Drives that answered IDENTIFY (attempted) and that completed it (usable).
 * Written only by the CPU running ata_init, read by that same CPU right after
 * it returns, so no synchronisation is needed. */
static uint32_t s_ata_attempted;
static uint32_t s_ata_usable;

/* --- Identify a single drive ---
 * ABSENT: nothing answered (status 0 or a floating 0xFF bus), or the device is
 * not an ATA disk (ATAPI / SATA signature), which this PIO driver does not
 * own. FAILED: a device answered and then stalled busy or aborted IDENTIFY
 * with ERR/DF, so a disk is present but unusable. */
static int ata_identify_drive(uint8_t drive_num)
{
    static const struct ata_txn no_deadline = { 0, ATA_NO_RESET };
    uint8_t select = (drive_num == 0) ? ATA_MASTER : ATA_SLAVE;
    uint16_t identify_data[256];
    uint8_t status;
    uint32_t i;

    drives[drive_num].present = 0;
    drives[drive_num].is_ata = 0;
    drives[drive_num].drive_select = select;

    /* Select drive */
    outb(ATA_DRIVE_HEAD, select);
    ata_delay();

    /* Send IDENTIFY command */
    outb(ATA_SECT_CNT, 0);
    outb(ATA_LBA_LO, 0);
    outb(ATA_LBA_MID, 0);
    outb(ATA_LBA_HI, 0);
    outb(ATA_COMMAND, ATA_CMD_IDENTIFY);
    ata_delay();

    /* Check if drive exists */
    status = inb(ATA_STATUS);
    if (status == 0 || status == 0xFF)
        return BOOT_PROBE_ABSENT;  /* no drive / floating bus */

    /* Wait for BSY to clear */
    if (ata_wait_bsy() < 0) {
        klog(LOG_ERROR, "ata", "drive %u: stuck busy after IDENTIFY",
             (uint64_t)drive_num);
        (void)ata_command_abandoned(inb(ATA_STATUS));
        return BOOT_PROBE_FAILED;
    }

    /* Check for non-ATA drives (ATAPI, SATA, etc.) */
    if (inb(ATA_LBA_MID) != 0 || inb(ATA_LBA_HI) != 0)
        return BOOT_PROBE_ABSENT;  /* not an ATA disk */

    /* Wait for DRQ or ERR */
    if (ata_wait_drq(0) != 0) {
        klog(LOG_ERROR, "ata", "drive %u: IDENTIFY aborted (status 0x%x)",
             (uint64_t)drive_num, (uint64_t)inb(ATA_STATUS));
        return BOOT_PROBE_FAILED;
    }

    /* Read 256 words of identify data */
    for (i = 0; i < 256; i++)
        identify_data[i] = inw(ATA_DATA);

    /* The data counts once the command has ended without error (ata_read_sectors_locked). */
    ata_delay();
    if (ata_end_command(&no_deadline, 1) != 0) {
        klog(LOG_ERROR, "ata", "drive %u: IDENTIFY did not end (status 0x%x)",
             (uint64_t)drive_num, (uint64_t)inb(ATA_STATUS));
        return BOOT_PROBE_FAILED;
    }

    /* Extract LBA28 sector count (words 60-61). A drive past 128 GiB reports
     * 0x0FFFFFFF here, so 0 means no LBA addressing at all: this LBA-only
     * driver cannot reach it, and it is not published. */
    drives[drive_num].sectors = (uint32_t)identify_data[60]
                              | ((uint32_t)identify_data[61] << 16);
    if (drives[drive_num].sectors == 0) {
        klog(LOG_ERROR, "ata", "drive %u: IDENTIFY reports no LBA capacity",
             (uint64_t)drive_num);
        return BOOT_PROBE_FAILED;
    }

    drives[drive_num].present = 1;
    drives[drive_num].is_ata = 1;

    /* Extract model string (words 27-46, byte-swapped) */
    for (i = 0; i < 20; i++) {
        drives[drive_num].model[i * 2]     = (char)(identify_data[27 + i] >> 8);
        drives[drive_num].model[i * 2 + 1] = (char)(identify_data[27 + i] & 0xFF);
    }
    drives[drive_num].model[40] = '\0';

    /* Trim trailing spaces */
    for (i = 39; i > 0; i--) {
        if (drives[drive_num].model[i] == ' ')
            drives[drive_num].model[i] = '\0';
        else
            break;
    }
    return BOOT_PROBE_OK;
}

void ata_probe_counts(uint32_t *attempted, uint32_t *usable)
{
    if (attempted) *attempted = s_ata_attempted;
    if (usable)    *usable    = s_ata_usable;
}

/* Identify both drives. A master that failed may still answer: its data phase would run into
 * the slave's IDENTIFY, so the slave is then not asked. Nothing is lost by it, since this driver
 * does no I/O to a slave, and with no master present no command follows on this channel. */
static void ata_probe_drives(void)
{
    s_ata_attempted = 0u;
    s_ata_usable    = 0u;
    drives[1].present = 0;

    for (uint8_t d = 0; d < 2u; d++) {
        int rc = ata_identify_drive(d);   /* 0 = master, 1 = slave */
        if (rc != BOOT_PROBE_ABSENT)
            s_ata_attempted++;
        /* Usable means the system can reach the disk. ata_read_sectors and
         * blkdev registration serve the master only, so an identified slave
         * is a disk that is present and unreachable: attempted, never usable
         * (slave-only is FAILED, master plus slave is DEGRADED). */
        if (rc == BOOT_PROBE_OK && d == 0u)
            s_ata_usable++;
        else if (rc == BOOT_PROBE_OK)
            klog(LOG_WARN, "ata", "ATA slave identified but not supported for I/O");
        if (rc == BOOT_PROBE_FAILED)
            break;
    }
    /* The next command reads the status before it selects a drive, and a slave that is not there
     * may read as busy for good. */
    if (s_ata_channel_state == ATA_CH_READY) {
        outb(ATA_DRIVE_HEAD, ATA_MASTER);
        ata_delay();
    }
}

int ata_init(void)
{
    s_ata_attempted = 0u;
    s_ata_usable    = 0u;

    /* Soft reset the primary ATA bus. Nothing is outstanding here and IDENTIFY
     * judges each drive next, so a boot with no clock yet goes on. */
    (void)ata_soft_reset();

    /* Wait for reset to complete (skip if no IDE controller) */
    if (ata_wait_bsy() < 0) {
        uint8_t st = inb(ATA_STATUS);

        /* A floating bus reads 0xFF (0x7F on some bridges): no IDE controller
         * at all. ABSENT, not FAILED -- every AHCI/NVMe-only machine lands
         * here. Any other value with BSY still set is a device that answered
         * and never finished its reset: present but unusable. */
        if (st == 0xFF || st == 0x7F) {
            klog(LOG_DEBUG, "ata", "ATA master: not detected");
            return BOOT_PROBE_ABSENT;
        }
        klog(LOG_ERROR, "ata", "ATA bus stuck busy after reset (status 0x%x)",
             (uint64_t)st);
        s_ata_attempted = 1u;
        return BOOT_PROBE_FAILED;
    }

    ata_probe_drives();

    if (drives[0].present) {
        uint64_t size_mb = (uint64_t)drives[0].sectors * ATA_SECTOR_SIZE / (1024 * 1024);
        klog(LOG_DEBUG, "ata", "ATA master: \"%s\" (%u MiB, %u sectors)",
               drives[0].model, size_mb, (uint64_t)drives[0].sectors);
    } else {
        klog(LOG_DEBUG, "ata", "ATA master: not detected");
    }

    if (drives[1].present) {
        uint64_t size_mb = (uint64_t)drives[1].sectors * ATA_SECTOR_SIZE / (1024 * 1024);
        klog(LOG_DEBUG, "ata", "ATA slave: \"%s\" (%u MiB, %u sectors)",
               drives[1].model, size_mb, (uint64_t)drives[1].sectors);
    }

    /* The controller answered; whether a drive is attached to it is a
     * different question, and an empty IDE bus is not a failure. A drive
     * that answered and could not complete IDENTIFY is. */
    if (s_ata_usable)
        return BOOT_PROBE_OK;
    return s_ata_attempted ? BOOT_PROBE_FAILED : BOOT_PROBE_ABSENT;
}

static int ata_read_sectors_locked(uint32_t lba, uint32_t count, void *buffer, struct ata_txn *txn)
{
    uint16_t *buf = (uint16_t *)buffer;
    uint32_t i, j;

    if (!drives[0].present)
        return -1;

    if (count == 0 || count > ATA_COMMAND_SECTORS)
        return -1;

    /* Wait for drive to be ready */
    if (ata_ready_for_command(txn) < 0)
        return -1;

    /* Select drive + LBA mode + top 4 bits of LBA */
    outb(ATA_DRIVE_HEAD, (uint8_t)(0xE0 | ((lba >> 24) & 0x0F)));

    /* Set sector count and LBA */
    outb(ATA_SECT_CNT, (uint8_t)count);    /* 256 is sent as 0 */
    outb(ATA_LBA_LO,  (uint8_t)(lba & 0xFF));
    outb(ATA_LBA_MID, (uint8_t)((lba >> 8) & 0xFF));
    outb(ATA_LBA_HI,  (uint8_t)((lba >> 16) & 0xFF));

    /* Send READ SECTORS command */
    outb(ATA_COMMAND, ATA_CMD_READ_SECTORS);

    /* Read each sector */
    for (i = 0; i < count; i++) {
        ata_delay();

        if (ata_wait_drq(txn->deadline) != 0)
            return -1;

        /* Read 256 words (512 bytes) */
        for (j = 0; j < 256; j++)
            buf[i * 256 + j] = inw(ATA_DATA);
    }

    /* A device that went away or failed inside a sector leaves words of its own making: what was
     * read counts once the command has ended without error. */
    ata_delay();
    return ata_end_command(txn, 1);
}

static int ata_write_sectors_locked(uint32_t lba, uint32_t count, const void *buffer, struct ata_txn *txn)
{
    const uint16_t *buf = (const uint16_t *)buffer;
    uint32_t i, j;

    if (!drives[0].present)
        return -1;

    if (count == 0 || count > ATA_COMMAND_SECTORS)
        return -1;

    if (ata_ready_for_command(txn) < 0)
        return -1;

    /* Select drive + LBA mode + top 4 bits */
    outb(ATA_DRIVE_HEAD, (uint8_t)(0xE0 | ((lba >> 24) & 0x0F)));

    outb(ATA_SECT_CNT, (uint8_t)count);    /* 256 is sent as 0 */
    outb(ATA_LBA_LO,  (uint8_t)(lba & 0xFF));
    outb(ATA_LBA_MID, (uint8_t)((lba >> 8) & 0xFF));
    outb(ATA_LBA_HI,  (uint8_t)((lba >> 16) & 0xFF));

    /* Send WRITE SECTORS command */
    outb(ATA_COMMAND, ATA_CMD_WRITE_SECTORS);

    for (i = 0; i < count; i++) {
        ata_delay();

        if (ata_wait_drq(txn->deadline) != 0)
            return -1;

        /* Write 256 words (512 bytes) */
        for (j = 0; j < 256; j++)
            outw(ATA_DATA, buf[i * 256 + j]);
    }

    /* The write must have ended without error before its flush is asked
     * for, and the flush must too: BSY clearing alone is not success. The
     * 400 ns settle after the last data word and after each command issue
     * lets the device raise BSY before its status is read as final. */
    ata_delay();
    if (ata_end_command(txn, 0) != 0)
        return -1;
    outb(ATA_COMMAND, ATA_CMD_CACHE_FLUSH);
    ata_delay();
    return ata_end_command(txn, 0);
}

static int ata_flush_locked(struct ata_txn *txn)
{
    if (!drives[0].present)
        return -1;
    if (ata_ready_for_command(txn) < 0)
        return -1;
    outb(ATA_DRIVE_HEAD, 0xE0);  /* master, LBA mode */
    ata_delay();
    outb(ATA_COMMAND, ATA_CMD_CACHE_FLUSH);
    ata_delay();
    return ata_end_command(txn, 0);
}

int ata_read_sectors(uint32_t lba, uint32_t count, void *buffer)
{
    struct ata_txn txn;
    int rc;

    if (!drives[0].present || count == 0 || count > ATA_COMMAND_SECTORS)
        return -1;
    if (ata_channel_take(&txn) != 0)
        return -1;
    rc = ata_read_sectors_locked(lba, count, buffer, &txn);
    ata_channel_give();
    ata_report_reset(txn.reset);
    return rc;
}

int ata_write_sectors(uint32_t lba, uint32_t count, const void *buffer)
{
    struct ata_txn txn;
    int rc;

    if (!drives[0].present || count == 0 || count > ATA_COMMAND_SECTORS)
        return -1;
    if (ata_channel_take(&txn) != 0)
        return -1;
    rc = ata_write_sectors_locked(lba, count, buffer, &txn);
    ata_channel_give();
    ata_report_reset(txn.reset);
    return rc;
}

/* One of `rd` and `wr` is NULL. */
static int ata_transfer(uint64_t lba, uint32_t count, uint8_t *rd, const uint8_t *wr)
{
    uint32_t done, n;

    if (count == 0 || lba >= ATA_LBA28_SECTORS || count > ATA_LBA28_SECTORS - lba)
        return -1;
    for (done = 0; done < count; done += n) {
        uint32_t at = (uint32_t)lba + done;
        uint64_t off = (uint64_t)done * ATA_SECTOR_SIZE;
        int rc;

        n = count - done < ATA_COMMAND_SECTORS ? count - done : ATA_COMMAND_SECTORS;
        rc = rd ? ata_read_sectors(at, n, rd + off) : ata_write_sectors(at, n, wr + off);
        if (rc != 0)
            return rc;
    }
    return 0;
}

int ata_read(uint64_t lba, uint32_t count, void *buffer)
{
    return ata_transfer(lba, count, (uint8_t *)buffer, (const uint8_t *)0);
}

int ata_write(uint64_t lba, uint32_t count, const void *buffer)
{
    return ata_transfer(lba, count, (uint8_t *)0, (const uint8_t *)buffer);
}

int ata_flush(void)
{
    struct ata_txn txn;
    int rc;

    if (!drives[0].present)
        return -1;
    if (ata_channel_take(&txn) != 0)
        return -1;
    rc = ata_flush_locked(&txn);
    ata_channel_give();
    ata_report_reset(txn.reset);
    return rc;
}

#ifdef KERNEL_TESTS
/* Present a drive without hardware, bound the wait for the channel, and say
 * where the caller is preempted past its budget (ATA_TEST_SKEW_*); returns
 * the count of transactions that took the channel. */
uint32_t ata_test_channel(int fake_present, int skew_at, uint32_t wait_ms)
{
    drives[0].present = (uint8_t)(fake_present != 0);
    s_ata_budget_ms = wait_ms;
    s_ata_test_skew_at = (uint8_t)skew_at;
    s_ata_test_skew_ns = 0;
    return s_ata_test_transactions;
}

uint32_t ata_test_probe(void)
{
    struct ata_drive was[2] = { drives[0], drives[1] };
    uint32_t attempted = s_ata_attempted, usable = s_ata_usable, found;

    ata_probe_drives();
    found = s_ata_attempted;
    drives[0] = was[0];
    drives[1] = was[1];
    s_ata_attempted = attempted;
    s_ata_usable = usable;
    return found;
}

/* Take the channel and give it back, with no register touched. */
int ata_test_channel_cycle(void)
{
    struct ata_txn txn;

    if (ata_channel_take(&txn) != 0)
        return -1;
    ata_channel_give();
    return 0;
}

/* Another transaction: takes the channel and holds it, runnable all the
 * while as a PIO transfer is, for hold_ms or until the test lets it go. It
 * yields each millisecond, so a waiter the scheduler prefers runs, as a
 * timer preemption would let it. */
static void ata_test_holder(void *arg)
{
    uint64_t until;

    (void)arg;
    mutex_lock(&s_ata_channel);
    until = ata_now_ns() + (uint64_t)s_ata_test_hold_ms * 1000000ull;
    s_ata_test_holding = 1;
    while (s_ata_test_hold_ms ? ata_now_ns() < until : !s_ata_test_release) {
        sleep_ms(1);
        yield();                           /* runnable, and preemptible with or without a tick */
    }
    s_ata_test_holding = 0;
    mutex_unlock(&s_ata_channel);
}

int ata_test_holder_start(uint32_t hold_ms)
{
    s_ata_test_hold_ms = hold_ms;
    s_ata_test_release = 0;
    s_ata_test_holding = 0;
    return kthread_create(ata_test_holder, (void *)0, 0);
}

void ata_test_reset_due_in(uint32_t ms)
{
    s_ata_reset_by = ata_now_ns() + ms * 1000000ull;
}

/* The channel's state; one of 0 or more replaces it. */
int ata_test_state(int set)
{
    int was = s_ata_channel_state;

    if (set >= 0)
        s_ata_channel_state = (uint8_t)set;
    return was;
}

/* The state of the channel is the disk's: a stand-in starts ready, and the disk gets back what
 * it had, a reset still owed included. */
void ata_test_set_io(const struct ata_test_io *io)
{
    static uint8_t real_state, real_status;
    static uint64_t real_reset_by;

    if (io && !s_ata_test_io) {
        real_state = s_ata_channel_state;
        real_status = s_ata_stuck_status;
        real_reset_by = s_ata_reset_by;
    }
    if (io) {
        s_ata_channel_state = ATA_CH_READY;
    } else if (s_ata_test_io) {
        s_ata_channel_state = real_state;
        s_ata_stuck_status = real_status;
        s_ata_reset_by = real_reset_by;
    }
    s_ata_test_io = io;
    s_ata_test_reset_held = -1;
}

int ata_test_reset_logged_held(void)
{
    return s_ata_test_reset_held;
}

int ata_test_holder_holding(void)
{
    return s_ata_test_holding;
}

void ata_test_holder_release(void)
{
    s_ata_test_release = 1;
}
#endif

const struct ata_drive *ata_get_drive(uint8_t drive_num)
{
    if (drive_num > 1)
        return (const struct ata_drive *)0;
    return &drives[drive_num];
}
