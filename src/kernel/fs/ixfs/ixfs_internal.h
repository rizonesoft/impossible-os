/* ============================================================================
 * ixfs_internal.h -- Shared internal types, structs, and function declarations
 *
 * Included by all IXFS module files. NOT part of the public API.
 * ============================================================================ */

#pragma once

#include "kernel/fs/ixfs.h"
#include "kernel/drivers/blkdev.h"
#include "kernel/mm/heap.h"
#include "kernel/timer.h"
#include "kernel/printk.h"
#include "kernel/klog.h"
#include "kernel/sched/task.h"
#include "kernel/sched/mutex.h"
#include "kernel/time/wall_clock.h"
#include "kernel/nt/filetime.h"

/* Number of inodes to allocate (fixed at format time) */
#define IXFS_DEFAULT_INODES  256

/* --- Multi-volume types and constants --- */

#define IXFS_MAX_VOLUMES     4
#define IXFS_CACHE_SIZE      64   /* cached blocks per volume */
#define IXFS_INO_FULL_BYTES  4096 /* inode-table blocks remembered as full: 32768, 1048576 inodes */
#define IXFS_MAX_OPEN_NODES  128  /* open vnodes per volume */

/* Directory hash index constants */
#define IXFS_HASH_BUCKETS   128
#define IXFS_HASH_THRESHOLD 64
#define IXFS_HASH_CHAIN_END 0xFFFFFFFF

/* Buffer cache entry (per-volume, in-memory) */
struct ixfs_cache_entry {
    uint32_t block;           /* block number (0xFFFFFFFF = unused) */
    uint8_t  data[IXFS_BLOCK_SIZE];
    uint8_t  dirty;           /* 1 = needs write-back */
    uint32_t lru_tick;        /* higher = more recently used */
};

/* Hash index for large directories (per-vnode, in-memory) */
struct ixfs_hash_node {
    uint32_t hash;               /* of the whole name: only an equal one is worth a read */
    uint32_t entry_index;
    uint32_t next;
};

struct ixfs_dir_hash {
    uint32_t bucket[128];
    struct ixfs_hash_node *nodes;
    uint32_t node_count;
    uint32_t node_capacity;
    uint32_t partial;            /* a block was not read: a name it lacks may be there */
};

/* Per-file/directory in-memory node */
struct ixfs_vnode {
    struct vfs_node    node;
    uint32_t           ino;
    struct ixfs_inode  inode;
    struct ixfs_dir_hash *dir_hash;
    struct ixfs_volume *vol;      /* back-pointer to owning volume */
};

/* Free inodes a volume withholds because an entry names them. More than this
 * is not what a crash leaves, and the volume mounts read-only. */
#define IXFS_MAX_WITHHELD 512u

/* The running transaction (ixfs_journal.c): what changed since the last
 * commit and has not reached its place on the disk. */
#define IXFS_OP_BLOCKS 64u       /* blocks one operation may allocate */
#define IXFS_JSLOT_FREE 0u
#define IXFS_JSLOT_OP   1u       /* the running operation's: dropped if it fails */
#define IXFS_JSLOT_TXN  2u       /* the transaction's */

struct ixfs_jslot {
    uint32_t block;
    uint32_t state;
};

struct ixfs_journal {
    uint8_t   on;                /* blocks are written through the transaction */
    uint8_t   op_active;
    uint8_t   damaged;           /* a checked read failed: read-only once what is owed is committed */
    uint32_t  cap;               /* blocks one area holds */
    uint32_t  more;              /* of those, for all but the bitmap and its checksums: slots too */
    uint32_t  seq;               /* the last committed transaction, as sb.s_journal_seq */
    uint32_t  nused;             /* slots not free */
    struct ixfs_jslot slot[IXFS_JOURNAL_MORE];
    uint8_t  *mem;               /* one run of frames: the slots' blocks, the stage, the bitmap */
    uint64_t  mem_frames;
    uint8_t  *stage;             /* a descriptor and `cap` blocks, as an area holds them */
    uint8_t  *committed;         /* the bitmap as of the last commit */
    uint64_t  pending;           /* free blocks that map still calls used: free after the next commit */
    uint32_t  group_pending[IXFS_MAX_BLOCK_GROUPS];
    uint32_t  group_first[IXFS_MAX_BLOCK_GROUPS];   /* the first of them */
    /* The running operation. */
    uint32_t  op_nalloc;
    uint32_t  op_alloc[IXFS_OP_BLOCKS];
    uint8_t   op_freed;          /* it gave back a block it did not allocate */
    struct ixfs_superblock op_sb;
};

/* Per-volume state -- one for each mounted IXFS partition */
struct ixfs_volume {
    int                      in_use;
    const struct blkdev     *dev;
    struct ixfs_superblock   sb;
    uint8_t                 *block_bitmap;
    uint32_t                 bitmap_bytes;
    /* One bit per bitmap block changed since its last write (one bitmap
     * block covers one group), and the superblock as last written. */
    uint32_t                 bitmap_dirty[(IXFS_MAX_BLOCK_GROUPS + 31u) / 32u];
    struct ixfs_superblock   sb_written;
    uint8_t                  blk_buf[IXFS_BLOCK_SIZE];
    struct ixfs_block_group  groups[IXFS_MAX_BLOCK_GROUPS];
    uint32_t                 group_count;
    struct ixfs_cache_entry  cache[IXFS_CACHE_SIZE];
    uint32_t                 cache_tick;
    struct ixfs_vnode        vnodes[IXFS_MAX_OPEN_NODES];
    uint32_t                 vnode_count;

    struct ixfs_journal      j;

    /* CoW + Snapshot state */
    uint8_t                 *refcount_table;  /* per-block refcounts */
    uint32_t                 refcount_bytes;
    struct ixfs_snapshot_entry snapshots[IXFS_MAX_SNAPSHOTS];

    /* Volume state */
    uint8_t                  sb_damaged;       /* superblock checksum failed at mount */
    uint8_t                  journal_refused;  /* the last transaction may be half in its places */
    uint8_t                  read_only;        /* 1 = no write is taken */
    uint8_t                  tables_incomplete; /* a declared refcount, snapshot or checksum
                                                 * table did not load whole, or a write
                                                 * failed (ixfs_enter_read_only): memory is
                                                 * not the disk, so no check may call the
                                                 * volume clean or repair it */
    uint8_t                  writes_lost;      /* ixfs_enter_read_only dropped writes the volume
                                                 * owed: a flush can no longer promise that an
                                                 * acknowledged write is on the device */
    uint8_t                  ino_full[IXFS_INO_FULL_BYTES];  /* a bit per inode-table block known to hold
                                                              * no inode that can be allocated */
    uint32_t                 nwithheld;        /* free inodes an entry names (fsck_withhold): */
    uint32_t                 withheld[IXFS_MAX_WITHHELD];  /* never allocated while mounted */
#ifdef KERNEL_TESTS
    uint32_t                 test_block_reads;    /* ixfs_read_block calls */
    uint32_t                 test_map_steps;      /* turns of ixfs_find_free_inode's loop */
    uint32_t                 test_block_lookups;  /* ixfs_get_block calls */
    uint64_t                 test_work_max;       /* the mount check's work budget; 0 = its own */
    /* Test failpoint: when nonzero, the write this many block writes from now
     * fails (1 = the next); with write_fail_sticky every later one fails too. */
    uint32_t                 test_write_fail_in;
    uint8_t                  test_write_fail_sticky;
#endif
    /* Serialises every VFS operation on this volume: the allocator, the
     * bitmap, the shared transaction and each inode's promotion are one
     * critical section. 0 is unlocked. Taken with ixfs_vol_lock(). */
    mutex_t                  vol_mutex;

    /* Per-block checksum state */
    uint32_t                *checksum_table;   /* CRC32C per block */
    uint32_t                 checksum_count;   /* total blocks tracked */
    uint32_t                *checksum_crc;     /* each table block's own CRC32C (version 3) */
    uint64_t                 checksum_bytes;   /* asked for the three tables together */
    uint8_t                 *checksum_dirty;   /* a bit per table block changed since the last commit */
    uint32_t                 checksum_ndirty;  /* bits set in it */
};

/* --- Global volume table (defined in ixfs_format.c) ---
 * PMM-backed pointer (allocated on first format/mount), not a static array:
 * IXFS_MAX_VOLUMES * sizeof(struct ixfs_volume) is ~1.4 MB, which as kernel
 * BSS collides with the user-mode base at 0x800000. See TODO-33. */
extern struct ixfs_volume *volumes;

/* --- ixfs_core.c: String helpers, disk I/O, buffer cache --- */
void ixfs_strcpy(char *dst, const char *src, uint32_t max);
int  ixfs_strcmp(const char *a, const char *b);
/* Reads of the volume's own structures all go through ixfs_read_proved: no other function asks the
 * device for them, so each has its proof and is asked again when one read goes wrong. */
#define IXFS_READS_MAX 4u       /* times a structure that fails its own proof is read before it is damage */
#define IXFS_HEAD_SIZE 512u     /* the superblock and a commit record: what their blocks open with */
_Static_assert(sizeof(struct ixfs_superblock) == IXFS_HEAD_SIZE && sizeof(struct ixfs_journal_record) == IXFS_HEAD_SIZE,
               "either is read by its own length");
typedef int (*ixfs_proof_fn)(struct ixfs_volume *vol, uint32_t block, void *buf, void *arg);
int  ixfs_read_proved(struct ixfs_volume *vol, uint32_t block, uint64_t len, void *buf, ixfs_proof_fn proof, void *arg,
                      uint32_t tries);
int  ixfs_disk_read_sound(struct ixfs_volume *vol, uint32_t block, void *buf);
int  ixfs_disk_read_twice(struct ixfs_volume *vol, uint32_t block, void *buf, void *again);
int  ixfs_disk_write(struct ixfs_volume *vol, uint32_t block, const void *buf);
void ixfs_cache_init(struct ixfs_volume *vol);
void ixfs_enter_read_only(struct ixfs_volume *vol);
/* What a scrub found, by block. */
/* A volume the table holds: all it was set up with is seen once this says so. */
static inline int ixfs_in_use(const struct ixfs_volume *vol)
{
    return __atomic_load_n(&vol->in_use, __ATOMIC_ACQUIRE) != 0;
}

struct ixfs_scrub_result {
    uint32_t checked;      /* read, with a stored checksum */
    uint32_t corrupted;    /* of those, unlike it */
    uint32_t unreadable;   /* could not be read */
    uint32_t unverified;   /* read, with no stored checksum to hold it to */
};
int  ixfs_scrub_blocks(struct ixfs_volume *vol, const uint8_t *in_use, struct ixfs_scrub_result *res);
int  ixfs_scrub_volume(struct ixfs_volume *vol, uint32_t *unproven);   /* volume held quiet */
int  ixfs_scrub_live(struct ixfs_volume *vol, uint32_t *unproven);     /* locks and flushes first */

uint64_t ixfs_fsck_error_total(const struct ixfs_fsck_report *r);
uint64_t ixfs_fsck_unrepaired(const struct ixfs_fsck_report *r);
struct ixfs_cache_entry *ixfs_cache_find(struct ixfs_volume *vol, uint32_t block);
struct ixfs_cache_entry *ixfs_cache_lru(struct ixfs_volume *vol);
int  ixfs_cache_flush(struct ixfs_volume *vol);
int  ixfs_read_block(struct ixfs_volume *vol, uint32_t block, void *buf);
int  ixfs_write_block(struct ixfs_volume *vol, uint32_t block, const void *buf);
int  ixfs_zero_block(struct ixfs_volume *vol, uint32_t block);
uint32_t ixfs_crc32c(const void *data, uint32_t len);

/* A block's entry in the checksum table: its CRC32C, with 0 stored as 1. An
 * entry of 0 means no checksum was ever stored, so a block whose CRC happens
 * to be 0 would otherwise read as never verified. */
static inline uint32_t ixfs_block_checksum(const void *data)
{
    uint32_t crc = ixfs_crc32c(data, IXFS_BLOCK_SIZE);

    return crc != 0 ? crc : 1u;
}
static inline uint32_t ixfs_csums_per_block(const struct ixfs_superblock *sb)
{
    return sb->s_version >= 3u ? IXFS_CSUMS_PER_BLOCK : IXFS_CSUMS_PER_BLOCK_V2;
}

/* Table blocks a volume needs: one entry for each of its blocks. */
static inline uint64_t ixfs_csum_blocks(const struct ixfs_superblock *sb)
{
    return (sb->s_total_blocks + ixfs_csums_per_block(sb) - 1u) / ixfs_csums_per_block(sb);
}

/* What the superblock's s_checksum must hold, by its version's rule. */
uint32_t ixfs_superblock_crc(const struct ixfs_superblock *sb);
int  ixfs_checksum_load(struct ixfs_volume *vol);
uint32_t ixfs_checksum_block_crc(uint32_t *entries, uint32_t bi);
int      ixfs_checksum_block_read(struct ixfs_volume *vol, uint32_t bi, uint32_t *entries, uint32_t *crc, int same,
                                  uint32_t tries);
#define IXFS_IO_BLOCKS 16u          /* 64 KiB: what the smallest driver takes at once */
/* `n` blocks from `block` on, at most IXFS_IO_BLOCKS to a request, past the cache. */
int      ixfs_run_write(struct ixfs_volume *vol, uint32_t block, uint32_t n, const uint8_t *buf);
int  ixfs_checksum_alloc(struct ixfs_volume *vol);
void *ixfs_table_alloc(uint64_t bytes);
void ixfs_table_free(void *table, uint64_t bytes);
void ixfs_checksum_free(struct ixfs_volume *vol);
/* Table block `bi` as it goes on the disk, its own CRC taken and noted. */
void ixfs_checksum_image(struct ixfs_volume *vol, uint32_t bi, uint8_t *buf);
uint32_t ixfs_checksum_table_crc(const struct ixfs_volume *vol);
void ixfs_checksum_update(struct ixfs_volume *vol, uint32_t block,
                           const void *data);
void ixfs_checksum_set(struct ixfs_volume *vol, uint32_t block, uint32_t crc);
int  ixfs_checksum_covers(const struct ixfs_volume *vol, uint64_t block);
int  ixfs_checksum_verify(struct ixfs_volume *vol, uint32_t block,
                           const void *data);

/* --- ixfs_alloc.c: Bitmap, block groups, alloc/free --- */
void     bitmap_set(uint8_t *bmap, uint32_t bit);
void     bitmap_clear(uint8_t *bmap, uint32_t bit);
int      bitmap_test(const uint8_t *bmap, uint32_t bit);
void     ixfs_init_groups(struct ixfs_volume *vol);
int      ixfs_groups_free(const struct ixfs_volume *vol, uint64_t *out);
uint32_t ixfs_alloc_block_near(struct ixfs_volume *vol, uint32_t preferred_group);
uint32_t ixfs_alloc_block(struct ixfs_volume *vol);
#define IXFS_RUN_SCAN 65536u    /* blocks (256 MiB) a write looks through for a run */
uint32_t ixfs_alloc_block_after(struct ixfs_volume *vol, uint32_t after, uint32_t want);
void     ixfs_free_block(struct ixfs_volume *vol, uint32_t block);
void     ixfs_bitmap_touch(struct ixfs_volume *vol, uint32_t block);
void     ixfs_bitmap_touch_all(struct ixfs_volume *vol);
int      ixfs_owes_writes(const struct ixfs_volume *vol);
void     ixfs_bitmap_image(const struct ixfs_volume *vol, uint32_t bi, uint8_t *buf);
void     ixfs_groups_settle(struct ixfs_volume *vol);
void     ixfs_volume_drop(struct ixfs_volume *vol);
void     ixfs_mount_superblock(struct ixfs_volume *vol);
void     ixfs_mount_checksums(struct ixfs_volume *vol);

/* --- ixfs_journal.c: the redo journal --- */

/* What the journal says at mount. */
#define IXFS_JR_CLEAN     0    /* nothing to replay */
#define IXFS_JR_REPLAYED  1    /* the last transaction's blocks were written to their places */
#define IXFS_JR_REFUSED   (-1) /* damaged or unreadable: nothing was written, only read the volume */
#define IXFS_JR_PENDING   (-2) /* blocks to replay that could not be written: not to be mounted */
/* `sb`, or NULL, gets the last transaction's superblock when all of its blocks are in place. */
int  ixfs_journal_recover(struct ixfs_volume *vol, int replay, struct ixfs_superblock *sb);
int  ixfs_journal_attach(struct ixfs_volume *vol);
void ixfs_journal_detach(struct ixfs_volume *vol);

/* Start an operation that may overwrite `slots` blocks and allocate `blocks`,
 * committing first when they would not fit the running transaction. -1 when it
 * may not start. Every one that started is ended: with ok its changes join the
 * transaction, without it they are dropped, and what the caller changed in its
 * vnodes is the caller's to put back. A block that was in use before the
 * operation is freed after its last step that can fail. Returns ok's answer:
 * 0, or -1. */
int  ixfs_seal_volume(struct ixfs_volume *vol);
int  ixfs_op_begin(struct ixfs_volume *vol, uint32_t slots, uint32_t blocks);
int  ixfs_op_end(struct ixfs_volume *vol, int ok);
void ixfs_op_gave_back(struct ixfs_volume *vol, uint32_t block);
int  ixfs_op_owns(const struct ixfs_volume *vol, uint32_t block);
int  ixfs_journal_store(struct ixfs_volume *vol, uint32_t block, const void *buf);
const uint8_t *ixfs_journal_find(const struct ixfs_volume *vol, uint32_t block);
void ixfs_journal_drop(struct ixfs_volume *vol, uint32_t block);

/* Put everything owed on the medium as one transaction: 0 when it is there,
 * also when some of it could be written only to the journal (the volume is
 * then read-only and the next mount finishes it). */
int  ixfs_commit(struct ixfs_volume *vol);
/* After a read that failed its checksum: commit what is owed, then read-only. */
void ixfs_settle(struct ixfs_volume *vol);
int  ixfs_sync(struct ixfs_volume *vol);

/* --- ixfs_cow.c: Copy-on-Write + Snapshots --- */
int      ixfs_refcount_init(struct ixfs_volume *vol);
int      ixfs_refcount_flush(struct ixfs_volume *vol);   /* format only: no journal */
int      ixfs_refcount_load(struct ixfs_volume *vol);
int      ixfs_snapshot_flush(struct ixfs_volume *vol);
int      ixfs_snapshot_load(struct ixfs_volume *vol);
int      ixfs_has_snapshots(const struct ixfs_volume *vol);
void     ixfs_mount_tables(struct ixfs_volume *vol);
uint32_t ixfs_fsck_scan_extents(const struct ixfs_inode *inode, uint8_t *expected, uint8_t *refc,
                                uint64_t nbits, uint32_t data_start, int count_cross,
                                int stop, uint32_t *cross_links);
uint32_t ixfs_cow_block(struct ixfs_volume *vol, struct ixfs_inode *inode,
                         uint32_t file_block_idx, uint32_t old_disk_block);
struct ixfs_volume *ixfs_get_active_volume(void);

/* --- ixfs_fsck.c: Filesystem integrity check + repair --- */
int ixfs_fsck_volume(struct ixfs_volume *vol, int fix,
                     struct ixfs_fsck_report *report);

/* The mount check's scratch may not exceed this; a larger volume is not
 * checked and mounts read-only, with a line saying so. */
#define IXFS_MOUNT_CHECK_BUDGET (16u * 1024u * 1024u)

/* Bytes of scratch the mount check holds at once for this geometry: the
 * block bitmap, one byte an inode, the folder queue, the name hashes of one
 * folder, two block buffers and the block a checksum flush takes. */
uint64_t ixfs_mount_check_scratch(uint64_t total_blocks, uint64_t total_inodes);
uint64_t ixfs_mount_check_work(uint64_t total_blocks, uint64_t total_inodes);

/* Check a writable volume once at mount, before it is published. Blocks in
 * use that the bitmap calls free are marked and drifted free counts taken
 * again; an entry naming a free inode is kept and that inode withheld.
 * Nothing is cleared or freed. Anything else, or a check that cannot finish,
 * makes the volume read-only. Returns 0 when it stays writable, 1 when it was
 * made read-only. `report` may be NULL. */
int ixfs_mount_check(struct ixfs_volume *vol, struct ixfs_fsck_report *report);
const char *ixfs_mount_check_status(const struct ixfs_fsck_report *report, int rc);

/* Blocks set in `expected` and clear in `actual`: in use, yet free to the
 * allocator. */
uint32_t ixfs_fsck_count_unmarked(const uint8_t *expected, const uint8_t *actual, uint64_t nbits);
void     ixfs_fsck_mark_blocks(struct ixfs_volume *vol, const uint8_t *expected);

/* The free-inode rule: the allocator hands out an inode whose mode is 0,
 * so that, and only that, is a free inode everywhere. */
static inline int ixfs_inode_is_free(const struct ixfs_inode *in)
{
    return in->i_mode == 0;
}

/* Whether `ino`, free in the table, is kept from the allocator because an
 * entry names it. */
static inline int ixfs_inode_withheld(const struct ixfs_volume *vol, uint32_t ino)
{
    uint32_t i;

    for (i = 0; i < vol->nwithheld; i++)
        if (vol->withheld[i] == ino)
            return 1;
    return 0;
}

/* A stored name is used only when a NUL ends it inside d_name and it is not
 * empty; a damaged entry without one is skipped, never read past. */
static inline int ixfs_dirent_name_ok(const struct ixfs_dir_entry *de)
{
    uint32_t i;

    if (de->d_name[0] == '\0')
        return 0;
    for (i = 1; i < IXFS_MAX_NAME; i++)
        if (de->d_name[i] == '\0')
            return 1;
    return 0;
}

/* --- ixfs_format.c: format and mount into a caller's volume --- */
int ixfs_format_volume(struct ixfs_volume *vol, const struct blkdev *dev, const char *volume_name);
int ixfs_mount_volume(struct ixfs_volume *vol, const struct blkdev *dev);
int ixfs_mount_system(struct ixfs_volume *vol, const struct blkdev *dev);

/* --- ixfs_inode.c: Inode I/O, vnodes, dir hash index --- */
int  ixfs_read_inode(struct ixfs_volume *vol, uint32_t ino,
                      struct ixfs_inode *inode);
int  ixfs_write_inode(struct ixfs_volume *vol, uint32_t ino,
                       const struct ixfs_inode *inode);
/* The lowest free inode, read a table block at a time into the scratch. */
uint32_t ixfs_find_free_inode(struct ixfs_volume *vol, uint8_t *scratch);
/* ixfs_write_inode with the caller's block-sized scratch: allocates nothing,
 * so a step that has to be undone can always be. */
int  ixfs_write_inode_buf(struct ixfs_volume *vol, uint32_t ino,
                          const struct ixfs_inode *inode, uint8_t *scratch);
uint32_t ixfs_fnv1a(const char *name);
void     ixfs_hash_free(struct ixfs_vnode *v);
void     ixfs_hash_build(struct ixfs_volume *vol, struct ixfs_vnode *v);
int      ixfs_hash_lookup(struct ixfs_volume *vol, struct ixfs_vnode *v,
                          const char *name, uint8_t *data_buf, uint32_t *slot);
struct ixfs_vnode *ixfs_get_vnode(struct ixfs_volume *vol, uint32_t ino);

/* --- ixfs_extent.c: Extent-based block lookup --- */

/* Clamp the on-disk inline extent count to the array bound. A corrupt
 * i_extent_count (> IXFS_INLINE_EXTENTS) must never be used to index
 * i_extents[] -- every walker/mutator bounds its loop with this. */
static inline uint32_t ixfs_extent_count_clamped(const struct ixfs_inode *inode)
{
    uint32_t ec = inode->i_extent_count;
    return ec > IXFS_INLINE_EXTENTS ? IXFS_INLINE_EXTENTS : ec;
}

#define IXFS_NO_SLOT 0xFFFFFFFFu     /* no entry of a folder has this number */

/* How many entries a folder's size has room for. A damaged size past what a slot can number is held there: cut
 * to 32 bits it could read as an empty folder, and held it ends at the first block that is not there. */
static inline uint32_t ixfs_dir_entries(const struct ixfs_inode *dir)
{
    const uint64_t entries = dir->i_size / sizeof(struct ixfs_dir_entry);

    return entries < IXFS_NO_SLOT ? (uint32_t)entries : IXFS_NO_SLOT;
}

/* 1 when the root folder has names to give: a live directory with room for the two entries every folder has, whose
 * first block is in the data area, reads, and opens with the root's own entry. One block is read. */
int      ixfs_root_lists(struct ixfs_volume *vol);

uint32_t ixfs_get_block(struct ixfs_volume *vol,
                         const struct ixfs_inode *inode, uint32_t index);
uint32_t ixfs_add_block_to_extent(struct ixfs_volume *vol,
                                    struct ixfs_inode *inode);
/* Map logical block idx to phys, splitting a hole or an extent; -1 with the
 * inode unchanged when the extents would not fit. */
int ixfs_extent_map(struct ixfs_inode *inode, uint32_t idx, uint32_t phys);
/* Blocks the inode really owns: its mapped extents, holes excluded. i_blocks
 * is the logical span the extents cover, holes included. */
uint32_t ixfs_inode_alloc_blocks(const struct ixfs_inode *inode);
void     ixfs_free_all_extents(struct ixfs_volume *vol,
                                struct ixfs_inode *inode);

/* --- ixfs_ops.c: VFS ops tables (defined there) --- */
extern struct vfs_ops ixfs_file_ops;
extern struct vfs_ops ixfs_dir_ops;

/* --- ixfs_format.c: mount-time geometry check (exposed for tests) --- */
int ixfs_bitmap_geometry_ok(const struct ixfs_superblock *sb, const struct blkdev *dev);

/* Blocking, priority-inheriting volume lock. mutex_t serializes waiter
 * registration and wake under m->guard so unequal-priority contention
 * blocks cleanly and inherits priority instead of spin-yielding. The thread
 * that holds it is refused (-1): a line logged under the lock can drain the
 * disk log into this same volume, and a second hold would run inside the first
 * operation's changes and then release its lock. */
static inline int ixfs_vol_lock(struct ixfs_volume *vol)
{
    if (mutex_held_by_current(&vol->vol_mutex))
        return -1;
    mutex_lock(&vol->vol_mutex);
    return 0;
}

static inline void ixfs_vol_unlock(struct ixfs_volume *vol)
{
    mutex_unlock(&vol->vol_mutex);
}

#ifdef KERNEL_TESTS
extern uint32_t ixfs_test_now;      /* what ixfs_now gives; 0 = the clock */
#endif

/* The time a file's stamps record: Unix seconds, as the VFS and the NT layer read them. */
static inline uint32_t ixfs_now(void)
{
#ifdef KERNEL_TESTS
    if (ixfs_test_now != 0)
        return ixfs_test_now;
#endif
    const uint64_t t = filetime_to_unix_seconds(KeQuerySystemTime());

    return t > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)t;
}
