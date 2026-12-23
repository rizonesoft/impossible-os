/* ============================================================================
 * ixfs.h -- Impossible X FileSystem (IXFS) On-Disk Layout
 *
 * Custom filesystem for Impossible OS root partition (C:\).
 *
 * Disk layout (4 KiB blocks):
 *   Block 0:        Superblock
 *   Block 1..N:     Block bitmap (1 bit per block)
 *   Block N+1..M:   Inode table (fixed-size inode entries)
 *   Block M+1..end: Data blocks (file/directory content)
 *
 * Design:
 *   - 4 KiB block size (matches page size for efficient I/O)
 *   - Inodes hold 12 direct + 1 single-indirect + 1 double-indirect ptr
 *   - Directories are files containing ixfs_dir_entry records
 *   - Max filename: 251 characters (252 bytes with null terminator)
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/fs/vfs.h"
#include "kernel/fs/ixfs_disk.h"

/* --- API --- */

/* Forward declaration */
struct blkdev;

/* Format a disk region as IXFS (creates superblock, bitmap, inodes, root dir) */
int ixfs_format(const struct blkdev *dev, const char *volume_name);

/* Mount an IXFS volume from a block device */
int ixfs_init(const struct blkdev *dev);

/* Get VFS driver and root node */
struct vfs_fs_driver *ixfs_get_driver(void);
struct vfs_node *ixfs_get_root(void);

/* The thread that commits what each volume owes about every 5 seconds. */
void ixfs_start_committer(void);

/* For shutdown: commit every mounted volume and close it to writes, both under
 * one hold of its lock, so nothing is acknowledged after the last commit.
 * Volumes that could not be committed, 0 for none. */
int ixfs_seal_mounted(void);

/* Permission check: returns 0 if access allowed, -1 if denied */
int ixfs_check_perm(const struct ixfs_inode *inode, uint16_t uid,
                    uint16_t gid, int want_write);

/* Test block groups, buffer cache, and directory hash index.
 * KERNEL_TESTS-gated (release-flavor test-surface exclusion): defined in ixfs_test.c, pruned
 * from the release flavor's C_SRCS. */
#ifdef KERNEL_TESTS
void ixfs_test_performance(void);
#endif

/* Snapshot API */
int ixfs_snapshot_create(const char *name);
int ixfs_snapshot_list(void);
int ixfs_snapshot_restore(const char *name);
int ixfs_snapshot_delete(const char *name);

/* Stat: report file metadata including sparse info */
int ixfs_stat(struct vfs_node *node, uint64_t *logical_size,
              uint32_t *actual_blocks);

/* Scrub: full-volume integrity scan (verify all block checksums). Blocks
 * corrupted, or -1 when it could not run or a block could not be verified. */
int ixfs_scrub(void);

/* --- Filesystem integrity check (fsck) --- */

/* Per-error-class tally filled by ixfs_fsck(). All counts are cumulative
 * for one run; a clean volume reports every count == 0. */
struct ixfs_fsck_report {
    uint32_t superblock_errors;    /* magic/version/CRC/structural-bounds faults */
    uint32_t inode_errors;         /* bad i_mode type bits or out-of-range extents */
    uint32_t bitmap_mismatches;    /* blocks where expected-use != on-disk bitmap */
    uint32_t free_count_errors;    /* s_free_blocks / s_free_inodes disagree w/ scan */
    uint32_t orphan_inodes;        /* allocated but unreachable from root */
    uint32_t bad_dirents;          /* d_inode out of range or -> a free inode */
    uint32_t cross_links;          /* a data block claimed by 2+ live inodes (report-only) */
    uint32_t refcount_mismatches;  /* a block shared by more or fewer than the table says */
    uint32_t journal_errors;       /* the journal cannot be replayed, or was not */
    uint32_t data_checksum_errors; /* data-block CRC32C mismatches (via ixfs_scrub) */
    uint32_t blocks_repaired;      /* blocks in use marked so (fix mode) */
    uint32_t unmarked_blocks;      /* blocks in use that the bitmap calls free */
    uint32_t name_errors;          /* an inode named twice, two alike names in a folder,
                                    * a name with no end, a wrong dot entry */
    uint32_t listing_checksum_errors; /* folder or snapshot blocks whose checksum did not match */
    uint32_t unverified_blocks;    /* folder or snapshot blocks read with no stored checksum:
                                    * not positive evidence, so no write rests on them */
    uint32_t unverified_data;      /* other blocks in use with no stored checksum: file data nothing
                                    * can vouch for, which no repair rests on */
    uint32_t unreadable_data;      /* blocks in use the data pass could not read: reported, and no bar to
                                    * marking them, since the inode that maps a block proves it in use */
    uint32_t snapshot_errors;      /* a snapshot whose saved table or extents cannot all be followed,
                                    * or a count unlike the table's active entries */
    uint32_t reads;                /* device reads the check made */
    uint64_t work;                 /* blocks the mount check read and claimed */
    int      over_budget;          /* 1 = it asked for more than a sound volume needs, and stopped */
    uint32_t scratch_kib;          /* scratch its geometry needs (ixfs_mount_check_scratch) */
    uint64_t scratch_bytes;        /* scratch it held at once, counted from its allocations */
    int      incomplete;           /* 1 = a read failed or a listing had a hole: repair refused */
    int      structural_corruption;/* 1 = layout broken; repair refused */
    int      read_only;            /* 1 = volume read-only; repair skipped */
    int      repaired;             /* 1 = at least one repair was applied */
    int      repair_refused;       /* 1 = fix asked, errors found, evidence not proven: nothing written */
};

/* Verify (and optionally repair) the active IXFS volume.
 * fix=0: report-only (no writes). fix=1: apply the repairs that only add:
 * mark blocks in use, recount free space. Orphans, bad
 * entries, blocks marked with no owner and the journal are reported and left.
 * `report` may be NULL. Returns 0 if the volume is consistent (clean, or
 * fully repaired), -1 if errors remain or the state is untrustworthy
 * (structural corruption, partial walk, torn repair). */
int ixfs_fsck(int fix, struct ixfs_fsck_report *report);

/* Pure validators (no I/O) -- exposed for unit testing on crafted structs.
 * ixfs_fsck_check_superblock: returns count of structural problems (0=ok).
 * ixfs_fsck_reconcile_bitmap: returns mismatch count; if fix!=0, sets in
 *   `actual` the bits `expected` has, and clears none. nbits = total blocks.
 */
int      ixfs_fsck_check_superblock(const struct ixfs_superblock *sb);
uint32_t ixfs_fsck_reconcile_bitmap(const uint8_t *expected, uint8_t *actual,
                                    uint32_t nbits, int fix);
