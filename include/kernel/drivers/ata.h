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

/* Read 'count' sectors starting at LBA into 'buffer'.
 * Returns 0 on success, -1 on error. */
int ata_read_sectors(uint32_t lba, uint8_t count, void *buffer);

/* Write 'count' sectors starting at LBA from 'buffer'.
 * Returns 0 on success, -1 on error. */
int ata_write_sectors(uint32_t lba, uint8_t count, const void *buffer);

/* Flush the master drive's write cache: 0 once the drive reports the flush
 * finished without error, -1 on an error, a drive fault or a timeout. */
int ata_flush(void);

/* How the command in flight ended, read through `read_status`: 0 when BSY and
 * DRQ cleared with DRDY set and neither ERR nor DF, -1 otherwise (an absent
 * device's 0x00 included, and on a timeout). */
int ata_command_result(uint8_t (*read_status)(void));
/* 0 once the channel can take a new command (BSY and DRQ clear), -1 when it
 * stays busy or mid-transfer. */
int ata_channel_idle(uint8_t (*read_status)(void));

/* Get info about detected drives */
const struct ata_drive *ata_get_drive(uint8_t drive_num);

#ifdef KERNEL_TESTS
/* hold: 0 the channel is free, 1 another holds it, 2 another holds it and
 * lets go only once a waiter's budget is spent, 3 another lets go in time and
 * the waiter is preempted past its budget before its CAS, 4 the channel is
 * free and the caller is preempted past its budget before its first CAS.
 * Returns the count of transactions that took the channel. */
uint32_t ata_test_channel(int fake_present, int hold, uint32_t wait_ms);
#endif
