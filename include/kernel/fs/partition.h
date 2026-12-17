/* ============================================================================
 * partition.h -- Partition Scanner & Sub-Block-Device Layer
 *
 * Scans all registered block devices for partition tables (GPT first,
 * MBR fallback), creates sub-block-devices for each discovered partition
 * (offset reads/writes by the partition's start LBA), and probes each
 * partition for a known filesystem (FAT32, IXFS).
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/fs/gpt.h"   /* struct gpt_guid (partition_info.unique_guid) */

/* Registry capacity is bounded by memory (kernel/grow_table.h). */

/* Detected filesystem type */
#define PART_FS_UNKNOWN  0
#define PART_FS_FAT32    1
#define PART_FS_IXFS     2
#define PART_FS_EXT2     3
#define PART_FS_NTFS     4

/* Partition info (stored alongside each sub-blkdev) */
struct partition_info {
    const struct blkdev *parent;    /* Parent physical block device */
    uint64_t start_lba;             /* Partition start on parent */
    uint64_t sector_count;          /* Partition size in sectors */
    int      fs_type;               /* PART_FS_* constant */
    int      disk_index;            /* Parent disk number (0-based) */
    int      part_index;            /* Partition number (1-based) */
    int      is_efi;                /* 1 if EFI System Partition (hidden) */
    int      ixfs_slot;             /* A/B dual-slot (TODO-21): 0=Slot A,
                                     * 1=Slot B, -1=not an IXFS-family GUID */
    int      is_recovery;           /* 1 if the read-only Recovery partition
                                     * (TODO-22); never drive-letter-mounted */
    int      read_only;             /* 1 if published from a backup GPT whose
                                     * primary is unknown: writes refused */
    int      is_ab_meta;            /* 1 if the A/B slot metadata partition
                                     * (GPT_GUID_AB_META, TODO-21) */
    struct gpt_guid unique_guid;    /* GPT unique partition GUID (zeroed for
                                     * MBR/raw); used to bind A/B root selection
                                     * to the boot disk (TODO-21) */
    char     gpt_name[37];          /* GPT partition name (ASCII, from UTF-16) */
};

/* ---- API ---- */

/* The scan registers a partition only inside its disk and over no partition
 * already registered there: one past the disk would give a file system
 * clusters that do not exist, and two over one extent would mount it twice,
 * with two locks and two caches. partition_extent_inside: 1 when a non-empty
 * [start_lba, start_lba + sector_count) lies within disk_sectors.
 * partition_extents_overlap: 1 when two such extents share a sector. */
int partition_extent_inside(uint64_t disk_sectors, uint64_t start_lba, uint64_t sector_count);
int partition_extents_overlap(uint64_t a_start, uint64_t a_count, uint64_t b_start, uint64_t b_count);

/* Scan all registered block devices for partitions.
 * Creates sub-blkdevs named "disk0p1", "disk0p2", etc.
 * Call once at boot after all disk drivers and IDT/PIC are initialized. */
void partition_scan_all(void);

/* 1 when X: may mount the boot disk's BlackBox: exactly one partition there
 * is named BlackBox, it probed as FAT32 (fs_type), and every disk was
 * scanned, so the boot disk is not a clone standing in for an unread one. */
int partition_blackbox_usable(int named, int fs_type, int all_scanned);

/* 1 when pi is named BlackBox on boot_disk (a disk index; a negative value
 * matches nothing), whatever its filesystem probed as. X: mounts the only
 * one, and only when it probed as FAT32. */
int partition_is_boot_blackbox(const struct partition_info *pi, int boot_disk);

/* Whether a partition over `parent` is published read-only: when it came
 * from a possibly stale GPT copy (`stale_map`), or its parent has no write
 * path. A child never publishes a capability its parent lacks. */
struct blkdev;
int  partition_child_read_only(const struct blkdev *parent, int stale_map);

/* Return a human-readable name for a filesystem type constant. */
const char *partition_fs_name(int fs_type);

/* Mount discovered filesystems (FAT32, IXFS) to VFS drive letters.
 * Call after partition_scan_all(). `active_slot` is the A/B slot the
 * bootloader selected (boot_info.active_slot: 0=A, 1=B); the IXFS partition
 * matching it is mounted as C:. Pass 0 for non-A/B boots (mounts the first
 * IXFS, preserving single-slot behavior). */
void partition_mount_filesystems(int active_slot);

/* A/B dual-slot (TODO-21): the slot whose IXFS was actually mounted as C:
 * (0=A, 1=B, -1=no IXFS mounted), and whether it differs from the slot the
 * bootloader selected. A mismatch means the selected slot's root was absent;
 * the mark-boot-successful path must refuse to mark the selected slot good. */
int  ab_boot_mounted_slot(void);
int  ab_boot_slot_mismatch(void);

/* A/B mark-boot-successful (TODO-21): reset the active slot's tries to 0 +
 * set successful=1, persisted to the A/B-metadata partition with a power-fail-
 * atomic single-copy write. Call once at boot acceptance (steady state).
 * Returns 0 on success/no-op (non-A/B disk), -1 on refusal/failure. Refuses
 * when the kernel mounted a different slot than the bootloader selected. */
int  ab_boot_mark_slot_successful(int active_slot);

/* Whether `pi` is the partition mark-good may write: the A/B metadata type,
 * on the disk the selected root was mounted from (`mounted_disk`, -1 when
 * unknown, which never matches), starting at the published LBA with the
 * published block count. Pure; exposed for tests. */
int  ab_meta_partition_eligible(const struct partition_info *pi, int mounted_disk,
                                uint64_t md_lba, uint32_t md_blocks);

/* The record mark-good builds on: the newest valid copy. Returns 0 and fills
 * *out, or -1 when neither copy validates: the loader has already charged the
 * attempt on writable media, so two invalid copies are damage, and replacing
 * them with defaults would erase the other slot's tries and success state.
 * Pure; exposed for tests. */
struct ab_boot_metadata;
int  ab_mark_good_base(const struct ab_boot_metadata *c0, int v0,
                       const struct ab_boot_metadata *c1, int v1,
                       struct ab_boot_metadata *out);
