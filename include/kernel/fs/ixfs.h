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

/* --- Constants --- */

#define IXFS_MAGIC           0x49584653   /* "IXFS" */
#define IXFS_VERSION         3            /* 2: no metadata checksums, no journal replayed: read only */
#define IXFS_BLOCK_SIZE      4096         /* 4 KiB blocks */
#define IXFS_SECTORS_PER_BLK (IXFS_BLOCK_SIZE / 512)   /* on 512-byte media only */

/* Device sectors per IXFS block: one block is IXFS_BLOCK_SIZE bytes whatever
 * the logical sector size (512 to 4096, blkdev_sector_size_ok). 0 for a
 * device whose sectors cannot tile a block. */
#define IXFS_DEV_SECTORS_PER_BLK(dev)                                          \
    (((dev)->sector_size >= 512u && (dev)->sector_size <= IXFS_BLOCK_SIZE &&   \
      ((dev)->sector_size & ((dev)->sector_size - 1u)) == 0u)                  \
         ? (uint32_t)(IXFS_BLOCK_SIZE / (dev)->sector_size) : 0u)

/* Block group constants (in-memory allocation optimization) */
#define IXFS_BLOCKS_PER_GROUP (IXFS_BLOCK_SIZE * 8)  /* 32768 blocks = 128 MiB */
#define IXFS_MAX_BLOCK_GROUPS 256  /* supports up to 256 × 128 MiB = 32 GiB */

/* In-memory block group descriptor (not stored on disk) */
struct ixfs_block_group {
    uint32_t bg_start;       /* first block number in this group */
    uint32_t bg_count;       /* total blocks in this group */
    uint32_t bg_free;        /* number of free blocks */
    uint32_t bg_next_free;   /* hint: next block to try allocating */
};

/* Extent-based allocation */
#define IXFS_INLINE_EXTENTS  4    /* extents stored directly in inode */
#define IXFS_EXTENT_OVERFLOW 0x01 /* flag: overflow extent block in use */
#define IXFS_INLINE          0x02 /* flag: data stored inline in inode (≤48 B) */
#define IXFS_INLINE_MAX      48   /* max bytes for inline storage (sizeof i_extents) */
#define IXFS_ATIME_INTERVAL  86400u  /* a read notes its time at most once a day, as Linux's relatime */

/* Max blocks addressable via 4 inline extents: each can cover up to 2^32 blocks
 * With overflow tree: effectively unlimited */
#define IXFS_MAX_FILE_BLOCKS 0xFFFFFFFF  /* 4 KiB × 2^32 = 16 TiB (per extent) */

/* Extent -- describes a contiguous run of blocks (12 bytes) */
struct ixfs_extent {
    uint64_t e_start;            /* first block number (64-bit for 64 TiB) */
    uint32_t e_count;            /* number of contiguous blocks (0 = unused) */
} __attribute__((packed));

/* Max filename length in directory entries */
#define IXFS_MAX_NAME        252         /* 251 chars + null terminator */

/* Special inode numbers */
#define IXFS_ROOT_INODE      1           /* root directory is always inode 1 */
#define IXFS_INODE_FREE      0           /* inode 0 is reserved/unused */

/* Inode type flags (stored in upper bits of i_mode) */
#define IXFS_S_FILE          0x8000      /* regular file */
#define IXFS_S_DIR           0x4000      /* directory */
#define IXFS_S_TYPEMASK      0xF000      /* mask for type bits */

/* Permission bits (stored in lower 9 bits of i_mode, Unix-style) */
#define IXFS_S_IRUSR         0x0100      /* owner read */
#define IXFS_S_IWUSR         0x0080      /* owner write */
#define IXFS_S_IXUSR         0x0040      /* owner execute */
#define IXFS_S_IRGRP         0x0020      /* group read */
#define IXFS_S_IWGRP         0x0010      /* group write */
#define IXFS_S_IXGRP         0x0008      /* group execute */
#define IXFS_S_IROTH         0x0004      /* other read */
#define IXFS_S_IWOTH         0x0002      /* other write */
#define IXFS_S_IXOTH         0x0001      /* other execute */

/* Common permission combos */
#define IXFS_PERM_FILE       0x01B4      /* rw-rw-r-- (0664) */
#define IXFS_PERM_DIR        0x01ED      /* rwxrwxr-x (0775) */
#define IXFS_PERM_READONLY   0x0124      /* r--r--r-- (0444) */

/* --- Checksum table ---
 *
 * Every block but the superblock, the journal and this table has an entry: its
 * CRC32C, a CRC of 0 stored as 1, so that 0 says none was ever stored. A table
 * block holds 1,023 entries and, last, its own CRC32C, taken with the block's
 * number in the table standing there. The superblock holds one CRC32C over all
 * those, so an older copy of a table block does not pass for this one. A
 * version 2 table block holds 1,024 entries and nothing else. */
#define IXFS_CSUMS_PER_BLOCK    1023u
#define IXFS_CSUMS_PER_BLOCK_V2 1024u

/* --- Redo journal ---
 *
 * Two areas of equal length, used in turn: transaction n is written to area
 * n & 1. An area is a commit record (one 512-byte sector at its start), a
 * descriptor block, and the transaction's blocks, whole. The blocks and the
 * descriptor are on the medium before the record is written, and the record
 * before any block is written to its place. Recovery writes the blocks of the
 * last recorded transaction to their places, and never an older one's. */
#define IXFS_JOURNAL_REC_MAGIC  0x4358584Au  /* "JXXC": a commit record */
#define IXFS_JOURNAL_DESC_MAGIC 0x4458584Au  /* "JXXD": a descriptor */
#define IXFS_JOURNAL_MORE       64u          /* blocks an area holds past the bitmap and its checksums */
#define IXFS_JOURNAL_MORE_SMALL 16u          /* the same on a volume under IXFS_JOURNAL_SMALL blocks */
#define IXFS_JOURNAL_SMALL      8192u        /* 32 MiB */

/* The commit record, alone in its sector. */
struct ixfs_journal_record {
    uint32_t jr_magic;             /* IXFS_JOURNAL_REC_MAGIC */
    uint32_t jr_serial;            /* the volume's s_serial */
    uint32_t jr_seq;               /* the transaction's number, from 1 */
    uint32_t jr_count;             /* blocks it holds */
    uint32_t jr_desc_crc;          /* CRC32C of the whole descriptor block */
    uint8_t  jr_zero[488];
    uint32_t jr_crc;               /* CRC32C of the 508 bytes before it */
} __attribute__((packed));

struct ixfs_journal_target {
    uint32_t jt_block;             /* where the block goes */
    uint32_t jt_crc;               /* CRC32C of its bytes */
} __attribute__((packed));

#define IXFS_JOURNAL_TARGETS 508u

struct ixfs_journal_desc {
    uint32_t jd_magic;             /* IXFS_JOURNAL_DESC_MAGIC */
    uint32_t jd_serial;
    uint32_t jd_seq;
    uint32_t jd_count;
    uint8_t  jd_zero[16];
    struct ixfs_journal_target jd_target[IXFS_JOURNAL_TARGETS];
} __attribute__((packed));

_Static_assert(sizeof(struct ixfs_journal_record) == 512, "a commit record fills one 512-byte sector");
_Static_assert(__builtin_offsetof(struct ixfs_journal_record, jr_crc) == 508, "the record's CRC is its last word");
_Static_assert(sizeof(struct ixfs_journal_desc) == IXFS_BLOCK_SIZE, "a descriptor fills one block");
_Static_assert(IXFS_MAX_BLOCK_GROUPS + 1u + IXFS_JOURNAL_MORE <= IXFS_JOURNAL_TARGETS,
               "a descriptor names every block an area holds");

/* Blocks one transaction can hold on a volume of `total` blocks: every bitmap
 * block, the checksum block over them, and room for the rest. */
static inline uint64_t ixfs_journal_cap(uint64_t total)
{
    return (total + IXFS_BLOCKS_PER_GROUP - 1u) / IXFS_BLOCKS_PER_GROUP + 1u +
           (total < IXFS_JOURNAL_SMALL ? IXFS_JOURNAL_MORE_SMALL : IXFS_JOURNAL_MORE);
}

/* Blocks of both areas together: s_journal_blocks. */
static inline uint64_t ixfs_journal_size(uint64_t total)
{
    return 2u * (ixfs_journal_cap(total) + 2u);
}

/* --- Copy-on-Write + Snapshots --- */

#define IXFS_MAX_SNAPSHOTS   8           /* max simultaneous snapshots */
#define IXFS_SNAP_NAME_LEN   32          /* snapshot name length */
#define IXFS_REFCOUNT_BLOCKS 2           /* blocks for refcount table (8192 entries) */
#define IXFS_SNAPSHOT_BLOCKS 1           /* block for snapshot table */

/* On-disk snapshot entry (64 bytes) -- 64 per block */
struct ixfs_snapshot_entry {
    char     se_name[IXFS_SNAP_NAME_LEN]; /* snapshot name */
    uint32_t se_timestamp;               /* creation time */
    uint32_t se_root_block;              /* block storing saved inode table */
    uint32_t se_inode_blocks;            /* number of inode blocks saved */
    uint32_t se_flags;                   /* 1=active, 0=deleted */
    uint8_t  se_reserved[12];            /* pad to 64 bytes */
} __attribute__((packed));

/* --- On-Disk Structures --- */

/* Superblock -- always in block 0 (first 4 KiB of the partition)
 *
 * Layout (512 bytes, packed):
 *   Offset  Size  Field              Notes
 *   ------  ----  -----------------  -----------------------------------
 *     0       4   s_magic            0x49584653 "IXFS"
 *     4       4   s_version          Currently 3
 *     8       4   s_block_size       4096
 *    12       8   s_total_blocks     64-bit block count
 *    20       8   s_free_blocks      64-bit free count
 *    28       4   s_total_inodes
 *    32       4   s_free_inodes
 *    36       4   s_bitmap_start
 *    40       4   s_bitmap_blocks
 *    44       4   s_inode_start
 *    48       4   s_inode_blocks
 *    52       4   s_data_start
 *    56       4   s_root_inode       Always 1
 *    60      32   s_volume_name      Null-terminated label
 *    92       4   s_journal_start
 *    96       4   s_journal_blocks
 *   100       4   s_journal_seq
 *   104       4   s_refcount_start
 *   108       4   s_refcount_blocks
 *   112       4   s_snapshot_start
 *   116       4   s_snapshot_count
 *   120       4   s_checksum_start
 *   124       4   s_checksum_blocks
 *   128       4   s_checksum         CRC32C of all 512 bytes with this field 0
 *   132       4   s_serial           Volume serial (0 on volumes older than it)
 *   136       8   s_create_time      Creation, Unix seconds (0 when unknown)
 *   144       4   s_table_crc        CRC32C of the checksum table blocks' own CRCs
 *   148     364   s_reserved         Pad to 512 bytes
 *
 * Version 2 keeps its own rule: s_checksum covers bytes [0..111] alone, and
 * bytes 144 on are zero.
 *
 * WARNING: mkfs-ixfs.c has a mirror copy of this struct.  Both must
 * match exactly.  The _Static_asserts below catch size/magic drift
 * at compile time.
 */
struct ixfs_superblock {
    uint32_t s_magic;              /* IXFS_MAGIC */
    uint32_t s_version;            /* filesystem version */
    uint32_t s_block_size;         /* block size in bytes (4096) */
    uint64_t s_total_blocks;       /* total blocks on the volume (64-bit) */
    uint64_t s_free_blocks;        /* number of free blocks (64-bit) */
    uint32_t s_total_inodes;       /* total inodes allocated */
    uint32_t s_free_inodes;        /* number of free inodes */
    uint32_t s_bitmap_start;       /* first block of block bitmap */
    uint32_t s_bitmap_blocks;      /* number of blocks in bitmap */
    uint32_t s_inode_start;        /* first block of inode table */
    uint32_t s_inode_blocks;       /* number of blocks in inode table */
    uint32_t s_data_start;         /* first data block */
    uint32_t s_root_inode;         /* inode number of root directory */
    uint8_t  s_volume_name[32];    /* volume label (null-terminated) */
    uint32_t s_journal_start;      /* first block of journal area */
    uint32_t s_journal_blocks;     /* number of journal blocks, both areas */
    uint32_t s_journal_seq;        /* number of the last transaction, 0 for none */
    uint32_t s_refcount_start;     /* first block of refcount table */
    uint32_t s_refcount_blocks;    /* number of refcount blocks */
    uint32_t s_snapshot_start;     /* first block of snapshot table */
    uint32_t s_snapshot_count;     /* number of active snapshots */
    uint32_t s_checksum_start;     /* first block of checksum table */
    uint32_t s_checksum_blocks;    /* number of checksum table blocks */
    uint32_t s_checksum;           /* CRC32C of the 512 bytes, this field 0 */
    uint32_t s_serial;             /* volume serial number, 0 for none */
    uint64_t s_create_time;        /* format time, Unix seconds, 0 for none */
    uint32_t s_table_crc;          /* CRC32C of the checksum table blocks' own CRCs */
    uint8_t  s_reserved[364];      /* pad to 512 bytes */
} __attribute__((packed));

/* Bulletproofing: superblock layout must not drift between kernel and mkfs-ixfs.
 * Size must be exactly 512 bytes (one disk sector).  Magic must be "IXFS". */
_Static_assert(sizeof(struct ixfs_superblock) == 512,
    "IXFS superblock must be exactly 512 bytes (sector-aligned)");
_Static_assert(IXFS_MAGIC == 0x49584653,
    "IXFS magic must be 0x49584653 ('IXFS')");
_Static_assert(__builtin_offsetof(struct ixfs_superblock, s_magic) == 0,
    "s_magic must be at offset 0");
_Static_assert(__builtin_offsetof(struct ixfs_superblock, s_checksum) == 128,
    "s_checksum must be at offset 128 (outside the version 2 CRC range [0..111])");
_Static_assert(__builtin_offsetof(struct ixfs_superblock, s_serial) == 132,
    "s_serial must be at offset 132, after the checksum");
_Static_assert(__builtin_offsetof(struct ixfs_superblock, s_create_time) == 136,
    "s_create_time must be at offset 136");
_Static_assert(__builtin_offsetof(struct ixfs_superblock, s_table_crc) == 144,
    "s_table_crc must be at offset 144");
_Static_assert(__builtin_offsetof(struct ixfs_superblock, s_reserved) == 148,
    "s_reserved must be at offset 148 (512 - 364 = 148)");

/* Inode -- 128 bytes each (32 inodes per block) */
struct ixfs_inode {
    uint16_t i_mode;               /* type (upper 4) + permissions (lower 9) */
    uint16_t i_links;              /* hard link count */
    uint16_t i_uid;                /* owner user ID */
    uint16_t i_gid;                /* owner group ID */
    uint64_t i_size;               /* file size in bytes (64-bit) */
    uint32_t i_blocks;             /* logical blocks the extents span, holes included */
    uint32_t i_ctime;              /* creation time (seconds since epoch) */
    uint32_t i_mtime;              /* modification time */
    uint32_t i_atime;              /* access time */
    struct ixfs_extent i_extents[IXFS_INLINE_EXTENTS]; /* 4 inline extents (48 bytes) */
    uint8_t  i_extent_count;       /* number of active inline extents (0-4) */
    uint8_t  i_extent_flags;       /* IXFS_EXTENT_OVERFLOW if overflow in use */
    uint16_t i_extent_pad;         /* alignment padding */
    uint64_t i_extent_block;       /* block for overflow extent tree (0=none) */
    uint8_t  i_reserved[36];       /* pad to 128 bytes (32 inodes per block) */
} __attribute__((packed));

_Static_assert(sizeof(struct ixfs_inode) == 128,
    "IXFS inode must be exactly 128 bytes (32 per 4 KiB block)");

#define IXFS_INODES_PER_BLOCK  (IXFS_BLOCK_SIZE / sizeof(struct ixfs_inode))

/* Directory entry -- 64 bytes each (64 entries per block) */
struct ixfs_dir_entry {
    uint32_t d_inode;              /* inode number (0 = deleted/free) */
    char     d_name[IXFS_MAX_NAME]; /* filename (null-terminated) */
} __attribute__((packed));

#define IXFS_DIRENTS_PER_BLOCK (IXFS_BLOCK_SIZE / sizeof(struct ixfs_dir_entry))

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
