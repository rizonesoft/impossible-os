/* ============================================================================
 * fat32_internal.h -- Shared internal types, structs, and function declarations
 *
 * Included by all FAT32 module files. NOT part of the public API.
 * Each mounted FAT32 partition gets its own fat32_volume context.
 * ============================================================================ */

#pragma once

#include "kernel/fs/fat32.h"
#include "kernel/drivers/blkdev.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/klog.h"
#include "kernel/fs/vfs.h"
#include "kernel/sched/spinlock.h"
#include "kernel/sched/mutex.h"
#include "kernel/timer.h"
#include "kernel/nt/filetime.h"
#include "kernel/time/wall_clock.h"
#include "kernel/time/timezone.h"

/* FAT32 special cluster values */
#define FAT32_EOC       0x0FFFFFF8   /* end of chain (>= this value) */
#define FAT32_FREE      0x00000000
#define FAT32_BAD       0x0FFFFFF7
#define FAT32_RESERVED_LO 0x0FFFFFF0 /* 0x0FFFFFF0..6 reserved, 7 bad: never in a chain */
#define FAT32_MAX_DATA_CLUSTER 0x0FFFFFEFu /* values above are reserved or BAD */
#define FAT32_ENTRIES_PER_SECTOR 128u      /* 512-byte sector / 4-byte entry */

/* FAT32 directory entry attributes */
#define FAT32_ATTR_READ_ONLY  0x01
#define FAT32_ATTR_HIDDEN     0x02
#define FAT32_ATTR_SYSTEM     0x04
#define FAT32_ATTR_VOLUME_ID  0x08
#define FAT32_ATTR_DIRECTORY  0x10
#define FAT32_ATTR_ARCHIVE    0x20
#define FAT32_ATTR_LFN        0x0F

/* LFN sequence number mask and last-entry flag */
#define LFN_SEQ_MASK    0x1F
#define LFN_LAST_ENTRY  0x40

/* Maximum directory entries we'll track per volume */
#define FAT32_MAX_DIR_ENTRIES 128
#define FAT32_MAX_OPEN_FILES  64   /* nodes handed out by finddir, apart from the listing */
#define FAT32_MAX_NAME        256   /* a name as UTF-8 with its NUL: VFS_MAX_NAME */
#define FAT32_LFN_CHARS       13    /* Characters per LFN entry */
#define FAT32_LFN_MAX_ENTRIES 20    /* Max LFN entries (260 chars / 13) */
#define FAT32_LFN_RUN_UNITS   (FAT32_LFN_CHARS * FAT32_LFN_MAX_ENTRIES)
#define FAT32_LFN_MAX_UNITS   255   /* UTF-16 units in the longest long name */
#define FAT32_SFN_STR         38    /* an 8.3 name shown: 11 characters of 3 bytes, dot, NUL */
#define FAT32_SFN_MAX_TAIL    99    /* Highest numeric tail, written ~99 */

/* Sector cache configuration */
#define SCACHE_SLOTS   64

/* FSInfo sector (FAT32 spec §7.1) */
#define FSINFO_LEAD_SIG   0x41615252
#define FSINFO_STRUCT_SIG 0x61417272
#define FSINFO_TRAIL_SIG  0xAA550000
#define FSINFO_UNKNOWN    0xFFFFFFFF  /* "not known" sentinel */

/* On-disk directory entry (32 bytes) */
struct fat32_dir_entry {
    uint8_t  name[11];          /* 8.3 short name */
    uint8_t  attr;
    uint8_t  nt_reserved;
    uint8_t  create_time_tenth;
    uint16_t create_time;
    uint16_t create_date;
    uint16_t access_date;
    uint16_t first_cluster_hi;
    uint16_t modify_time;
    uint16_t modify_date;
    uint16_t first_cluster_lo;
    uint32_t file_size;
} __attribute__((packed));

/* An empty file that owns no cluster: nothing but its own entry says what it is. */
static inline int fat32_entry_chainless(const struct fat32_dir_entry *de)
{
    uint32_t fc = ((uint32_t)de->first_cluster_hi << 16) | de->first_cluster_lo;

    return !(de->attr & FAT32_ATTR_DIRECTORY) && de->file_size == 0 &&
           (fc == 0 || fc >= FAT32_EOC);
}

/* The rename of a chainless file while both its names may be on the device, kept
 * in the reserved bytes of the FSInfo sector: nothing else says two such entries
 * were one file. It goes to the device before the new name does and is wiped when
 * the rename ends. It is only ever a message for the log: another system can put a
 * file of its own, equal in every byte, where either entry stood, so nothing is
 * changed or deleted on its word, and no operation fails for want of it. */
struct fat32_rename_record {
    uint32_t magic;
    uint32_t from_cluster, from_offset;
    uint32_t to_cluster, to_offset;
    struct fat32_dir_entry from, to;
    uint32_t sum;                   /* over everything before it */
} __attribute__((packed));

#define FAT32_RENAME_MAGIC  0x4E525049u     /* "IPRN" */
#define FAT32_RENAME_OFFSET 64u             /* in FSInfo; bytes 4 to 483 are reserved */
_Static_assert(sizeof(struct fat32_rename_record) == 88u, "on-disk rename record layout");
_Static_assert(FAT32_RENAME_OFFSET + sizeof(struct fat32_rename_record) <= 484u,
               "the rename record stays in FSInfo's reserved bytes");

/* On-disk LFN entry (32 bytes, overlaid on dir entry) */
struct fat32_lfn_entry {
    uint8_t  seq;               /* Sequence number (ORed with 0x40 for last) */
    uint16_t name1[5];          /* Characters 1-5 (UTF-16LE) */
    uint8_t  attr;              /* Always 0x0F */
    uint8_t  type;              /* Always 0 for LFN */
    uint8_t  checksum;          /* Short name checksum */
    uint16_t name2[6];          /* Characters 6-11 (UTF-16LE) */
    uint16_t first_cluster;     /* Always 0 */
    uint16_t name3[2];          /* Characters 12-13 (UTF-16LE) */
} __attribute__((packed));

/* Sector cache entry */
typedef struct {
    uint32_t sector;       /* LBA of cached sector (0 = unused sentinel) */
    uint8_t  data[512];    /* sector payload */
    uint32_t last_access;  /* monotonic counter for LRU eviction */
    uint8_t  valid;        /* 1 = slot contains valid data */
    uint8_t  dirty;        /* 1 = modified, needs write-back; or SCACHE_MEMORY_ONLY */
    uint8_t  dir;          /* 1 = written as directory entries (fat32_write_dir_sector) */
    uint8_t  told;         /* 1 = its writer already knows these bytes did not land */
    uint8_t  reclaim;      /* 1 = a FAT sector whose only unwritten changes free clusters */
    uint8_t  stuck;        /* 1 = writing it to free the slot failed; its writer is yet to hear */
} scache_entry_t;

/* Modified and never to be written: what a sealed rename left in the cache. The slot stays,
 * so lookups go on seeing it, and no flush writes it or fails on it. */
#define SCACHE_MEMORY_ONLY 2u

/* Forward declaration */
struct fat32_volume;

/* In-memory file/directory node */
/* The guard of one chain walk (fat32_chain_visit): the volume's cluster count
 * bounds it, and Brent's cycle check ends a loop within a few visits of the
 * walk entering it, in constant space. */
struct fat32_chain_walk {
    uint32_t steps;     /* clusters visited */
    uint32_t mark;      /* the cluster later visits are compared with (0: none yet) */
    uint32_t power;     /* the length of the current comparison window */
    uint32_t lam;       /* visits since the mark was taken */
};
#define FAT32_CHAIN_WALK_INIT { 0u, 0u, 1u, 0u }

/* Runs of the chain a node remembers for its readers (Linux keeps 8 too), and
 * the places its last readers stopped. */
#define FAT32_READ_RUNS 8u
#define FAT32_READ_ENDS 8u
/* Sectors a replace's ownership walk of a directory reads in one device
 * request (4 KiB, one kmalloc page). */
#define FAT32_OWN_WALK_SECTORS 8u

struct fat32_file {
    struct vfs_node node;
    uint32_t first_cluster;
    uint32_t file_size;
    uint32_t dir_cluster;          /* parent directory cluster */
    uint8_t  sfn[11];              /* cached short-name (8.3 packed) as
                                    * stored on disk; populated by
                                    * fat32_read_dir. Never derived from the
                                    * name: lowercase "postcode.log" is
                                    * POSTCO~1LOG on disk, or ~2 if taken. */
    uint32_t dirent_cluster;       /* where its entry is (0: unknown). With the short name */
    uint32_t dirent_offset;        /* it says which entry: a damaged disk repeats short names */
    uint8_t  in_use;               /* open-node slot holds a file (open_files[] only) */
    struct fat32_volume *volume;   /* back-pointer to owning volume */
    uint64_t last_use;             /* open-node slot's last lookup (open_files[] only) */
    /* The chain from chain_first was proven to reach its end marker with no
     * free, bad or repeated cluster while the volume's fat_gen was chain_gen,
     * and cluster cur_cluster is its cur_index-th; it held chain_len clusters
     * ending at chain_tail. Valid only while chain_ok, chain_first and
     * chain_gen still match (fat32_chain_known): a write then starts from the
     * cursor and needs no cycle check, so sequential appends walk no chain.
     * The length and tail hold while the tail still reads as the end. */
    uint8_t  chain_ok;
    uint32_t chain_first;
    uint64_t chain_gen;
    uint32_t cur_index;
    uint32_t cur_cluster;
    uint32_t chain_len;
    uint32_t chain_tail;
    /* Runs of the chain reads have walked: in each slot whose bit is set in
     * read_valid, the index-th to the (index + len - 1)-th clusters of the
     * chain from read_first are cluster to cluster + len - 1, as the FAT stood
     * at fat_gen read_gen. A link appended at the chain's end leaves fat_gen
     * alone and moves no earlier cluster, so while both still match, a read
     * starts inside the run that holds its first cluster, or at the end of the
     * nearest run before it, instead of walking from the first cluster
     * (fat32_read). A contiguous file is one run, so a reader anywhere in it
     * walks no link; a fragmented one keeps its most recently used runs. */
    uint8_t  read_valid;
    uint32_t read_first;
    uint64_t read_gen;
    uint32_t read_tick;
    struct {
        uint32_t index;
        uint32_t cluster;
        uint32_t len;
        uint32_t used;
    } read_run[FAT32_READ_RUNS];
    /* Where readers stopped, apart from the runs: in each slot whose bit is
     * set in read_end_valid, the index-th cluster of the chain is cluster,
     * under the same read_first and read_gen. A read starts from the nearest
     * of these when it is nearer than every run, and at its end replaces the
     * place it walked past, so each reader of a fragmented file keeps one. */
    uint8_t  read_end_valid;
    struct {
        uint32_t index;
        uint32_t cluster;
        uint32_t used;
    } read_end[FAT32_READ_ENDS];
};

/* Per-volume state -- one for each mounted FAT32 partition.
 * Allocated via PMM (~40 KB). */
/* A directory is read in windows: the w-th holds the entries in bytes
 * w * FAT32_DIR_WINDOW_BYTES on of its chain, so a window's names always fit
 * one listing and a place in the chain names its window. The index of a
 * directory longer than one window records, for each window read so far in
 * order, where a fill of it starts (the window's start, or the start of a
 * long-name run crossing into it), how many live names it holds and a 32-bit
 * hash of each name it held when read and of each 8.3 name (dir_ix_hash).
 * A lookup reads only the windows whose hashes match, a complete index
 * answers a name the directory does not hold without reading it, and a
 * reader by position passes windows of deleted entries by their count. A
 * FAT32 directory holds at most 65536 entries, so the index never stops
 * short of one. */
#define FAT32_DIR_WINDOW_BYTES  (FAT32_MAX_DIR_ENTRIES * 32u)
#define FAT32_DIR_INDEX_NAMES   65536u
#define FAT32_DIR_INDEX_WINDOWS (FAT32_DIR_INDEX_NAMES / FAT32_MAX_DIR_ENTRIES)
_Static_assert(FAT32_DIR_INDEX_NAMES % FAT32_MAX_DIR_ENTRIES == 0, "whole windows");
#define FAT32_DIR_INDEXES 4u      /* long directories indexed at once */
/* Where a window's fill starts. */
struct fat32_dir_at {
    uint32_t cluster;
    uint32_t offset;
    struct fat32_chain_walk walk;
};
/* The hashes of one window's names: what each entry goes by, and its 8.3 name. */
struct fat32_dir_hashes {
    uint32_t name[FAT32_MAX_DIR_ENTRIES];
    uint32_t alias[FAT32_MAX_DIR_ENTRIES];
};
/* An index is a small header and single pages, so it never needs a run of
 * contiguous memory a fragmented machine may not have: the window starts in
 * FAT32_DIR_AT_PAGES pages, the name hashes in up to FAT32_DIR_HASH_PAGES pages
 * of FAT32_DIR_HASH_WINDOWS windows each, taken as windows are indexed
 * (dir_ix_at, dir_ix_hash). */
#define FAT32_DIR_AT_PER_PAGE   (4096u / (uint32_t)sizeof(struct fat32_dir_at))
#define FAT32_DIR_AT_PAGES      ((FAT32_DIR_INDEX_WINDOWS + 1u + FAT32_DIR_AT_PER_PAGE - 1u) / FAT32_DIR_AT_PER_PAGE)
#define FAT32_DIR_HASH_WINDOWS  (4096u / (uint32_t)sizeof(struct fat32_dir_hashes))
#define FAT32_DIR_HASH_PAGES    (FAT32_DIR_INDEX_WINDOWS / FAT32_DIR_HASH_WINDOWS)
_Static_assert(FAT32_DIR_HASH_WINDOWS * FAT32_DIR_HASH_PAGES == FAT32_DIR_INDEX_WINDOWS, "whole pages");
struct fat32_dir_index {
    uint32_t dir;          /* the directory indexed, FAT32_DIR_CACHE_NONE for none */
    uint32_t windows;      /* windows indexed, in order from the first entry */
    int      complete;     /* the index reached the directory's end */
    uint64_t used;         /* the volume's dir_index_tick at its last use */
    uint8_t  live[FAT32_DIR_INDEX_WINDOWS];    /* live names; a delete counts down */
    uint8_t  hashed[FAT32_DIR_INDEX_WINDOWS];  /* names hashed when it was read */
    struct fat32_dir_at *at_page[FAT32_DIR_AT_PAGES];
    struct fat32_dir_hashes *hash_page[FAT32_DIR_HASH_PAGES];
};
_Static_assert(sizeof(struct fat32_dir_index) <= 4096u, "the header is one kmalloc");

/* fat32_volume.label_read: the root's label entry not read yet, read, or
 * the root chain found broken (free, reserved or out-of-range link, a cycle,
 * past the 65536-entry limit), which is not walked again until the next
 * mount. FAT32_ROOT_BROKEN is the root label walk's answer for the last. */
#define FAT32_LABEL_UNREAD  0
#define FAT32_LABEL_READ    1
#define FAT32_LABEL_BROKEN  2
#define FAT32_ROOT_BROKEN   (-2)
/* No FAT entry holds this (entries are 28 bits): set before a link read, it
 * tells a failed read from a link that was read and refused. */
#define FAT32_LINK_UNREAD   0xFFFFFFFFu

struct fat32_volume {
    struct fat32_bpb    bpb;
    /* The volume label (11 chars + NUL, space-trimmed): BS_VolLab at mount,
     * replaced by the root directory's label entry once that has been read
     * (label_read, a FAT32_LABEL_* state), as Windows reads it. Written under
     * the volume lock. */
    char                label[12];
    int                 label_read;
    const struct blkdev *dev;
    int                 read_only;  /* device has no write path: mutations refused */
    /* The volume lock: held across a whole operation (FAT, directories, the
     * listing, the sector cache and the device I/O they need), with interrupts
     * on. Taken only through fat32_lock(); sync_mutex is never taken under it. */
    mutex_t             lock;
    uint32_t            lock_reentries; /* fat32_lock() refusals to a caller already holding it */
    struct fat32_file   root_file;
    struct fat32_file   dir_files[FAT32_MAX_DIR_ENTRIES];
    uint32_t            dir_file_count;
    uint32_t            dir_cached_cluster;  /* cluster whose entries are in dir_files[] */
    int                 dir_cache_valid;     /* dir_files[] is that directory's listing, even when empty */
    /* The listing holds the names of window dir_window of the directory, its
     * first one the directory's dir_base-th name. When the directory goes on
     * past the window, dir_more is set and the next window is read from byte
     * dir_cont_offset of cluster dir_cont_cluster, the chain guard going on
     * from dir_cont_walk (fat32_dir_listing_at). */
    uint32_t            dir_window;
    uint32_t            dir_base;
    int                 dir_base_known;  /* dir_base is the slot's place (a lookup may jump) */
    int                 dir_more;
    uint32_t            dir_cont_cluster;
    uint32_t            dir_cont_offset;
    struct fat32_chain_walk dir_cont_walk;
    /* The name indexes of the long directories looked up last, each made on
     * the first lookup past its directory's first listing (NULL until then,
     * or when no memory was free: then a lookup reads the directory in
     * order). fat32_dir_index_release frees them. */
    struct fat32_dir_index *dir_index[FAT32_DIR_INDEXES];
    uint64_t            dir_index_tick;
    /* The secret key of the index's name hash, drawn once per volume, so
     * nobody can choose names that share a hash (dir_name_hash). */
    uint64_t            dir_hash_key[2];
    int                 dir_hash_keyed;
    uint64_t            dir_listings_built;  /* listings read from the disk (fat32_read_dir) */
    /* The nodes finddir returns. dir_files[] is the listing of one directory
     * and is rebuilt for every other directory listed, so a node a handle
     * holds must not live there: it would become another file's node. A
     * file keeps its slot while open (ref_count); a free slot is reused
     * least recently looked up first. */
    struct fat32_file   open_files[FAT32_MAX_OPEN_FILES];
    uint64_t            open_tick;
#define FAT32_DIR_CACHE_NONE 0u   /* no listing cached: cluster 0 is never a directory */
    uint8_t             sector_buf[512];
    /* Sector cache */
    scache_entry_t      cache[SCACHE_SLOTS];
    uint32_t            cache_access;
    uint32_t            cache_retry;        /* the slot an ordinary flush starts at */
    /* The cluster before `cluster` in the directory `dir`, as a walk of its FAT chain last found
     * it; the oldest goes first. Used only while its link still says so. A long name needs up to two. */
#define FAT32_DIR_BEFORE 8u
    uint32_t            dir_before_next;
    struct { uint32_t dir, cluster, before; } dir_before[FAT32_DIR_BEFORE];
    /* FSInfo state */
    uint32_t            fsinfo_free_count;
    /* 1 while fsinfo_free_count was counted from the FAT (a scan or fsck) and
     * kept by allocation and release since; 0 for a count read from FSInfo,
     * a hint that a decision destroying data must confirm by counting. */
    int                 fsinfo_count_exact;
    uint32_t            fsinfo_next_free;
    int                 fsinfo_valid;
    int                 fsinfo_unread;   /* FSInfo sector configured, mount could not read it */
    int                 fsinfo_dirty;
    int                 fsinfo_failed;  /* its last read or write failed: a close leaves it alone */
    /* 1 when any sector reached blkdev_write since the last successful
     * blkdev_sync -- lets fat32_vfs_flush skip the (millisecond-class)
     * device cache flush when nothing changed. Writers set it with
     * __atomic stores; the flush gate reads/clears it ONLY under
     * sync_mutex (a lock-free exchange would let a second flusher skip
     * while the first sync is still in flight and return a false
     * durability ack). */
    volatile uint32_t   dirty_since_sync;
    /* Serializes the dirty-gate + blkdev_sync pair in fat32_vfs_flush.
     * Never acquired while holding vol->lock: a device flush callback may
     * take the volume lock (sync_mutex, then vol->lock). */
    mutex_t             sync_mutex;
    /* Volume health */
    uint8_t             volume_dirty;   /* 1 if FAT[1] dirty bit was clear on mount */
    uint8_t             needs_repair;   /* this session left lost space or an unverified entry: no clean marker.
                                         * Set by fat32_ask_repair */
    uint8_t             clears_unstored; /* folder space was cleared and the device has not confirmed it
                                         * (under lock): fat32_dir_clears_stored */
    uint32_t            reclaims_pending; /* replaced chains not yet freed (under lock): no clean marker */
    uint8_t             mounted_read_only; /* no write path at mount: FSInfo hints stay in memory */
    uint8_t             sealed;         /* shutdown begun (under lock): no replace is admitted */
    /* The device holds FAT[1] with bit 27 clear: the volume is marked in use.
     * Every write to the device waits for it (fat32_dev_write), so whatever a
     * session leaves half done is repaired at the next mount. Under vol->lock. */
    uint8_t             in_use_marked;
    uint8_t             clean_staged;   /* the clean marker is in the cache or on the device:
                                         * fat32_dev_write writes buffers as given */
    /* Moves on every FAT change that can shorten, cut, free or relink a chain
     * (any change to an entry that was not free, except fat32_link_fresh's link
     * of a just-allocated cluster after a chain's end), and around fsck. A
     * chain proven clean stays clean while it does not move. Under vol->lock. */
    uint64_t            fat_gen;
};

/* ---- fat32_core.c: String helpers, sector I/O, cache, FAT ops ---- */

/* String helpers (stateless -- no vol needed) */
void     fat32_strcpy(char *dst, const char *src, uint32_t max);
int      fat32_strcasecmp(const char *a, const char *b);
int      fat32_name_to_units(const char *name, uint16_t *units);
void     fat32_short_name_to_str(const uint8_t *raw, char *out);
void     fat32_short_name_stored(const uint8_t *raw, char *out);
void     fat32_label_to_str(const char *label, char *out);
/* An 11-byte FAT label field (root entry or BS_VolLab) into label[12], its
 * space or NUL padding trimmed. 0 with label empty when the field is damaged:
 * a control byte, or anything but padding after a NUL. */
int      fat32_label_from_field(const uint8_t *raw, char *label);
/* The same in an explicit OEM code page (the system's is NLS_CP_OEMCP). */
void     fat32_short_name_to_str_cp(const uint8_t *raw, uint32_t cp, int lower, char *out);
void     fat32_label_to_str_cp(const char *label, uint32_t cp, char *out);

/* Sector cache. scache_flush writes every dirty sector and returns 0 when the device has all
 * of them but the directory sectors whose failure was already reported, or that
 * scache_told names: those stay dirty, and each flush tries them until one fails again, the
 * next going on after it. -1 when any other write failed or could not be tried, and for as
 * long as a FAT sector is owed that holds more than freed clusters (`reclaim`). So 0 orders
 * what the caller wrote since its last flush, and says nothing of older directory changes or
 * of clusters not yet free on disk: a caller that needs the whole volume on the device (a
 * flush the user asked for, the clean marker of a shutdown, a repair, a rename to a free
 * name) uses scache_flush_all. vfs_unmount calls neither. Sectors kept in memory only
 * (scache_keep_in_memory) count in neither. */
int      scache_flush(struct fat32_volume *vol);
void     scache_keep_in_memory(struct fat32_volume *vol);
/* As scache_flush, but -1 for as long as anything is owed, whoever was told of it. */
int      scache_flush_all(struct fat32_volume *vol);
/* As scache_flush, but says what became of `sector` alone: on the device as cached; not
 * written, with what the device has in `device` (512 bytes); or not written and not read. The
 * device is asked once. */
enum { SCACHE_IS_WRITTEN, SCACHE_IS_READ, SCACHE_IS_UNKNOWN };
int      scache_flush_watch(struct fat32_volume *vol, uint32_t sector, uint8_t *device);
/* 1 when at least `slots` slots are free or can be taken without a write. */
int      scache_has_room(const struct fat32_volume *vol, int slots);
/* The writer of the directory sector knows its bytes may not land: no later flush of
 * another operation fails over them. */
void     scache_told(struct fat32_volume *vol, uint32_t sector);
/* 1 when the cache holds a change of `sector` that the device is not known to have. Bytes put
 * back to what the device holds are none. */
int      scache_sector_owed(struct fat32_volume *vol, uint32_t sector);
/* 1 when a FAT sector is not yet written. */
int      scache_fat_owed(const struct fat32_volume *vol);
/* 1 when a directory sector not known to be on the device has a live long-name slot with the
 * checksum `sum`. The slot may be another file's, or may be on the device: a filter, which costs
 * no device I/O. */
int      scache_long_name_owed(const struct fat32_volume *vol, uint8_t sum);
/* scache_keep_in_memory for one sector: lookups go on seeing its bytes, and no flush counts it. */
void     scache_keep_sector_in_memory(struct fat32_volume *vol, uint32_t sector);
/* 1 when one of the `count` 32-byte entries from `offset` of the directory sector is in the cache
 * and, after another try, not known to be on the device: a change of it failed, and the device has
 * something else there or cannot be read. It asks the device only when that sector is owed. While
 * it is 1 no new change of the entry may start: one that did not land would leave the device with
 * neither the old entry nor the new, which reads as torn. */
int      scache_entries_still_owed(struct fat32_volume *vol, uint32_t sector, uint32_t offset, uint32_t count);
/* 1 when the device is not known to have the whole name of a file, after another try: its short
 * entry `sfn` at `sector` and `offset` of the directory `dir_cluster`, or a slot of its long
 * name. What reports a file's change as done asks this first: without its name, a power cut
 * loses the file. */
int      fat32_name_still_owed(struct fat32_volume *vol, uint32_t dir_cluster, uint32_t sector,
                               uint32_t offset, const uint8_t sfn[11]);
/* What the device was handed before this call is durable before anything handed to it after.
 * Under the volume lock; 0 when so. */
int      fat32_device_order(struct fat32_volume *vol);
int      fat32_write_dir_sector(struct fat32_volume *vol, uint32_t sector, const void *buf);
void     scache_invalidate(struct fat32_volume *vol);

/* Sector I/O */
int      fat32_read_sector(struct fat32_volume *vol, uint32_t sector,
                            void *buf);
/* The one reader of a folder's sectors, as fat32_read_sector is of a single sector of the FAT or
 * a folder: both answer only with what two reads in a row gave alike. The other is for a file's
 * data and for a count of the FAT, and reads once. */
int      fat32_read_dir_sectors(struct fat32_volume *vol, uint32_t sector, uint32_t count, void *buf);
int      fat32_read_sectors_multi(struct fat32_volume *vol, uint32_t sector,
                                   uint32_t count, void *buf);
int      fat32_write_sector(struct fat32_volume *vol, uint32_t sector,
                             const void *buf);
int      fat32_write_sectors_multi(struct fat32_volume *vol, uint32_t sector,
                                    uint32_t count, const void *buf);

/* FAT entry manipulation */
uint32_t fat32_get_fat_entry(struct fat32_volume *vol, uint32_t cluster);
/* The sector cache takes `count` sectors from `buf` as what the device now
 * holds (after a direct write, or a write the device applied despite an
 * error). Volume lock held. */
void     fat32_sectors_written(struct fat32_volume *vol, uint32_t sector, uint32_t count, const void *buf);
int      fat32_read_fat_entry(struct fat32_volume *vol, uint32_t cluster, uint32_t *out);
#define FAT32_SET_PARTIAL (-2)   /* fat32_set_fat_entry: the FAT copies now disagree */
int      fat32_set_fat_entry(struct fat32_volume *vol, uint32_t cluster,
                              uint32_t value);
int      fat32_next_cluster_checked(struct fat32_volume *vol, uint32_t cluster,
                                     uint32_t *out);
uint32_t cluster_to_sector(struct fat32_volume *vol, uint32_t cluster);

/* BPB validation */
int      fat32_validate_bpb(struct fat32_volume *vol);
/* fat32_parse.c: decoding of on-disk bytes, no I/O and no volume state. */
uint32_t fat32_bpb_last_cluster(const struct fat32_bpb *bpb);
int      fat32_bpb_check(const struct fat32_bpb *bpb, const uint8_t *boot);
int      fat32_parse_boot_sector(const uint8_t *boot, uint64_t dev_sectors,
                                 struct fat32_bpb *bpb, char label[12]);
int      fat32_parse_fsinfo(const uint8_t *fsi, const struct fat32_bpb *bpb,
                            uint32_t *free_count, uint32_t *next_free);

/* What an entry of a directory is (fat32_dirent_kind). */
enum {
    FAT32_DE_END,      /* no entry from here on */
    FAT32_DE_FREE,     /* deleted */
    FAT32_DE_SLOT,     /* a long-name slot */
    FAT32_DE_LABEL,    /* the volume label */
    FAT32_DE_DOT,      /* "." or "..", the directory's own structure */
    FAT32_DE_FILE,     /* the short entry of a file or a directory */
};
int      fat32_dirent_kind(const struct fat32_dir_entry *de);

/* Which slots make a long-name run, met while a directory is walked in order. The one
 * rule for lookup, listing and repair. */
struct fat32_lfn_slots {
    uint8_t checksum;
    int     active;
    int     next_seq;
};
int      fat32_dirent_step(struct fat32_lfn_slots *s, const struct fat32_dir_entry *de);
int      fat32_lfn_slots_feed(struct fat32_lfn_slots *s, const struct fat32_lfn_entry *lfn);
int      fat32_lfn_slots_bind(struct fat32_lfn_slots *s, const uint8_t sfn[11]);

/* The same with the name the slots spell, as it is on the disk. */
typedef struct fat32_lfn_run {
    struct fat32_lfn_slots slots;
    uint16_t units[FAT32_LFN_RUN_UNITS];
} fat32_lfn_run_t;

void     fat32_lfn_run_reset(fat32_lfn_run_t *r);
void     fat32_lfn_run_feed(fat32_lfn_run_t *r, const struct fat32_lfn_entry *lfn);
int      fat32_lfn_run_name(const fat32_lfn_run_t *r, char out[FAT32_MAX_NAME]);
int      fat32_dirent_name(fat32_lfn_run_t *r, const struct fat32_dir_entry *de,
                           char out[FAT32_MAX_NAME]);
/* Highest cluster number that has data, a FAT entry, and a non-reserved value. */
uint32_t fat32_last_cluster(const struct fat32_volume *vol);
uint32_t fat32_exact_free_locked(struct fat32_volume *vol);
/* A change to a directory makes the cached listing stale. dir_cached_cluster
 * stays, so a rebuild of the same directory keeps the live state of its slots. */
/* The listing no longer matches the disk (a size or a first cluster
 * changed): read it again. Names and their places are unchanged, so the
 * name indexes stay. */
static inline void fat32_dir_listing_drop(struct fat32_volume *vol)
{
    vol->dir_file_count = 0;
    vol->dir_cache_valid = 0;
}

/* Directory `dir` changed its names: its listing and its name index go; the
 * listings and indexes of other directories still match the disk. */
static inline void fat32_dir_names_changed(struct fat32_volume *vol, uint32_t dir)
{
    uint32_t i;

    if (vol->dir_cached_cluster == dir)
        fat32_dir_listing_drop(vol);
    for (i = 0; i < FAT32_DIR_INDEXES; i++) {
        if (vol->dir_index[i] && vol->dir_index[i]->dir == dir)
            vol->dir_index[i]->dir = FAT32_DIR_CACHE_NONE;
    }
}

/* A directory changed its names: the listing and every name index go. */
static inline void fat32_dir_cache_invalidate(struct fat32_volume *vol)
{
    uint32_t i;

    fat32_dir_listing_drop(vol);
    for (i = 0; i < FAT32_DIR_INDEXES; i++) {
        if (vol->dir_index[i])
            vol->dir_index[i]->dir = FAT32_DIR_CACHE_NONE;
    }
}

int fat32_chain_visit(const struct fat32_volume *vol, uint32_t cluster, struct fat32_chain_walk *w);
void     fat32_validate_set_quiet(int q);  /* test code wraps to silence klog */

/* Dual-FAT compare and repair */
#define FAT32_CMP_FIX  1   /* rewrite a mismatched FAT2 sector from FAT1 */
#define FAT32_CMP_STOP 2   /* stop at the first unreadable sector */
int      fat32_compare_repair_fats(struct fat32_volume *vol, int flags);

/* Dirty volume marker -- reads/writes FAT[1] bit 27 */
void     fat32_read_dirty_marker(struct fat32_volume *vol);
int      fat32_set_dirty_marker(struct fat32_volume *vol);
int      fat32_dev_write(struct fat32_volume *vol, uint32_t sector, uint32_t count, const void *buf);
void     fat32_set_clean_marker(struct fat32_volume *vol);
void     fat32_mark_for_repair(struct fat32_volume *vol);
void     fat32_ask_repair(struct fat32_volume *vol);

/* FSInfo flush and free cluster scan */
/* 0 when the FSInfo sector holds the kept count (or there is none to keep);
 * -1 when it could not be written, and it stays dirty for the next flush. */
int      fat32_fsinfo_flush(struct fat32_volume *vol);
/* The one reader of the FSInfo sector: 1 with the sector in `buf`; 0 when the volume has
 * none, which a sector that reads and is no FSInfo settles for good; -1 when it cannot
 * be read. */
int      fat32_fsinfo_read(struct fat32_volume *vol, uint8_t *buf, uint32_t *count, uint32_t *next);
/* A pass over the FAT in order: it reads ahead as far as it has already come. */
struct fat32_fat_scan {
    uint8_t *run;           /* `pages` pages, or none: then a sector at a time through `one` */
    uint32_t pages;
    uint32_t first;         /* the FAT sectors held, from this one */
    uint32_t count;
    uint32_t last;          /* the last cluster of this pass */
    uint32_t gone;          /* sectors gone through without a gap: how far to read ahead */
    uint32_t alone_to;      /* a run that failed ended here: up to it a sector at a time */
    uint8_t  no_run;        /* there was no memory for a run */
    const uint8_t *held;    /* where they are: `run`, or `one` */
    uint8_t  one[512];
};
void     fat32_fat_scan_begin(struct fat32_fat_scan *scan, uint32_t last);
/* The FAT1 entry of `cluster`, no further than the last of the pass: 0, or -1 when its sector cannot be read. */
int      fat32_fat_scan_entry(struct fat32_volume *vol, struct fat32_fat_scan *scan, uint32_t cluster,
                              uint32_t *out);
void     fat32_fat_scan_end(struct fat32_fat_scan *scan);
uint32_t fat32_count_free_clusters(struct fat32_volume *vol);
void     fat32_load_fsinfo(struct fat32_volume *vol, int trust_count, uint32_t counted);
int      fat32_release_cluster(struct fat32_volume *vol, uint32_t cluster);

/* A run of consecutive clusters of one chain, as a shrink records its tail. */
struct fat32_run {
    uint32_t start;
    uint32_t len;
};
/* Runs kept in kmalloc'd chunks of one page, chained, so the list grows with
 * the tail (8 bytes a fragment) instead of stopping at a fixed count. */
#define FAT32_RUN_CHUNK ((4096u - 16u) / sizeof(struct fat32_run))
struct fat32_run_chunk {
    struct fat32_run_chunk *next;
    uint32_t                n;
    uint32_t                pad;
    struct fat32_run        runs[FAT32_RUN_CHUNK];
};
_Static_assert(sizeof(struct fat32_run_chunk) <= 4096u, "a run chunk is one kmalloc page");
struct fat32_run_list {
    struct fat32_run_chunk *head;
    struct fat32_run_chunk *tail;
    int                     failed;   /* a chunk could not be had: the list is partial */
};
#define FAT32_RUN_LIST_INIT { (struct fat32_run_chunk *)0, (struct fat32_run_chunk *)0, 0 }
void     fat32_run_list_add(struct fat32_run_list *list, uint32_t cluster);
void     fat32_run_list_free(struct fat32_run_list *list);
int      fat32_run_list_sort(struct fat32_run_list *runs, uint32_t total);
void     fat32_release_tail(struct fat32_volume *vol, uint32_t tail, struct fat32_run_list *runs);
/* The kept free count no longer says what the FAT does (an update changed one
 * FAT copy and not the other): unknown in memory and, at the next FSInfo
 * flush, on disk, so no later mount trusts the old number. */
void     fat32_free_count_lost(struct fat32_volume *vol);

/* Cluster allocation */
uint32_t fat32_alloc_cluster(struct fat32_volume *vol);
void     fat32_free_chain(struct fat32_volume *vol, uint32_t cluster);
void     fat32_forget_chain(struct fat32_volume *vol, uint32_t head);
int      fat32_zero_cluster(struct fat32_volume *vol, uint32_t cluster);
int      fat32_fill_fresh_cluster(struct fat32_volume *vol, uint32_t cluster, uint32_t off,
                                  const uint8_t *data, uint32_t len, uint8_t *scratch,
                                  uint32_t scratch_len);
int      fat32_link_fresh(struct fat32_volume *vol, uint32_t last, uint32_t next);
/* fat32_set_fat_entry that leaves fat_gen alone: only for linking `value`, a
 * cluster just allocated (its entry an end marker), after `cluster`, the end of
 * a chain. That link cannot shorten a chain or close a cycle. */
int      fat32_set_fat_link(struct fat32_volume *vol, uint32_t cluster, uint32_t value);
/* End the chain that starts at `head` at its cluster `last`: every cached run
 * or reader place of that chain is forgotten first (fat32_forget_chain), so
 * the cut leaves fat_gen alone and other files' readers keep their places. */
int      fat32_cut_chain(struct fat32_volume *vol, uint32_t head, uint32_t last);

/* ---- fat32_dir.c: Directory operations ---- */

/* Where a directory entry lives, as found by fat32_dir_lookup. */
struct fat32_dirent_loc {
    uint32_t cluster;      /* directory cluster holding the short entry */
    uint32_t byte_offset;  /* its byte offset within that cluster */
    uint32_t run_cluster;  /* where the entry's run starts: its first LFN slot, */
    uint32_t run_offset;   /* or the short entry itself when it has no long name */
    uint32_t run_entries;  /* LFN slots + 1 */
    /* The directory and the place of `cluster` in its chain (0 for the first),
     * as fat32_dir_lookup found them: dir is FAT32_DIR_CACHE_NONE when the
     * entry was reached another way. A delete uses them to keep the
     * directory's name index exact. */
    uint32_t dir;
    uint32_t ordinal;      /* FAT32_DIR_ORDINAL_UNKNOWN: the directory is known, the place not */
    struct fat32_dir_entry de;
};
#define FAT32_DIR_ORDINAL_UNKNOWN 0xFFFFFFFFu

/* Whether an entry other than `besides` goes by `name` (an 8.3 alias does not count): 1
 * or 0, -1 when that could not be told. */
int      fat32_dir_name_taken(struct fat32_volume *vol, uint32_t dir_cluster, const char *name,
                              const struct fat32_dirent_loc *besides);
/* Resolve a name in one directory: the long name of a run validated against its
 * short entry, an entry's own 8.3 name, or as a last resort a long-named file's
 * on-disk alias. Never a short name re-derived from `name`, because the numeric
 * tail depends on what the directory held at create time and a guess resolves to
 * some OTHER file. 1 = found, 0 = absent, -1 = absence could not be proven (the
 * chain is corrupt, or an allocation or read failed). */
int      fat32_dir_lookup(struct fat32_volume *vol, uint32_t dir_cluster,
                          const char *name, struct fat32_dirent_loc *loc);
/* Write loc->de back over the short entry it was read from. */
int      fat32_dir_rewrite_entry(struct fat32_volume *vol,
                                 const struct fat32_dirent_loc *loc);
/* What a flush of one short entry came to, read back from the device when the flush failed:
 * it holds the new 32 bytes, still the old ones, or something else or an error. */
#define FAT32_ENTRY_LANDED      0
#define FAT32_ENTRY_NOT_LANDED  (-1)
#define FAT32_ENTRY_UNKNOWN     (-2)
int      fat32_dir_run_still_owed(struct fat32_volume *vol, const struct fat32_dirent_loc *loc);
/* Write `buf`, a sector of the directory `dir_cluster` with one entry changed from `was`, and say
 * whether the device has the change. Unless it has, the entry is put back as it was, owed to the
 * device. Every change of a live file's entry comes through here, and is refused, with nothing
 * written, while some of the file's name is owed. */
int      fat32_dir_change_entry(struct fat32_volume *vol, uint32_t dir_cluster, uint32_t sector, uint32_t offset,
                                const struct fat32_dir_entry *was, uint8_t *buf);
int      fat32_read_proved(const struct fat32_volume *vol, uint32_t sector, uint32_t count, void *buf);
/* 1 when one sector holds the short entries of both: one write changes both. */
int      fat32_dir_same_sector(const struct fat32_dirent_loc *a, const struct fat32_dirent_loc *b);
int      fat32_dir_flush_entry(struct fat32_volume *vol, uint32_t sector, uint32_t offset,
                               const struct fat32_dir_entry *before, const struct fat32_dir_entry *after);
int      fat32_dir_flush_loc(struct fat32_volume *vol, const struct fat32_dirent_loc *loc,
                             const struct fat32_dir_entry *before, const struct fat32_dir_entry *after);
/* loc->de back over the short entry after a change that is not known to have landed: the
 * device gets it at the next flush, which fails no other operation over it. */
void     fat32_dir_put_back(struct fat32_volume *vol, const struct fat32_dirent_loc *loc);
/* Delete the short entry on the device, then its LFN run: FAT32_ENTRY_LANDED, or the entry
 * is put back and nothing else changed. loc->de must hold the entry. */
int      fat32_dir_remove_entries(struct fat32_volume *vol,
                                  const struct fat32_dirent_loc *loc);
/* The two halves of it, for a caller that has a step between them. A run in more than one sector goes
 * once the device has made what came before durable, the short entry's removal with it. */
int      fat32_dir_remove_short(struct fat32_volume *vol, const struct fat32_dirent_loc *loc);
void     fat32_dir_remove_run(struct fat32_volume *vol, const struct fat32_dirent_loc *loc);
/* Delete only the LFN run, on the device, leaving the file under its 8.3 name.
 * -1 = it failed and the long name is put back, on the device unless the log says not. */
int      fat32_dir_drop_long_name(struct fat32_volume *vol,
                                  const struct fat32_dirent_loc *loc);
/* Hide an entry from every lookup, in the cache only. Its LFN slots stay, so
 * whatever the device still holds keeps its long name. */
int      fat32_dir_hide_entry(struct fat32_volume *vol,
                              const struct fat32_dirent_loc *loc);
/* Take back a just-published entry that never reached the device, from the
 * cache, without touching the device. */
int      fat32_dir_discard_entries(struct fat32_volume *vol,
                                   const struct fat32_dirent_loc *loc);

/* LFN helpers */
uint8_t  fat32_lfn_checksum(const uint8_t sfn[11]);
int      fat32_lfn_slot_count(const char *name);
int      fat32_needs_lfn(const char *name);
/* Whether a file can go by `name`: checked before anything is looked up or allocated for
 * a new one, and of every long name read from the disk. */
int      fat32_name_storable(const char *name);
int      fat32_generate_sfn(struct fat32_volume *vol, uint32_t dir_cluster, const char *name,
                            const struct fat32_dirent_loc *renamed, uint8_t *sfn);
int      fat32_find_free_dir_slots(struct fat32_volume *vol,
                                    uint32_t dir_cluster, uint32_t count,
                                    uint32_t *out_sector, uint32_t *out_offset,
                                    uint32_t *out_cluster);
/* Write a new entry and its long-name run whole, but deleted, and flush: no reader
 * sees it, and what the slots held before is gone. `loc` says where it is. */
int      fat32_dir_stage(struct fat32_volume *vol, uint32_t dir_cluster,
                         const char *name, const struct fat32_dir_entry *de,
                         struct fat32_dirent_loc *loc);
/* Make a staged entry live on the device, its run first: FAT32_ENTRY_LANDED, _NOT_LANDED (no
 * reader of the device sees it; discard it), or _UNKNOWN. With `ordered` all written before is durable
 * before the short entry is: the run, or a power cut could leave a bare 8.3 alias, which beside
 * another name of the file would be the one a repair keeps; and the entry a rename copied, or the
 * two could disagree, and no repair picks one. */
int      fat32_dir_commit(struct fat32_volume *vol, const struct fat32_dirent_loc *loc, int ordered);
/* The rename record. write: `from` is renamed to `to`. Both writers do what they can
 * and report no failure: a volume may have no FSInfo sector, or one that takes no writes.
 * write: 1 when the device was asked to write it, so it may be there to clear.
 * read: 1 when there is one. */
int      fat32_rename_record_write(struct fat32_volume *vol,
                                   const struct fat32_dirent_loc *from,
                                   const struct fat32_dirent_loc *to);
void     fat32_rename_record_clear(struct fat32_volume *vol);
int      fat32_rename_record_read(struct fat32_volume *vol,
                                  struct fat32_rename_record *rec);
int      fat32_find_free_dir_slot(struct fat32_volume *vol,
                                   uint32_t dir_cluster,
                                   uint32_t *out_sector,
                                   uint32_t *out_offset,
                                   uint32_t *out_cluster);
int      fat32_write_dir_entry(struct fat32_volume *vol, uint32_t sector,
                                uint32_t offset,
                                const struct fat32_dir_entry *entry);
int      fat32_read_dir(struct fat32_volume *vol, uint32_t cluster);
int      fat32_dir_listing_at(struct fat32_volume *vol, uint32_t dir_cluster, uint32_t index,
                              struct fat32_file **slot);
struct fat32_file *fat32_dir_listing_find(struct fat32_volume *vol, uint32_t dir_cluster,
                                          const char *name);
void     fat32_dir_index_release(struct fat32_volume *vol);
/* Set the size of the file whose entry starts at `f->first_cluster`: at the
 * entry's recorded place when it still holds that file, else by a walk of its
 * directory, which records the place for the next update. */
int      fat32_update_dir_size(struct fat32_volume *vol, struct fat32_file *f, uint32_t new_size);
/* A native overwrite or supersede of `f` on its own directory entry (found at
 * its recorded place, else as the one entry with its short name and first
 * cluster): -VFS_OPEN_EACCES when the entry keeps a hidden or system bit
 * `attributes` lacks, else unless `check_only` one sector write makes it an
 * empty file with `attributes` plus archive, then its old chain is freed.
 * -1 = not found, ambiguous, or nothing written. Volume lock held. */
int      fat32_replace_entry(struct fat32_volume *vol, struct fat32_file *f, uint32_t attributes,
                             int check_only, uint32_t *old_chain);
/* The device-cache sync of everything that reached blkdev_write. Sleeps:
 * never with vol->lock held. 0, or -1 when the device refused. */
int      fat32_device_sync(struct fat32_volume *vol);
/* Take the volume lock: 0 once held, -1 with nothing touched when this caller
 * cannot take it safely (a panic, a CPU other than the BSP, IRQL above APC, or
 * the caller holding it already). A caller that cannot sleep tries once. */
int      fat32_lock(struct fat32_volume *vol);
void     fat32_unlock(struct fat32_volume *vol);
/* 1 when the running thread holds the volume lock. */
int      fat32_lock_held(struct fat32_volume *vol);
/* The whole entry of the open file `f`, long-name slots included, at its recorded place:
 * 0, or -1 when that place does not hold it or the directory cannot be read that far. */
int      fat32_dir_own_loc(struct fat32_volume *vol, const struct fat32_file *f,
                           struct fat32_dirent_loc *loc);
/* The short entry of the open file `f`, for a change that leaves its name: its sector is read
 * into `buf`, and the entry returned lies in it, to be changed there and the sector written
 * back. NULL where fat32_dir_own_loc fails. */
struct fat32_dir_entry *fat32_dir_own_entry(struct fat32_volume *vol, const struct fat32_file *f,
                                            uint8_t buf[512], uint32_t *sector);
/* The name the entry `loc`, as a lookup found it, goes by, read from its own run: 0 or -1. */
int      fat32_dir_entry_name(struct fat32_volume *vol, const struct fat32_dirent_loc *loc,
                              char name[FAT32_MAX_NAME]);
/* 1 when `first`, as an entry of directory `dir_cluster` names it, is the cluster of the
 * root or of that directory itself: a damaged entry, which no operation may act on, since
 * a write or a delete through it would destroy the directory. The volume is marked for
 * repair. Any other shared chain is the repair's to find: it reads the whole volume. */
int      fat32_entry_misplaced(struct fat32_volume *vol, uint32_t dir_cluster, uint32_t first);
/* Read the sector of `f`'s own short entry into `buf` (512 bytes): 0 with its sector and
 * its offset in it, -1 when it was not found, could not be read or is in doubt. */
int      fat32_own_entry(struct fat32_volume *vol, struct fat32_file *f, uint8_t *buf,
                         uint32_t *sector_out, uint32_t *off_out);
#define FAT32_LINK_UNSURE (-2)   /* the entry's write failed: it may name the cluster */
int      fat32_link_first_cluster(struct fat32_volume *vol, struct fat32_file *f, uint32_t cluster,
                                  uint32_t new_size);
void     fat32_stamp_create(struct fat32_dir_entry *de);
void     fat32_stamp_modify(struct fat32_dir_entry *de);

/* ---- fat32_write.c: Write API ---- */

int      fat32_truncate(struct fat32_volume *vol, uint32_t dir_cluster,
                         const char *name, uint32_t new_size);
int      fat32_rmdir(struct fat32_volume *vol, uint32_t parent_cluster,
                      const char *name);
int      fat32_flush_disk(struct fat32_volume *vol);

/* By the open file's own entry, whatever else goes by its name. */
int      fat32_set_attr(struct fat32_volume *vol, const struct fat32_file *f, uint8_t new_attr);
int      fat32_set_times(struct fat32_volume *vol, const struct fat32_file *f,
                          const filetime_t *ctime_p, const filetime_t *mtime_p,
                          const filetime_t *atime_p);
int      fat32_set_basic(struct fat32_volume *vol, const struct fat32_file *f, const filetime_t *ctime_p,
                         const filetime_t *mtime_p, const filetime_t *atime_p, uint32_t attributes);
int      fat32_rename_open(struct fat32_volume *vol, const struct fat32_file *f,
                            const char *new_name, uint32_t flags);
int      fat32_truncate_file(struct fat32_volume *vol, struct fat32_file *f, uint32_t new_size);

/* Volume-aware write functions (used by VFS ops layer) */
int      fat32_create_file_vol(struct fat32_volume *vol, uint32_t dir_cluster,
                                const char *name);
int      fat32_create_dir_vol(struct fat32_volume *vol, uint32_t parent_cluster,
                               const char *name);
/* The last close of `f`, an open-file slot, deletes its file or empty directory. */
int      fat32_delete_open(struct fat32_volume *vol, const struct fat32_file *f);
int      fat32_delete_file_vol(struct fat32_volume *vol, uint32_t dir_cluster,
                                const char *name);
int      fat32_rename_vol(struct fat32_volume *vol, uint32_t dir_cluster,
                           const char *old_name, const char *new_name,
                           uint32_t flags);

/* ---- fat32_fsck.c: Filesystem consistency checker ---- */

int      fat32_fsck(struct fat32_volume *vol, int fix);

/* ---- fat32_ops.c: VFS ops tables ---- */

extern struct vfs_ops fat32_file_ops;
extern struct vfs_ops fat32_dir_ops;

#ifdef KERNEL_TESTS
/* fat32_dir.c: the ownership walk's FAT store, driven over a cluster list. */
extern uint32_t g_fat32_own_test_grow_fail_np;
int fat32_own_fat_test_walk(struct fat32_volume *vol, const uint32_t *clusters, uint32_t n,
                            uint32_t *out);
#endif
