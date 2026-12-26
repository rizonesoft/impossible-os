/* ============================================================================
 * ixfs_disk.h -- What an IXFS volume holds on its disk, and what makes it sound
 *
 * The kernel and the host reader (tools/ixfs-mount) both compile this file, so
 * a volume one of them refuses is not opened by the other. It takes nothing but
 * the integer types: no kernel call, no allocation, no log.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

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

/* --- What makes a volume sound --- */

/* CRC32C of len bytes: each side has its own. */
typedef uint32_t (*ixfs_crc_fn)(const void *data, uint32_t len);

/* The layout of a volume on a device of dev_blocks blocks holds, before anything is sized from it.
 * The volume fits the device and the 32-bit block addresses; the bitmap and the checksum table
 * declare the blocks its size needs; the journal is there. Each metadata extent, at the length its
 * users access (a zero start is absent), lies before the first data block and shares no block with
 * another or with the superblock, so no metadata write lands on another structure or on file data. */
static inline int ixfs_layout_sound(const struct ixfs_superblock *sb, uint64_t dev_blocks)
{
    const uint64_t total = sb->s_total_blocks, bm_end = (uint64_t)sb->s_bitmap_start + sb->s_bitmap_blocks;
    const uint64_t per = sb->s_version >= 3u ? IXFS_CSUMS_PER_BLOCK : IXFS_CSUMS_PER_BLOCK_V2;
    const uint64_t ext[7][2] = {
        { 0u,                   1u },
        { sb->s_bitmap_start,   sb->s_bitmap_blocks },
        { sb->s_inode_start,    sb->s_inode_blocks },
        { sb->s_journal_start,  sb->s_journal_blocks },
        { sb->s_refcount_start, sb->s_refcount_start ? IXFS_REFCOUNT_BLOCKS : 0u },
        { sb->s_snapshot_start, sb->s_snapshot_start ? IXFS_SNAPSHOT_BLOCKS : 0u },
        { sb->s_checksum_start, sb->s_checksum_start ? sb->s_checksum_blocks : 0u },
    };
    uint32_t k, m;

    if (sb->s_block_size != IXFS_BLOCK_SIZE || total == 0 || total > dev_blocks || total > 0xFFFFFFFFull ||
        sb->s_data_start > total)
        return 0;
    /* A version 3 journal holds whole transactions of the size this volume can need, and its
     * descriptor names no more. The bitmap leaves room for one checksum block over it, the table's
     * first, so every bitmap block has its entry there. */
    if (sb->s_version >= 3u && (total > (uint64_t)IXFS_MAX_BLOCK_GROUPS * IXFS_BLOCKS_PER_GROUP ||
                                sb->s_journal_blocks != ixfs_journal_size(total) ||
                                bm_end > IXFS_CSUMS_PER_BLOCK || sb->s_checksum_start == 0))
        return 0;
    if (sb->s_bitmap_blocks != (total + IXFS_BLOCKS_PER_GROUP - 1u) / IXFS_BLOCKS_PER_GROUP ||
        sb->s_bitmap_start < 1u || sb->s_journal_start < 1u || sb->s_journal_blocks < 2u)
        return 0;
    /* The refcount table is read and written as IXFS_REFCOUNT_BLOCKS blocks whatever the superblock
     * says. A shorter checksum table would leave the blocks past its end read as never checked. */
    if ((sb->s_refcount_start != 0 && sb->s_refcount_blocks != IXFS_REFCOUNT_BLOCKS) ||
        (sb->s_checksum_start != 0 && sb->s_checksum_blocks != (total + per - 1u) / per))
        return 0;
    for (k = 0; k < 7u; k++) {
        if (ext[k][1] != 0 && ext[k][0] + ext[k][1] > sb->s_data_start)
            return 0;
        for (m = k + 1u; m < 7u; m++)
            if (ext[k][1] != 0 && ext[m][1] != 0 && ext[k][0] < ext[m][0] + ext[m][1] &&
                ext[m][0] < ext[k][0] + ext[k][1])
                return 0;
    }
    return 1;
}

/* 1 when the block has an entry in the checksum table: the superblock carries its own sum, the journal
 * the sums of what it holds, and the table its own. Version 2 covers file and folder blocks alone. */
static inline int ixfs_block_has_checksum(const struct ixfs_superblock *sb, uint64_t block)
{
    if (block == 0 || block >= sb->s_total_blocks)
        return 0;
    if (sb->s_version < 3u)
        return block >= sb->s_data_start;
    return !(block >= sb->s_checksum_start && block < (uint64_t)sb->s_checksum_start + sb->s_checksum_blocks) &&
           !(block >= sb->s_journal_start && block < (uint64_t)sb->s_journal_start + sb->s_journal_blocks);
}

/* The checksum of every block that ends in the CRC32C of what is before it, whatever that is: it tells no
 * two of them apart, so such a block is read until two reads end in the same word. */
#define IXFS_SUM_OF_SEALED 0x48674BC7u

#define IXFS_REC_BAD  (-1)
#define IXFS_REC_NONE 0
#define IXFS_REC_OK   1

/* The first block of the journal area transaction seq is in. */
static inline uint32_t ixfs_journal_area(const struct ixfs_superblock *sb, uint32_t seq)
{
    return sb->s_journal_start + (seq & 1u) * (sb->s_journal_blocks / 2u);
}

/* An area's commit record: never written (zero), sound, or neither. A sector is written whole or not
 * at all, so one that is neither is damage, not a cut. */
static inline int ixfs_record_state(const struct ixfs_superblock *sb, const struct ixfs_journal_record *r,
                                    uint32_t area, ixfs_crc_fn crc)
{
    const uint8_t *b = (const uint8_t *)r;
    uint32_t i;

    for (i = 0; i < sizeof(*r) && b[i] == 0; i++)
        ;
    if (i == sizeof(*r))
        return IXFS_REC_NONE;
    return r->jr_magic == IXFS_JOURNAL_REC_MAGIC &&
           r->jr_crc == crc(r, (uint32_t)__builtin_offsetof(struct ixfs_journal_record, jr_crc)) &&
           r->jr_serial == sb->s_serial && r->jr_seq != 0 && (r->jr_seq & 1u) == area && r->jr_count != 0 &&
           r->jr_count <= ixfs_journal_cap(sb->s_total_blocks) ? IXFS_REC_OK : IXFS_REC_BAD;
}

/* The last commit of a volume whose areas hold rec[0] and rec[1]: *last is its record, or null when
 * nothing was ever committed. -1 when the numbers are none a crash can leave: that is damage, and
 * then nothing of the journal is used, an older transaction least of all. */
static inline int ixfs_journal_last(const struct ixfs_superblock *sb, const struct ixfs_journal_record rec[2],
                                    ixfs_crc_fn crc, const struct ixfs_journal_record **last)
{
    const int s0 = ixfs_record_state(sb, &rec[0], 0, crc), s1 = ixfs_record_state(sb, &rec[1], 1u, crc);
    const struct ixfs_journal_record *r = &rec[1];

    *last = (const struct ixfs_journal_record *)0;
    if (s0 == IXFS_REC_BAD || s1 == IXFS_REC_BAD)
        return -1;
    if (s0 == IXFS_REC_NONE && s1 == IXFS_REC_NONE)
        return sb->s_journal_seq == 0 ? 0 : -1;
    if (s1 == IXFS_REC_NONE || (s0 == IXFS_REC_NONE && r->jr_seq != 1u))
        return -1;                          /* the first commit is number 1, in area 1 */
    if (s0 == IXFS_REC_OK) {
        if (rec[0].jr_seq != rec[1].jr_seq + 1u && rec[1].jr_seq != rec[0].jr_seq + 1u)
            return -1;
        if (rec[0].jr_seq > rec[1].jr_seq)
            r = &rec[0];
    }
    if (sb->s_journal_seq != r->jr_seq && sb->s_journal_seq != r->jr_seq - 1u)
        return -1;
    *last = r;
    return 0;
}

/* Of a journal whose last transaction cannot be used: whether a commit may be in it that is not in its place.
 * A commit's superblock goes to its place last and carries its number, so only a higher one can wait, in this
 * area. REC is the area's record, or null when it does not read. -1: the record does not tell, and the start
 * of the descriptor, the block after it, has to (ixfs_desc_waits). */
static inline uint32_t ixfs_waiting_area(const struct ixfs_superblock *sb)
{
    return (sb->s_journal_seq + 1u) & 1u;
}

static inline int ixfs_record_waits(const struct ixfs_superblock *sb, const struct ixfs_journal_record *rec,
                                    ixfs_crc_fn crc)
{
    const int state = rec ? ixfs_record_state(sb, rec, ixfs_waiting_area(sb), crc) : IXFS_REC_BAD;

    if (state == IXFS_REC_OK)
        return rec->jr_seq > sb->s_journal_seq;
    /* No commit was in this area yet: each has one from commit 2 on. */
    return state == IXFS_REC_NONE && sb->s_journal_seq < 2u ? 0 : -1;
}

/* The descriptor is on the disk before the record is written, so the one of two commits before the next, or none
 * while no commit was in this area, says that no newer record ever was. DESC is null when it does not read; what
 * cannot be told counts as waiting. */
static inline int ixfs_desc_waits(const struct ixfs_superblock *sb, const struct ixfs_journal_desc *desc)
{
    if (!desc)
        return 1;
    if (desc->jd_magic == IXFS_JOURNAL_DESC_MAGIC)
        return desc->jd_serial != sb->s_serial || desc->jd_seq + 1u != sb->s_journal_seq;
    return sb->s_journal_seq >= 2u || (desc->jd_magic | desc->jd_serial | desc->jd_seq | desc->jd_count) != 0;
}

/* The superblock in image is this volume's after transaction seq: only what a commit changes may
 * differ, and its own sum holds. */
static inline int ixfs_sb_follows(const struct ixfs_superblock *was, const uint8_t *image, uint32_t seq,
                                  ixfs_crc_fn crc)
{
    struct ixfs_superblock sb;
    uint32_t sum;

    __builtin_memcpy(&sb, image, sizeof(sb));
    sum = sb.s_checksum;
    sb.s_checksum = 0;
    if (sb.s_journal_seq != seq || crc(&sb, (uint32_t)sizeof(sb)) != sum)
        return 0;
    sb.s_free_blocks = was->s_free_blocks;
    sb.s_free_inodes = was->s_free_inodes;
    sb.s_journal_seq = was->s_journal_seq;
    sb.s_checksum = was->s_checksum;
    sb.s_table_crc = was->s_table_crc;
    return __builtin_memcmp(&sb, was, sizeof(sb)) == 0;
}

/* The transaction r records, read whole into mem (its descriptor, then its blocks), is what was
 * written: every block meets its sum, none goes into the journal, no place is named twice, and the
 * superblock is the last. */
static inline int ixfs_transaction_sound(const struct ixfs_superblock *sb, const struct ixfs_journal_record *r,
                                         const uint8_t *mem, ixfs_crc_fn crc)
{
    const struct ixfs_journal_desc *d = (const struct ixfs_journal_desc *)mem;
    const uint64_t j0 = sb->s_journal_start, j1 = j0 + sb->s_journal_blocks;
    uint32_t i, k;

    if (crc(mem, IXFS_BLOCK_SIZE) != r->jr_desc_crc || d->jd_magic != IXFS_JOURNAL_DESC_MAGIC ||
        d->jd_serial != r->jr_serial || d->jd_seq != r->jr_seq || d->jd_count != r->jr_count)
        return 0;
    for (i = 0; i < r->jr_count; i++) {
        const uint64_t t = d->jd_target[i].jt_block;

        if ((t == 0) != (i + 1u == r->jr_count) || t >= sb->s_total_blocks || (t >= j0 && t < j1) ||
            crc(mem + (uint64_t)(i + 1u) * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE) != d->jd_target[i].jt_crc)
            return 0;
        for (k = 0; k < i; k++)
            if (d->jd_target[k].jt_block == t)
                return 0;
    }
    return ixfs_sb_follows(sb, mem + (uint64_t)r->jr_count * IXFS_BLOCK_SIZE, r->jr_seq, crc);
}

/* What an extent that names a block past any 32-bit number gives: it is on no volume. */
#define IXFS_NO_BLOCK 0xFFFFFFFFu

/* The extents an inode has: the disk's count may say more than there is room for, and a file kept
 * in the inode has its bytes there instead. */
static inline uint32_t ixfs_extents_of(const struct ixfs_inode *inode)
{
    if (inode->i_extent_flags & IXFS_INLINE)
        return 0;
    return inode->i_extent_count < IXFS_INLINE_EXTENTS ? inode->i_extent_count : IXFS_INLINE_EXTENTS;
}

/* The disk block of an inode's file block, 0 for a hole or past the last extent. */
static inline uint32_t ixfs_extent_block(const struct ixfs_inode *inode, uint64_t index)
{
    const uint32_t n = ixfs_extents_of(inode);
    uint64_t at = 0;
    uint32_t i;

    for (i = 0; i < n; i++) {
        const uint64_t start = inode->i_extents[i].e_start;
        const uint32_t count = inode->i_extents[i].e_count;

        if (index < at + count) {
            if (start == 0)
                return 0;
            return start >= IXFS_NO_BLOCK || index - at >= IXFS_NO_BLOCK - start ? IXFS_NO_BLOCK
                                                                               : (uint32_t)(start + (index - at));
        }
        at += count;
    }
    return 0;
}
