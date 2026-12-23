/* ============================================================================
 * ixfs-structs.h -- IXFS on-disk structures for host tools
 *
 * COPY of on-disk structures from include/kernel/fs/ixfs.h, using <stdint.h>
 * instead of kernel types. Keep in sync manually -- any IXFS format change
 * must be reflected here.
 * ============================================================================ */

#ifndef IXFS_STRUCTS_H
#define IXFS_STRUCTS_H

#include <stdint.h>

/* --- Constants --- */

#define IXFS_MAGIC           0x49584653   /* "IXFS" */
#define IXFS_VERSION         3
#define IXFS_VERSION_WRITE   2            /* the newest version these tools write */
#define IXFS_BLOCK_SIZE      4096
#define IXFS_CSUMS_PER_BLOCK 1023u   /* a table block ends with its own CRC */
#define IXFS_MAX_BLOCKS      (256u * IXFS_BLOCK_SIZE * 8u)   /* 32 GiB, the most the kernel mounts */
#define IXFS_CSUMS_PER_BLOCK_V2 1024u    /* version 2 fills the block with entries */
#define IXFS_REFCOUNT_BLOCKS 2u
#define IXFS_SNAPSHOT_BLOCKS 1u
#define IXFS_SECTORS_PER_BLK (IXFS_BLOCK_SIZE / 512)
#define IXFS_INLINE_EXTENTS  4
#define IXFS_EXTENT_OVERFLOW 0x01
#define IXFS_INLINE          0x02
#define IXFS_INLINE_MAX      48
#define IXFS_MAX_NAME        252
#define IXFS_ROOT_INODE      1
#define IXFS_S_FILE          0x8000
#define IXFS_S_DIR           0x4000
#define IXFS_S_TYPEMASK      0xF000

/* --- On-disk structures (packed, must match kernel) --- */

#pragma pack(push, 1)

struct ixfs_extent {
    uint64_t e_start;
    uint32_t e_count;
};

struct ixfs_superblock {
    uint32_t s_magic;
    uint32_t s_version;
    uint32_t s_block_size;
    uint64_t s_total_blocks;
    uint64_t s_free_blocks;
    uint32_t s_total_inodes;
    uint32_t s_free_inodes;
    uint32_t s_bitmap_start;
    uint32_t s_bitmap_blocks;
    uint32_t s_inode_start;
    uint32_t s_inode_blocks;
    uint32_t s_data_start;
    uint32_t s_root_inode;
    uint8_t  s_volume_name[32];
    uint32_t s_journal_start;
    uint32_t s_journal_blocks;
    uint32_t s_journal_seq;
    uint32_t s_refcount_start;
    uint32_t s_refcount_blocks;
    uint32_t s_snapshot_start;
    uint32_t s_snapshot_count;
    uint32_t s_checksum_start;
    uint32_t s_checksum_blocks;
    uint32_t s_checksum;
    uint32_t s_serial;             /* volume serial number, 0 for none (outside the CRC) */
    uint64_t s_create_time;        /* format time, Unix seconds, 0 for none (outside the CRC) */
    uint32_t s_table_crc;          /* version 3: CRC32C of the checksum table blocks' own CRCs */
    uint8_t  s_reserved[364];      /* pad to 512 bytes */
};

struct ixfs_inode {
    uint16_t i_mode;
    uint16_t i_links;
    uint16_t i_uid;
    uint16_t i_gid;
    uint64_t i_size;
    uint32_t i_blocks;
    uint32_t i_ctime;
    uint32_t i_mtime;
    uint32_t i_atime;
    struct ixfs_extent i_extents[IXFS_INLINE_EXTENTS];
    uint8_t  i_extent_count;
    uint8_t  i_extent_flags;
    uint16_t i_extent_pad;
    uint64_t i_extent_block;
    uint8_t  i_reserved[36];       /* pad to 128 bytes */
};

struct ixfs_dir_entry {
    uint32_t d_inode;
    char     d_name[IXFS_MAX_NAME];
};

/* Version 3's journal: two areas, transaction n in area n & 1. An area is a
 * commit record (one sector), a descriptor block and the blocks, whole. */
#define IXFS_JOURNAL_REC_MAGIC  0x4358584Au
#define IXFS_JOURNAL_DESC_MAGIC 0x4458584Au
#define IXFS_JOURNAL_TARGETS    508u

struct ixfs_journal_record {
    uint32_t jr_magic;
    uint32_t jr_serial;
    uint32_t jr_seq;
    uint32_t jr_count;
    uint32_t jr_desc_crc;
    uint8_t  jr_zero[488];
    uint32_t jr_crc;
};

struct ixfs_journal_target {
    uint32_t jt_block;
    uint32_t jt_crc;
};

struct ixfs_journal_desc {
    uint32_t jd_magic;
    uint32_t jd_serial;
    uint32_t jd_seq;
    uint32_t jd_count;
    uint8_t  jd_zero[16];
    struct ixfs_journal_target jd_target[IXFS_JOURNAL_TARGETS];
};

#pragma pack(pop)

/* Pinned against the kernel's include/kernel/fs/ixfs.h. */
_Static_assert(sizeof(struct ixfs_superblock) == 512, "IXFS superblock is 512 bytes, as the kernel");
_Static_assert(__builtin_offsetof(struct ixfs_superblock, s_serial) == 132, "s_serial at 132, as the kernel");
_Static_assert(__builtin_offsetof(struct ixfs_superblock, s_create_time) == 136, "s_create_time at 136, as the kernel");
_Static_assert(__builtin_offsetof(struct ixfs_superblock, s_table_crc) == 144, "s_table_crc at 144, as the kernel");
_Static_assert(sizeof(struct ixfs_inode) == 128, "an inode is 128 bytes, as the kernel");
_Static_assert(sizeof(struct ixfs_dir_entry) == 256, "a directory entry is 256 bytes, as the kernel");
_Static_assert(sizeof(struct ixfs_journal_record) == 512, "a commit record is one sector, as the kernel");
_Static_assert(sizeof(struct ixfs_journal_desc) == IXFS_BLOCK_SIZE, "a descriptor is one block, as the kernel");

#define IXFS_INODES_PER_BLOCK  (IXFS_BLOCK_SIZE / sizeof(struct ixfs_inode))
#define IXFS_DIRENTS_PER_BLOCK (IXFS_BLOCK_SIZE / sizeof(struct ixfs_dir_entry))

#endif /* IXFS_STRUCTS_H */
