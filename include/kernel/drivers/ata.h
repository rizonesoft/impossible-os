/* ============================================================================
 * ata.h -- ATA PIO Disk Driver
 *
 * Supports primary ATA bus (ports 0x1F0–0x1F7, control 0x3F6).
 * Uses PIO (Programmed I/O) mode for sector read/write.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* Sector size */
#define ATA_SECTOR_SIZE  512

/* ATA drive identifiers */
#define ATA_MASTER  0xE0
#define ATA_SLAVE   0xF0

/* Drive info structure */
struct ata_drive {
    uint8_t  present;       /* 1 if drive detected */
    uint8_t  is_ata;        /* 1 if ATA, 0 if ATAPI or other */
    uint8_t  drive_select;  /* ATA_MASTER or ATA_SLAVE */
    uint32_t sectors;       /* total LBA28 sector count */
    char     model[41];     /* model string (null-terminated) */
};

/* Initialize the ATA driver and detect drives */
/* Probe the legacy PIO IDE bus. Returns a `boot_probe_result`:
 * BOOT_PROBE_OK when at least one drive answered IDENTIFY, BOOT_PROBE_ABSENT
 * when the controller or the bus is empty (the normal case on any machine that
 * boots from AHCI or NVMe). */
int ata_init(void);

/* Drives the last ata_init() found answering IDENTIFY (attempted) and those
 * the system can reach (usable): the master after a completed IDENTIFY. The
 * I/O and registration paths serve the master only, so an identified slave is
 * attempted but never usable. An ATAPI/SATA signature or an empty position is
 * neither. Either pointer may be NULL. */
void ata_probe_counts(uint32_t *attempted, uint32_t *usable);

/* Read 'count' sectors, 1 to 256, starting at LBA into 'buffer'.
 * Returns 0 on success, -1 on error. */
int ata_read_sectors(uint32_t lba, uint32_t count, void *buffer);

/* Write 'count' sectors, 1 to 256, starting at LBA from 'buffer'.
 * Returns 0 on success, -1 on error. */
int ata_write_sectors(uint32_t lba, uint32_t count, const void *buffer);

/* The same for any count, in as many commands as it takes. 0, or -1 when a
 * command failed (those before it took effect) or the range ends past LBA28. */
int ata_read(uint64_t lba, uint32_t count, void *buffer);
int ata_write(uint64_t lba, uint32_t count, const void *buffer);

/* Flush the master drive's write cache: 0 once the drive reports the flush
 * finished without error, -1 on an error, a drive fault or a timeout. */
int ata_flush(void);

/* How the command in flight ended, read through `read_status`: 0 when BSY and
 * DRQ cleared with DRDY set and neither ERR nor DF, -1 otherwise (an absent
 * device's 0x00 included, and on a timeout). It waits until `deadline`
 * (uptime_ns), sleeping between reads once a short spin has passed; 0 is for a
 * caller that cannot sleep, and bounds the wait by a count of reads. */
int ata_command_result(uint8_t (*read_status)(void), uint64_t deadline);
/* 0 once the channel can take a new command (BSY and DRQ clear), -1 when it
 * stays busy or mid-transfer until `deadline` (as above). */
int ata_channel_idle(uint8_t (*read_status)(void), uint64_t deadline);

/* Get info about detected drives */
const struct ata_drive *ata_get_drive(uint8_t drive_num);

#ifdef KERNEL_TESTS
/* Where ata_test_channel() preempts the caller past its budget. */
#define ATA_TEST_SKEW_NONE   0
#define ATA_TEST_SKEW_BEFORE 1   /* before it takes the channel */
#define ATA_TEST_SKEW_AFTER  2   /* after it took the channel */
/* Present a drive without hardware, bound the wait for the channel and set
 * the preemption; returns the count of transactions that took the channel. */
uint32_t ata_test_channel(int fake_present, int skew_at, uint32_t wait_ms);
/* Probe both drives through ata_test_set_io()'s ports; returns how many answered.
 * What the boot found is put back. */
uint32_t ata_test_probe(void);
/* Take and give the channel, touching no register; 0, or -1 past the budget. */
int ata_test_channel_cycle(void);
/* A kernel thread that holds the channel for hold_ms (0 = until released),
 * staying runnable; returns its thread id or -1. */
int ata_test_holder_start(uint32_t hold_ms);
int ata_test_holder_holding(void);
void ata_test_holder_release(void);
/* A fake channel for the byte ports (NULL restores the hardware). */
struct ata_test_io {
    uint8_t (*in)(uint16_t port);
    void (*out)(uint16_t port, uint8_t val);
    int (*stall)(uint32_t us);      /* the measured wait; NULL for timer_stall_us() */
    uint16_t (*in16)(uint16_t port);   /* data words read; NULL reads 0 */
    void (*out16)(uint16_t port, uint16_t val);   /* data words written; NULL drops them */
};
void ata_test_set_io(const struct ata_test_io *io);
int ata_test_state(int set);
/* Make the reset under way overdue in ms, instead of after the standard's 31 s. */
void ata_test_reset_due_in(uint32_t ms);
/* How the last channel reset was logged: 1 with the channel still held,
 * 0 after it was given back, -1 none since ata_test_set_io(). */
int ata_test_reset_logged_held(void);
#endif
