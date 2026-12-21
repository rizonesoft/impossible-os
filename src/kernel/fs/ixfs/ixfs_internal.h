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
    uint8_t                  confirm_buf[IXFS_BLOCK_SIZE];   /* a second read, to compare */
    struct ixfs_block_group  groups[IXFS_MAX_BLOCK_GROUPS];
    uint32_t                 group_count;
    struct ixfs_cache_entry  cache[IXFS_CACHE_SIZE];
    uint32_t                 cache_tick;
    struct ixfs_vnode        vnodes[IXFS_MAX_OPEN_NODES];
    uint32_t                 vnode_count;

    /* WAL journal state */
    uint32_t                 j_head;       /* next free journal slot (1-based) */
    struct {
        int      active;
        uint32_t txn_id;
        uint32_t count;
    } txn;

    /* CoW + Snapshot state */
    uint8_t                 *refcount_table;  /* per-block refcounts */
    uint32_t                 refcount_bytes;
    struct ixfs_snapshot_entry snapshots[IXFS_MAX_SNAPSHOTS];

    /* Volume state */
    uint8_t                  sb_damaged;       /* superblock checksum failed at mount */
    uint8_t                  read_only;        /* 1 = v1 volume, writes blocked */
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
    uint32_t                 lock_word;
    mutex_t                  vol_mutex;

    /* Per-block checksum state */
    uint32_t                *checksum_table;   /* CRC32C per block */
    uint32_t                 checksum_count;   /* total blocks tracked */
    /* One bit per checksum-table block changed since its last write; NULL
     * when it could not be allocated, and then every flush writes them all. */
    uint8_t                 *checksum_dirty;
};

/* On-disk journal header -- stored at journal block 0 */
struct ixfs_journal_header {
    uint32_t jh_magic;               /* IXFS_JOURNAL_MAGIC */
    uint32_t jh_head;                /* next free entry (1-based offset) */
    uint32_t jh_tail;                /* oldest unfinished entry */
    uint32_t jh_seq;                 /* current sequence number */
} __attribute__((packed));

/* On-disk journal entry -- one per journal block (16-byte header + 4080 data) */
struct ixfs_journal_entry {
    uint32_t je_txn_id;              /* transaction ID that owns this entry */
    uint32_t je_type;                /* IXFS_JE_DATA or IXFS_JE_COMMIT */
    uint32_t je_target;              /* target disk block (for DATA entries) */
    uint32_t je_checksum;            /* simple additive checksum of je_data */
    uint8_t  je_data[4080];          /* first 4080 bytes of target block */
} __attribute__((packed));

/* --- Global volume table (defined in ixfs_format.c) ---
 * PMM-backed pointer (allocated on first format/mount), not a static array:
 * IXFS_MAX_VOLUMES * sizeof(struct ixfs_volume) is ~1.4 MB, which as kernel
 * BSS collides with the user-mode base at 0x800000. See TODO-33. */
extern struct ixfs_volume *volumes;

/* --- ixfs_core.c: String helpers, disk I/O, buffer cache --- */
void ixfs_strcpy(char *dst, const char *src, uint32_t max);
int  ixfs_strcmp(const char *a, const char *b);
int  ixfs_disk_read(struct ixfs_volume *vol, uint32_t block, void *buf);
int  ixfs_disk_write(struct ixfs_volume *vol, uint32_t block, const void *buf);
void ixfs_cache_init(struct ixfs_volume *vol);
void ixfs_enter_read_only(struct ixfs_volume *vol);
/* What a scrub found, by block. */
struct ixfs_scrub_result {
    uint32_t checked;      /* read, with a stored checksum */
    uint32_t corrupted;    /* of those, unlike it */
    uint32_t unreadable;   /* could not be read */
    uint32_t unverified;   /* read, with no stored checksum to hold it to */
};
int  ixfs_scrub_blocks(struct ixfs_volume *vol, const uint8_t *in_use, struct ixfs_scrub_result *res);
int  ixfs_scrub_volume(struct ixfs_volume *vol, uint32_t *unproven);   /* volume held quiet */
int  ixfs_scrub_live(struct ixfs_volume *vol, uint32_t *unproven);     /* locks and flushes first */

/* What a journal header says (ixfs_journal_header_state). */
#define IXFS_JH_BAD     (-1)    /* out of contract: damage */
#define IXFS_JH_NONE    0       /* all zero: never written */
#define IXFS_JH_EMPTY   1       /* signed, nothing to replay */
#define IXFS_JH_PENDING 2       /* signed, an interval not yet replayed */
int  ixfs_journal_header_state(const struct ixfs_journal_header *jh, uint32_t jsize);
uint64_t ixfs_fsck_error_total(const struct ixfs_fsck_report *r);
uint64_t ixfs_fsck_unrepaired(const struct ixfs_fsck_report *r);
struct ixfs_cache_entry *ixfs_cache_find(struct ixfs_volume *vol, uint32_t block);
struct ixfs_cache_entry *ixfs_cache_lru(struct ixfs_volume *vol);
int  ixfs_cache_flush(struct ixfs_volume *vol);
int  ixfs_cache_flush_sync(struct ixfs_volume *vol);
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
int  ixfs_checksum_load(struct ixfs_volume *vol);
int  ixfs_checksum_flush(struct ixfs_volume *vol);
void ixfs_checksum_update(struct ixfs_volume *vol, uint32_t block,
                           const void *data);
void ixfs_checksum_set(struct ixfs_volume *vol, uint32_t block, uint32_t crc);
void ixfs_checksum_dirty_init(struct ixfs_volume *vol);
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
int      ixfs_flush_bitmap(struct ixfs_volume *vol);
int      ixfs_flush_superblock(struct ixfs_volume *vol);

/* --- ixfs_journal.c: Write-ahead log --- */
uint32_t ixfs_journal_checksum(const uint8_t *data, uint32_t len);
int  ixfs_journal_init(struct ixfs_volume *vol);
int  ixfs_journal_recover(struct ixfs_volume *vol);
void ixfs_txn_begin(struct ixfs_volume *vol);
int  ixfs_txn_commit(struct ixfs_volume *vol);
void ixfs_txn_abort(struct ixfs_volume *vol);

/* --- ixfs_cow.c: Copy-on-Write + Snapshots --- */
int      ixfs_refcount_init(struct ixfs_volume *vol);
int      ixfs_refcount_flush(struct ixfs_volume *vol);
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
 * blocks cleanly and inherits priority instead of spin-yielding. */
static inline void ixfs_vol_lock(struct ixfs_volume *vol)
{
    mutex_lock(&vol->vol_mutex);
}

static inline void ixfs_vol_unlock(struct ixfs_volume *vol)
{
    mutex_unlock(&vol->vol_mutex);
}

/* The time a file's stamps record: Unix seconds, as the VFS and the NT layer read them. */
static inline uint32_t ixfs_now(void)
{
    const uint64_t t = filetime_to_unix_seconds(KeQuerySystemTime());

    return t > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)t;
}
