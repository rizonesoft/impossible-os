/* ============================================================================
 * fat32_ops.c -- VFS operations, stat, init, driver registration
 *
 * VFS ops tables (file + directory), all VFS wrapper functions,
 * fat32_stat (path-based metadata lookup), fat32_init, fat32_get_root,
 * and fat32_get_driver.
 *
 * All VFS wrappers extract the fat32_volume via:
 *   struct fat32_file *f = (struct fat32_file *)node->fs_data;
 *   struct fat32_volume *vol = f->volume;
 * ============================================================================ */

#include "fat32_internal.h"
#include "libc/string.h"     /* strcmp */
#include "kernel/mm/pmm.h"
#include "kernel/panic.h"
#include "kernel/smp.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/task.h"

/* ---- The volume lock ----
 *
 * A sleepable mutex held across a whole operation, device I/O included, with
 * interrupts on: a device that completes by interrupt (NVMe, VirtIO) can then
 * finish, and timer ticks keep counting while a large delete or a free-space
 * count runs. Linux vfat and FastFAT hold one volume lock the same way.
 *
 * A caller that cannot take it safely is refused before the mutex is touched,
 * and its operation fails as on an I/O error:
 *  - a panic: another CPU may be stopped inside an operation;
 *  - a CPU other than the BSP: only the BSP runs threads, and a mutex's owner
 *    is the BSP's running thread, so an AP DPC would take it in that thread's
 *    name and could never release it once the BSP switched;
 *  - IRQL above APC, where nothing may wait;
 *  - the holder itself: a klog() under the lock whose disk sink writes back
 *    into this volume (counted in lock_reentries; mutex_lock would only warn
 *    and return, and the inner operation would release the outer's lock).
 * A caller that cannot sleep (interrupts off, or no thread yet: the Phase 2
 * mount) tries once. */
int fat32_lock_held(struct fat32_volume *vol)
{
    return mutex_held_by_current(&vol->lock);
}

int fat32_lock(struct fat32_volume *vol)
{
    if (panic_in_progress() || smp_cpu_id() != 0 || KeGetCurrentIrql() > APC_LEVEL)
        return -1;
    if (fat32_lock_held(vol)) {
        __atomic_fetch_add(&vol->lock_reentries, 1u, __ATOMIC_RELAXED);
        return -1;
    }
    if (irqs_enabled() && thread_current()) {
        mutex_lock(&vol->lock);
        return 0;
    }
    return mutex_trylock(&vol->lock) ? 0 : -1;
}

/* The volume lock for an operation that changes metadata (entries, the FAT,
 * file bytes): refused once the clean marker is staged (sealed), because the
 * marker vouches for the volume as it stood and a later change would reach
 * the next mount unrepaired. fat32_mark_dirty unseals. */
static int fat32_lock_mutate(struct fat32_volume *vol)
{
    if (fat32_lock(vol) != 0)
        return -1;
    if (vol->sealed) {
        fat32_unlock(vol);
        return -1;
    }
    return 0;
}

void fat32_unlock(struct fat32_volume *vol)
{
    mutex_unlock(&vol->lock);
}

/* Link the allocated, already written cluster `next` after `last`, the end of
 * a chain. 0 on success. A link the FAT copies took only in part may already
 * name `next`, so it goes back to the free pool only once `last` is marked the
 * end again in every copy; if that cannot be done it stays allocated (a lost
 * cluster, which fsck keeps), never free while a copy links to it. */
int fat32_link_fresh(struct fat32_volume *vol, uint32_t last, uint32_t next)
{
    if (fat32_set_fat_link(vol, last, next) == 0)
        return 0;
    if (fat32_set_fat_entry(vol, last, 0x0FFFFFFF) == 0)
        fat32_free_chain(vol, next);
    else {
        fat32_ask_repair(vol);   /* a lost cluster: no clean marker over it */
        klog(LOG_WARN, "fat32", "extend: link of cluster %u half written; kept allocated",
             (uint64_t)next);
    }
    return -1;
}

/* ---- Forward declarations for VFS ops tables ---- */

static int fat32_file_open(struct vfs_node *node, uint32_t flags);
static int fat32_file_close(struct vfs_node *node);
static int fat32_file_read(struct vfs_node *node, uint32_t offset,
                           uint32_t size, uint8_t *buffer);
static int fat32_file_write_vfs(struct vfs_node *node, uint32_t offset,
                                uint32_t size, const uint8_t *buffer);
static int fat32_grow_zero(struct fat32_volume *vol, struct fat32_file *f, struct vfs_node *node,
                           uint32_t new_size);
static int fat32_readdir_into(struct vfs_node *node, uint32_t index,
                              struct vfs_dirent *out);
static struct vfs_node *fat32_finddir(struct vfs_node *node, const char *name);
static int fat32_name_state(struct vfs_node *node, const char *name);
static int fat32_vfs_create(struct vfs_node *parent, const char *name,
                            uint8_t type);
static int fat32_vfs_unlink(struct vfs_node *parent, const char *name);
static int fat32_vfs_rename(struct vfs_node *parent,
                            const char *old_name, const char *new_name,
                            uint32_t flags);
static int fat32_vfs_stat(struct vfs_node *node, struct vfs_stat *st);
static int fat32_vfs_truncate(struct vfs_node *node, uint64_t new_size);
static int fat32_vfs_mkdir(struct vfs_node *parent, const char *name);
static int fat32_vfs_rmdir(struct vfs_node *parent, const char *name);
static int fat32_vfs_set_attr(struct vfs_node *node, uint32_t attributes);
static int fat32_vfs_replace(struct vfs_node *node, uint32_t attributes);
static int fat32_vfs_set_times(struct vfs_node *node,
                               const filetime_t *ctime_p,
                               const filetime_t *mtime_p,
                               const filetime_t *atime_p);
static int fat32_vfs_set_basic(struct vfs_node *node, const filetime_t *ctime_p, const filetime_t *mtime_p,
                               const filetime_t *atime_p, uint32_t attributes);
static int fat32_vfs_flush(struct vfs_node *node);
static int fat32_vfs_delete_open(struct vfs_node *node);
static int fat32_vfs_rename_open(struct vfs_node *node, const char *new_name, uint32_t flags);
static int fat32_vfs_name(struct vfs_node *node, char *out, uint32_t cap);
static int fat32_vfs_volume_label(struct vfs_node *node, char *out, uint32_t cap);
static int fat32_vfs_volume_info(struct vfs_node *node, struct vfs_volume_info *out, uint32_t want);

_Static_assert(VFS_SHORT_NAME_MAX == FAT32_SFN_STR, "a dirent holds the widest 8.3 alias FAT32 renders");

/* Helper: extract volume from a VFS node */
static struct fat32_volume *vol_from_node(struct vfs_node *node)
{
    struct fat32_file *f = (struct fat32_file *)node->fs_data;
    return f ? f->volume : (struct fat32_volume *)0;
}

/* The directory `node` holds: its first cluster, or 0 when its entry names none the volume
 * has: an end-of-chain mark, say, would list as an empty directory that takes no file.
 * Only the volume's root starts at the root cluster: a damaged directory that names no
 * cluster is refused, never taken for the root, whose files a clean-up of it would delete. */
static uint32_t dir_cluster_from_node(struct vfs_node *node)
{
    struct fat32_file *f = (struct fat32_file *)node->fs_data;

    if (!f || !f->volume || f->first_cluster < 2 || f->first_cluster > fat32_last_cluster(f->volume))
        return 0;
    return f->first_cluster;
}

/* ---- VFS ops tables ---- */

struct vfs_ops fat32_file_ops = {
    .open    = fat32_file_open,
    .close   = fat32_file_close,
    .read    = fat32_file_read,
    .write   = fat32_file_write_vfs,
    .finddir = (void *)0,
    .create  = (void *)0,
    .unlink  = (void *)0,
    .rename  = (void *)0,
    .stat    = fat32_vfs_stat,
    .truncate = fat32_vfs_truncate,
    .mkdir   = (void *)0,
    .rmdir   = (void *)0,
    .set_attr = fat32_vfs_set_attr,
    .replace  = fat32_vfs_replace,
    .set_times = fat32_vfs_set_times,
    .set_basic = fat32_vfs_set_basic,
    .flush   = fat32_vfs_flush,
    .delete_open = fat32_vfs_delete_open,
    .rename_open = fat32_vfs_rename_open,
    .name = fat32_vfs_name,
    .volume_label = fat32_vfs_volume_label,
    .volume_info  = fat32_vfs_volume_info,
};

struct vfs_ops fat32_dir_ops = {
    .open    = fat32_file_open,
    .close   = (void *)0,
    .read    = (void *)0,
    .write   = (void *)0,
    .readdir_entry = fat32_readdir_into,
    .finddir = fat32_finddir,
    .name_state = fat32_name_state,
    .create  = fat32_vfs_create,
    .unlink  = fat32_vfs_unlink,
    .rename  = fat32_vfs_rename,
    .stat    = fat32_vfs_stat,
    .truncate = (void *)0,
    .mkdir   = fat32_vfs_mkdir,
    .rmdir   = fat32_vfs_rmdir,
    .set_attr = fat32_vfs_set_attr,
    .set_times = fat32_vfs_set_times,
    .set_basic = fat32_vfs_set_basic,
    .flush   = fat32_vfs_flush,
    .delete_open = fat32_vfs_delete_open,
    .rename_open = fat32_vfs_rename_open,
    .name = fat32_vfs_name,
    .volume_label = fat32_vfs_volume_label,
    .volume_info  = fat32_vfs_volume_info,
    .short_names = 1,
};

static struct vfs_fs_driver fat32_driver = {
    .name      = "FAT32",
    .ops       = &fat32_dir_ops,
    .priv_data = (void *)0,
};

/* ---- File operations ---- */

_Static_assert(FAT32_ATTR_READ_ONLY == VFS_ATTR_READONLY && FAT32_ATTR_HIDDEN == VFS_ATTR_HIDDEN &&
               FAT32_ATTR_SYSTEM == VFS_ATTR_SYSTEM && FAT32_ATTR_ARCHIVE == VFS_ATTR_ARCHIVE,
               "FAT stores the Windows attribute bits");

static int fat32_file_open(struct vfs_node *node, uint32_t flags)
{
    struct fat32_volume *vol = vol_from_node(node);

    /* A read-only volume refuses every open that would change the file. */
    if (vol && vol->read_only &&
        (flags & (VFS_O_WRITE | VFS_O_APPEND | VFS_O_TRUNC | VFS_O_SUPERSEDE | VFS_O_DELETE |
                  VFS_O_DELETE_ON_CLOSE)))
        return -VFS_OPEN_EROFS;
    /* A native overwrite or supersede of a hidden or system file must ask
     * for those bits, as FastFAT refuses it (STATUS_ACCESS_DENIED): checked
     * here so the open fails cleanly, and again by the replace itself. */
    if (vol && (flags & (VFS_O_NTATTRS | VFS_O_TRUNC)) == (VFS_O_NTATTRS | VFS_O_TRUNC) &&
        node->type & VFS_FILE) {
        int rc;

        if (fat32_lock(vol) != 0)
            return -1;
        rc = fat32_replace_entry(vol, (struct fat32_file *)node->fs_data, vfs_open_attrs(flags), 1,
                                 (uint32_t *)0);
        fat32_unlock(vol);
        if (rc != 0)
            return rc;
    }
    return 0;
}

/* 1 when the device is not known to have the whole name of `f`, after another try. */
static int fat32_name_owed(struct fat32_volume *vol, const struct fat32_file *f)
{
    if (f->dirent_cluster < 2 || f->dirent_cluster > fat32_last_cluster(vol))
        return 0;
    return fat32_name_still_owed(vol, f->dir_cluster,
                                 cluster_to_sector(vol, f->dirent_cluster) + f->dirent_offset / 512u,
                                 f->dirent_offset % 512u, f->sfn);
}

/* Close writes the free count and then the volume's cached sectors back.
 * A close refused the lock, or whose write-back failed, reports it: the data
 * may still be only in the cache. The free count is the volume's, not the file's: one
 * that cannot be written stays owed, and a flush or the unmount tries it again and
 * reports it. The closes between do not, each waiting on the failing sector. The file's own
 * name does fail it while the device is not known to have it: without it the data is lost. */
static int fat32_file_close(struct vfs_node *node)
{
    struct fat32_volume *vol = vol_from_node(node);
    int rc;

    if (!vol)
        return 0;
    if (fat32_lock(vol) != 0)
        return -1;
    if (!vol->fsinfo_failed)
        (void)fat32_fsinfo_flush(vol);
    rc = scache_flush(vol);
    if (fat32_name_owed(vol, (const struct fat32_file *)node->fs_data))
        rc = -1;
    fat32_unlock(vol);
    return rc;
}

/* A read under the volume lock: the FAT walks and the sector reads share the
 * sector cache with every writer of the volume. */
static int fat32_file_read_held(struct vfs_node *node, uint32_t offset, uint32_t size,
                                uint8_t *buffer);

static int fat32_file_read(struct vfs_node *node, uint32_t offset,
                           uint32_t size, uint8_t *buffer)
{
    struct fat32_file *f = (struct fat32_file *)node->fs_data;
    struct fat32_volume *vol = f ? f->volume : (struct fat32_volume *)0;
    int rc;

    if (!vol)
        return 0;
    if (fat32_lock(vol) != 0)
        return -1;
    rc = fat32_file_read_held(node, offset, size, buffer);
    fat32_unlock(vol);
    return rc;
}

/* The run of f's chain to start a read of its skip-th cluster from: the one
 * holding it, else the one ending nearest before it. FAT32_READ_RUNS when
 * no run lies at or before it. */
static uint32_t fat32_read_run_find(const struct fat32_file *f, uint32_t skip)
{
    uint32_t p, best = FAT32_READ_RUNS, reach = 0, r;

    for (p = 0; p < FAT32_READ_RUNS; p++) {
        if (!(f->read_valid & (1u << p)) || f->read_run[p].index > skip)
            continue;
        r = f->read_run[p].index + f->read_run[p].len - 1u;
        if (r > skip)
            r = skip;
        if (best == FAT32_READ_RUNS || r > reach) {
            best = p;
            reach = r;
        }
    }
    return best;
}

/* The reader's place nearest at or before f's skip-th cluster, or
 * FAT32_READ_ENDS when none lies there. */
static uint32_t fat32_read_end_find(const struct fat32_file *f, uint32_t skip)
{
    uint32_t p, best = FAT32_READ_ENDS;

    for (p = 0; p < FAT32_READ_ENDS; p++) {
        if (!(f->read_end_valid & (1u << p)) || f->read_end[p].index > skip)
            continue;
        if (best == FAT32_READ_ENDS || f->read_end[p].index > f->read_end[best].index)
            best = p;
    }
    return best;
}

/* A read of f from its from-th cluster stopped at the index-th, `cluster`:
 * that is now where the reader is. It replaces the place the read continued
 * from (one at the cluster it started in or the one before), else takes a
 * free slot, else the one used least recently. A place the read only walked
 * past, on a seek, is another reader's and stays. */
static void fat32_read_end_record(struct fat32_file *f, uint32_t from, uint32_t index,
                                  uint32_t cluster)
{
    uint32_t p, slot = FAT32_READ_ENDS, lru = FAT32_READ_ENDS;

    if (cluster < 2u || cluster >= FAT32_EOC)
        return;
    for (p = 0; p < FAT32_READ_ENDS; p++) {
        if (!(f->read_end_valid & (1u << p))) {
            if (slot == FAT32_READ_ENDS)
                slot = p;
            continue;
        }
        if (f->read_end[p].index + 1u >= from && f->read_end[p].index <= index) {
            slot = p;
            break;
        }
        if (lru == FAT32_READ_ENDS || f->read_end[p].used < f->read_end[lru].used)
            lru = p;
    }
    if (slot == FAT32_READ_ENDS)
        slot = lru;
    f->read_end[slot].index = index;
    f->read_end[slot].cluster = cluster;
    f->read_end[slot].used = ++f->read_tick;
    f->read_end_valid = (uint8_t)(f->read_end_valid | (1u << slot));
}

/* Start a run of one cluster, the index-th of the chain, in a free slot, else
 * the one used least recently that is not `keep`. Returns its slot. */
static uint32_t fat32_read_run_start(struct fat32_file *f, uint32_t keep, uint32_t index,
                                     uint32_t cluster)
{
    uint32_t p, slot = FAT32_READ_RUNS;

    for (p = 0; p < FAT32_READ_RUNS; p++) {
        if (p == keep)
            continue;
        if (!(f->read_valid & (1u << p))) {
            slot = p;
            break;
        }
        if (slot == FAT32_READ_RUNS || f->read_run[p].used < f->read_run[slot].used)
            slot = p;
    }
    f->read_run[slot].index = index;
    f->read_run[slot].cluster = cluster;
    f->read_run[slot].len = 1;
    f->read_run[slot].used = ++f->read_tick;
    f->read_valid = (uint8_t)(f->read_valid | (1u << slot));
    return slot;
}

/* The cluster after `cluster`, the k-th of f's chain, into *next: from the
 * run in *slot when it holds both, else from the FAT, and then the run grows
 * when next follows on, or the read's own run restarts at next when it does
 * not (an end of chain starts none). A read takes at most one slot, *fresh,
 * which it moves along a fragmented chain, so it evicts no other reader's
 * place, whatever the chain looks like. 0, or -1 when the FAT could not be
 * read. */
static int fat32_read_run_next(struct fat32_volume *vol, struct fat32_file *f, uint32_t *slot,
                               uint32_t *fresh, uint32_t k, uint32_t cluster, uint32_t *next)
{
    uint32_t last = 0;

    if (*slot < FAT32_READ_RUNS) {
        last = f->read_run[*slot].index + f->read_run[*slot].len - 1u;
        if (k < last) {
            *next = cluster + 1u;
            return 0;
        }
    }
    if (fat32_next_cluster_checked(vol, cluster, next) != 0)
        return -1;
    if (*slot >= FAT32_READ_RUNS || *next < 2u || *next >= FAT32_EOC)
        return 0;
    if (last == k && *next == cluster + 1u) {
        f->read_run[*slot].len++;
    } else if (*fresh < FAT32_READ_RUNS) {
        f->read_run[*fresh].index = k + 1u;
        f->read_run[*fresh].cluster = *next;
        f->read_run[*fresh].len = 1;
        f->read_run[*fresh].used = ++f->read_tick;
        *slot = *fresh;
    } else {
        *slot = *fresh = fat32_read_run_start(f, *slot, k + 1u, *next);
    }
    return 0;
}

static int fat32_file_read_held(struct vfs_node *node, uint32_t offset, uint32_t size,
                                uint8_t *buffer)
{
    struct fat32_file *f = (struct fat32_file *)node->fs_data;
    struct fat32_volume *vol;
    uint32_t cluster;
    uint32_t index, slot;        /* cluster's place in the chain; the read run it is in */
    uint32_t fresh = FAT32_READ_RUNS;   /* the one run slot this read took */
    uint32_t end;                       /* the reader's place it started from */
    uint32_t read_from = 0;             /* the chain index of the read's first cluster */
    uint32_t last_index = 0, last_cluster = 0;   /* the last cluster it read */
    uint32_t bytes_per_cluster;
    uint32_t bytes_read = 0;
    uint32_t cluster_offset;
    uint32_t to_read;
    uint32_t span_bytes;
    uint8_t *cluster_buf;

    if (!f) return 0;
    vol = f->volume;
    if (!vol || size == 0 || offset >= f->file_size)
        return 0;

    /* offset + size can wrap near 4 GiB: compare against what is left. */
    if (size > f->file_size - offset)
        size = f->file_size - offset;

    bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    /* Scratch for the sectors the request spans, not the cluster. */
    {
        uint64_t span = ((uint64_t)(offset & 511u) + size + 511u) / 512u * 512u;
        span_bytes = (span < bytes_per_cluster) ? (uint32_t)span : bytes_per_cluster;
    }
    cluster_buf = (uint8_t *)kmalloc(span_bytes);
    if (!cluster_buf)
        return -1;

    cluster = f->first_cluster;
    /* An entry naming cluster 1 or a cluster past the volume has no chain:
     * read as one, it would read a FAT sector or past the disk. */
    if (cluster == 1u || (cluster > fat32_last_cluster(vol) && cluster < FAT32_EOC)) {
        kfree(cluster_buf);
        return -1;
    }
    {
        uint32_t skip = offset / bytes_per_cluster;
        uint32_t s = 0;

        /* A read starts inside the run that holds its first cluster, or at
         * the end of the nearest run before it, so reading a file in chunks
         * walks each link once, and so do readers anywhere in it. */
        if (f->read_gen != vol->fat_gen || f->read_first != f->first_cluster) {
            f->read_valid = 0;
            f->read_end_valid = 0;
        }
        f->read_gen = vol->fat_gen;
        f->read_first = f->first_cluster;
        slot = fat32_read_run_find(f, skip);
        end = fat32_read_end_find(f, skip);
        if (end < FAT32_READ_ENDS &&
            (slot >= FAT32_READ_RUNS ||
             f->read_end[end].index > f->read_run[slot].index + f->read_run[slot].len - 1u)) {
            /* A reader's place is nearer than every run: walk on from it,
             * learning a run from there. */
            s = f->read_end[end].index;
            cluster = f->read_end[end].cluster;
            f->read_end[end].used = ++f->read_tick;
            slot = fresh = fat32_read_run_start(f, FAT32_READ_RUNS, s, cluster);
        } else if (slot < FAT32_READ_RUNS) {
            uint32_t last = f->read_run[slot].index + f->read_run[slot].len - 1u;

            s = (skip < last) ? skip : last;
            cluster = f->read_run[slot].cluster + (s - f->read_run[slot].index);
            f->read_run[slot].used = ++f->read_tick;
        } else if (cluster >= 2u && cluster < FAT32_EOC) {
            slot = fresh = fat32_read_run_start(f, FAT32_READ_RUNS, 0, cluster);
        } else {
            slot = FAT32_READ_RUNS;     /* no chain to learn runs of */
        }
        read_from = skip;
        /* A FAT that cannot be read is an error, never the end of the
         * file: a read that reached no byte for that reason fails. */
        for (; s < skip && cluster < FAT32_EOC; s++) {
            uint32_t next;

            if (fat32_read_run_next(vol, f, &slot, &fresh, s, cluster, &next) != 0) {
                kfree(cluster_buf);
                return -1;
            }
            cluster = next;
        }
        index = s;
    }
    cluster_offset = offset % bytes_per_cluster;

    while (bytes_read < size && cluster < FAT32_EOC && cluster != FAT32_FREE) {
        uint32_t ci, first, count;

        /* Only the sectors this read needs are fetched: four bytes read one
         * sector, and a bad sector outside the request does not fail it. */
        to_read = bytes_per_cluster - cluster_offset;
        if (to_read > size - bytes_read)
            to_read = size - bytes_read;
        first = cluster_offset / 512u;
        count = (cluster_offset + to_read - 1u) / 512u - first + 1u;

        if (fat32_read_sectors_multi(vol, cluster_to_sector(vol, cluster) + first, count,
                                     cluster_buf) != 0) {
            /* A cluster inside the file that cannot be read is an error,
             * never the end of the file: the bytes before it are returned,
             * and a read that starts at it fails. */
            if (bytes_read == 0) {
                kfree(cluster_buf);
                return -1;
            }
            break;
        }

        for (ci = 0; ci < to_read; ci++)
            buffer[bytes_read + ci] = cluster_buf[cluster_offset - first * 512u + ci];

        bytes_read += to_read;
        cluster_offset = 0;
        last_index = index;
        last_cluster = cluster;
        if (bytes_read < size) {
            uint32_t next;

            if (fat32_read_run_next(vol, f, &slot, &fresh, index, cluster, &next) != 0)
                break;
            cluster = next;
            index++;
        }
    }
    if (bytes_read > 0)
        fat32_read_end_record(f, read_from, last_index, last_cluster);

    kfree(cluster_buf);
    /* size was cut to the recorded length, so a chain that ends (or reaches a
     * free cluster) before any byte arrived is a damaged file, not its end. */
    if (bytes_read == 0 && size != 0)
        return -1;
    return (int)bytes_read;
}

/* A write's current cluster: reached already, or fresh and reached by nothing
 * yet (linked next from the entry, or from the cluster before it). */
#define FRESH_NONE  0
#define FRESH_ENTRY 1
#define FRESH_CHAIN 2

/* The chain from `first` reaches an end marker without coming back and with
 * no free, bad or off-volume link. 0 yes, with *len its clusters, *tail its
 * last and *at its `want`-th (0 when it is shorter); -1 no or a FAT read
 * failed. One walk gives the proof and the place a write starts. */
static int fat32_chain_ends(struct fat32_volume *vol, uint32_t first, uint32_t want, uint32_t *at,
                            uint32_t *len, uint32_t *tail)
{
    struct fat32_chain_walk walk = FAT32_CHAIN_WALK_INIT;
    uint32_t c = first;
    uint32_t n = 0;
    uint32_t next;

    *at = 0;
    for (;;) {
        if (fat32_chain_visit(vol, c, &walk) != 0 || fat32_next_cluster_checked(vol, c, &next) != 0)
            return -1;
        if (n == want)
            *at = c;
        n++;
        if (next >= FAT32_EOC) {
            *len = n;
            *tail = c;
            return 0;
        }
        if (next < 2)
            return -1;
        c = next;
    }
}

/* `f`'s chain is still the one proven clean (see struct fat32_file). */
static int fat32_chain_known(const struct fat32_volume *vol, const struct fat32_file *f)
{
    return f->chain_ok && f->chain_gen == vol->fat_gen && f->chain_first == f->first_cluster;
}

/* Record `f`'s chain as proven clean now: `len` clusters ending at `tail`,
 * with `cluster` its index-th. */
static void fat32_chain_mark(struct fat32_volume *vol, struct fat32_file *f, uint32_t index,
                             uint32_t cluster, uint32_t len, uint32_t tail)
{
    f->chain_ok = 1;
    f->chain_first = f->first_cluster;
    f->chain_gen = vol->fat_gen;
    f->cur_index = index;
    f->cur_cluster = cluster;
    f->chain_len = len;
    f->chain_tail = tail;
}

/* The length and tail of `f`'s proven chain, without walking it: the proof
 * holds, and its tail still ends the chain (nothing was hung on it since,
 * through another handle). 0 with *len and *tail set; -1 to walk instead. */
static int fat32_chain_extent(struct fat32_volume *vol, const struct fat32_file *f, uint32_t *len,
                              uint32_t *tail)
{
    uint32_t next;

    if (!fat32_chain_known(vol, f) || f->chain_len == 0 ||
        fat32_next_cluster_checked(vol, f->chain_tail, &next) != 0 || next < FAT32_EOC)
        return -1;
    *len = f->chain_len;
    *tail = f->chain_tail;
    return 0;
}

/* Step a write from `*cluster`, the `*index`-th of a chain proven clean, to
 * the next. Where the chain ends, the next cluster is allocated but not
 * linked: `*fresh` asks the write to fill it and then link it after `*prev`.
 * Only an end marker ends a chain, and only past the recorded size: a chain
 * that ends where the size says it goes on is short, and a fresh cluster there
 * would hide the bytes the size records. 1 to go on, 0 to stop. */
static int fat32_next_cluster_or_fresh(struct fat32_volume *vol, const struct fat32_file *f,
                                       uint32_t *index, uint32_t *cluster, uint32_t *prev, int *fresh)
{
    uint64_t bpc = vol->bpb.sectors_per_cluster * 512u;
    uint32_t next;

    if (fat32_next_cluster_checked(vol, *cluster, &next) != 0)
        return 0;
    if (next >= FAT32_EOC) {
        if ((uint64_t)(*index + 1u) * bpc < f->file_size)
            return 0;
        next = fat32_alloc_cluster(vol);
        if (next == 0)
            return 0;
        *prev = *cluster;
        *fresh = FRESH_CHAIN;
    } else if (next < 2) {
        return 0;
    }
    (*index)++;
    *cluster = next;
    return 1;
}

static int fat32_file_write_vfs(struct vfs_node *node, uint32_t offset,
                                uint32_t size, const uint8_t *buffer)
{
    struct fat32_file *f = (struct fat32_file *)node->fs_data;
    struct fat32_volume *vol;
    uint32_t bytes_per_cluster;
    uint32_t cluster;
    uint32_t bytes_written = 0;
    uint32_t cluster_offset;
    uint8_t *cluster_buf;
    int size_lost = 0;
    int entry_touched = 0;   /* the directory entry may have changed: the listing is stale */
    /* The current cluster is fresh and reached by nothing yet: the loop writes
     * it whole, data and zeros, then links it from the entry or from `prev`. */
    int fresh = FRESH_NONE;
    uint32_t prev = 0;
    uint32_t unlinked = 0;   /* a first cluster the entry could not be pointed at */
    uint32_t span_bytes;     /* scratch for the sectors one cluster's share spans */
    uint32_t index = 0;      /* the current cluster's place in the chain */

    if (!f || !buffer || size == 0 || !f->volume || f->volume->read_only)
        return -1;

    /* FAT32 4 GiB file size guard -- directory entry file_size is 32-bit */
    if ((uint64_t)offset + (uint64_t)size > 0xFFFFFFFF) {
        klog(LOG_WARN, "fat32", "4 GiB file size limit: %s", node->name);
        return -1;
    }

    vol = f->volume;
    if (!vol)
        return -1;

    bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    /* The sectors one cluster's share of this write can span, not the
     * cluster: a 4-byte append needs one sector of scratch. */
    {
        uint64_t span = ((uint64_t)(offset & 511u) + size + 511u) / 512u * 512u;
        span_bytes = (span < bytes_per_cluster) ? (uint32_t)span : bytes_per_cluster;
    }
    cluster_buf = (uint8_t *)kmalloc(span_bytes);
    if (!cluster_buf)
        return -1;

    if (fat32_lock_mutate(vol) != 0) {
        kfree(cluster_buf);
        return -1;
    }

    /* As a directory whose name is owed takes no new entry, a file takes no
     * data: it would be acknowledged under a name the device may not have. */
    if (fat32_name_owed(vol, f)) {
        fat32_unlock(vol);
        kfree(cluster_buf);
        klog(LOG_WARN, "fat32", "the entry of %s is not on the disk; write refused", (uint64_t)(uintptr_t)node->name);
        return -1;
    }

    /* A write past the end first gives the file the bytes in between as zeros
     * (fat32_grow_zero), so the write lands inside the chain or just after its
     * end, never across a hole. */
    if (offset > f->file_size && fat32_grow_zero(vol, f, node, offset) != 0) {
        fat32_unlock(vol);
        kfree(cluster_buf);
        return -1;
    }
    cluster = f->first_cluster;
    if (cluster == 1u || ((cluster == 0 || cluster >= FAT32_EOC) && f->file_size != 0)) {
        /* Only an empty file names no chain: an entry with a size and no
         * chain (or cluster 1) has its data somewhere, and a fresh chain
         * would hide it under the old size (fsck refuses it too). */
        fat32_unlock(vol);
        kfree(cluster_buf);
        return -1;
    }
    if (cluster < 2 || cluster >= FAT32_EOC) {
        /* An empty file with no chain, written at 0: the first cluster is
         * filled by the write, then linked from the entry. */
        cluster = fat32_alloc_cluster(vol);
        if (cluster == 0) {
            fat32_unlock(vol);
            kfree(cluster_buf);
            return -1;
        }
        entry_touched = 1;
        fresh = FRESH_ENTRY;
    } else if (cluster > fat32_last_cluster(vol)) {
        /* A bad or reserved marker or a cluster past the volume: writing to
         * it would land outside the data area. */
        fat32_unlock(vol);
        kfree(cluster_buf);
        return -1;
    } else {
        uint32_t skip = offset / bytes_per_cluster;
        uint32_t s = 0;

        /* A chain is walked only once proven clean: a cycle would otherwise
         * put a later offset on an earlier cluster, and the write would
         * overwrite the file's own bytes. The proof holds until a FAT change
         * that could break it (fat_gen), so a file written again and again is
         * checked once, and the cursor spares re-walking it from the start. */
        if (!fat32_chain_known(vol, f)) {
            uint32_t at, len, tail;

            if (fat32_chain_ends(vol, cluster, skip, &at, &len, &tail) != 0) {
                fat32_unlock(vol);
                kfree(cluster_buf);
                klog(LOG_WARN, "fat32", "write: the chain of %s does not end cleanly; write refused",
                     (uint64_t)(uintptr_t)node->name);
                return -1;
            }
            /* The proving walk passed the write's cluster: start there. */
            if (at)
                fat32_chain_mark(vol, f, skip, at, len, tail);
            else
                fat32_chain_mark(vol, f, len - 1u, tail, len, tail);
        }
        if (f->cur_index <= skip) {
            s = index = f->cur_index;
            cluster = f->cur_cluster;
        }
        for (; s < skip; s++) {
            /* A fresh cluster only for the write's own first cluster: before
             * it, the chain covers the offset (fat32_grow_zero saw to that). */
            if (!fat32_next_cluster_or_fresh(vol, f, &index, &cluster, &prev, &fresh) ||
                (fresh != FRESH_NONE && s + 1u != skip)) {
                if (fresh != FRESH_NONE)
                    fat32_free_chain(vol, cluster);
                fat32_unlock(vol);
                kfree(cluster_buf);
                return -1;
            }
        }
        /* Nothing changed the FAT yet: the cursor moves to the last cluster
         * the chain holds, for the next write to start from. */
        if (fresh == FRESH_CHAIN) {
            f->cur_index = index - 1u;
            f->cur_cluster = prev;
        } else {
            f->cur_index = index;
            f->cur_cluster = cluster;
        }
    }
    cluster_offset = offset % bytes_per_cluster;

    while (bytes_written < size) {
        uint32_t to_write;
        uint32_t ci, first, count, span_off;

        to_write = bytes_per_cluster - cluster_offset;
        if (to_write > size - bytes_written)
            to_write = size - bytes_written;

        if (fresh != FRESH_NONE) {
            /* Data and zeros in one transfer before anything reaches the
             * cluster, so it is never zeroed and then written again. The
             * scratch grows to a cluster here, rather than a second buffer
             * being taken beside it. */
            if (span_bytes < bytes_per_cluster && to_write < bytes_per_cluster) {
                /* The small scratch goes first, so the two are never live
                 * together; no cluster buffer fails the write here. */
                kfree(cluster_buf);
                span_bytes = bytes_per_cluster;
                cluster_buf = (uint8_t *)kmalloc(bytes_per_cluster);
                if (!cluster_buf) {
                    fat32_free_chain(vol, cluster);
                    break;
                }
            }
            if (fat32_fill_fresh_cluster(vol, cluster, cluster_offset, buffer + bytes_written,
                                         to_write, cluster_buf, span_bytes) != 0) {
                fat32_free_chain(vol, cluster);
                break;
            }
            if (fresh == FRESH_ENTRY) {
                uint32_t end = offset + bytes_written + to_write;

                /* The entry takes the cluster and the size in one sector write.
                 * A failed WRITE of it is NOT followed by a free: it can fail
                 * after the entry's sector landed, and freeing a cluster the
                 * disk references would hand it to a second file. Left
                 * allocated, it is at worst a lost cluster, which fsck keeps; a
                 * failure before any write frees it. */
                int lrc = (scache_flush(vol) == 0)
                        ? fat32_link_first_cluster(vol, f, cluster, end > f->file_size ? end : 0) : -1;

                /* The allocation reaches the disk before the entry names the
                 * cluster: otherwise a crash leaves a live entry pointing at a
                 * cluster the FAT on disk still calls free. */
                if (lrc != 0) {
                    if (lrc == FAT32_LINK_UNSURE)
                        unlinked = cluster;
                    else
                        fat32_free_chain(vol, cluster);   /* the entry was not written */
                    break;
                }
                f->first_cluster = cluster;
                node->inode = cluster;
                fat32_chain_mark(vol, f, 0, cluster, 1u, cluster);
                if (end > f->file_size) {
                    f->file_size = end;
                    node->size = end;
                }
            } else if (fat32_link_fresh(vol, prev, cluster) != 0) {
                break;
            } else if (fat32_chain_known(vol, f) && f->chain_tail == prev) {
                f->chain_len = index + 1u;      /* the proven chain grew by its new tail */
                f->chain_tail = cluster;
            }
            fresh = FRESH_NONE;
            bytes_written += to_write;
            cluster_offset = 0;
            if (bytes_written < size && !fat32_next_cluster_or_fresh(vol, f, &index, &cluster, &prev, &fresh))
                break;
            continue;
        }

        /* Only the sectors the write touches move: a 4-byte append transfers
         * one sector, not the cluster. Of those, only a boundary sector the
         * write covers in part is read, to keep its other bytes. */
        first = cluster_offset / 512u;
        count = (cluster_offset + to_write - 1u) / 512u - first + 1u;
        span_off = first * 512u;
        {
            uint32_t sec0 = cluster_to_sector(vol, cluster) + first;
            int head = (cluster_offset & 511u) != 0;
            int tail = ((cluster_offset + to_write) & 511u) != 0;

            if (head && tail && count <= 2u) {
                /* Both ends partial and nothing between: one read of both. */
                if (fat32_read_sectors_multi(vol, sec0, count, cluster_buf) != 0)
                    break;
            } else {
                if (head && fat32_read_sectors_multi(vol, sec0, 1, cluster_buf) != 0)
                    break;
                if (tail && fat32_read_sectors_multi(vol, sec0 + count - 1u, 1,
                                                     cluster_buf + (count - 1u) * 512u) != 0)
                    break;
            }
        }

        for (ci = 0; ci < to_write; ci++)
            cluster_buf[cluster_offset - span_off + ci] = buffer[bytes_written + ci];

        if (fat32_write_sectors_multi(vol, cluster_to_sector(vol, cluster) + first, count,
                                      cluster_buf) != 0)
            break;

        bytes_written += to_write;
        cluster_offset = 0;

        if (bytes_written < size && !fat32_next_cluster_or_fresh(vol, f, &index, &cluster, &prev, &fresh))
            break;
    }

    /* The cursor follows the write to the last cluster it reached, so the next
     * append starts there, not where this write began. */
    if (fresh == FRESH_NONE && fat32_chain_known(vol, f)) {
        f->cur_index = index;
        f->cur_cluster = cluster;
    }

    {
        uint32_t end_pos = offset + bytes_written;
        /* Only bytes that landed move the end: a write past the end that
         * stored nothing leaves the size as it was. */
        if (bytes_written != 0 && end_pos > f->file_size) {
            entry_touched = 1;
            /* A larger size is published only once every link the FAT cache
             * holds is on disk: those of this write, and those an earlier
             * write left dirty when its own flush failed. With nothing dirty
             * the flush is a walk of the cache slots and no I/O. */
            if (scache_flush(vol) == 0 && fat32_update_dir_size(vol, f, end_pos) == 0) {
                f->file_size = end_pos;
                node->size = end_pos;
            } else {
                /* The entry still records the old size, so only the bytes
                 * below it are part of the file after a reboot. Report those
                 * and keep the in-memory size equal to the disk's. */
                size_lost = 1;
                bytes_written = (f->file_size > offset) ? f->file_size - offset : 0u;
            }
        }
    }

    /* An overwrite inside the file changes no entry, and a changed entry is
     * stale only in the listing of the directory that holds it. */
    if (entry_touched && vol->dir_cached_cluster == f->dir_cluster)
        fat32_dir_listing_drop(vol);
    fat32_unlock(vol);

    kfree(cluster_buf);
    if (unlinked)
        klog(LOG_WARN, "fat32", "could not link the first cluster of %s (cluster %u left for fsck); write refused",
             (uint64_t)(uintptr_t)node->name, (uint64_t)unlinked);
    if (size_lost)
        klog(LOG_WARN, "fat32", "size update failed for %s; write cut to the recorded size",
             (uint64_t)(uintptr_t)node->name);
    /* A write that stored none of its bytes failed: 0 would read as a
     * success that wrote nothing, and an appender would be told its data
     * landed. A partial write reports what is part of the file. */
    if (size != 0 && bytes_written == 0)
        return -1;
    return (int)bytes_written;
}

/* ---- Directory operations ---- */

/* The index-th entry of a directory into `out`, from the volume's directory
 * listing, brought to that entry and read under the volume lock: a rebuild
 * paused across a replace, delete or rename cannot republish the entry it
 * changed. */
static int fat32_readdir_into(struct vfs_node *node, uint32_t index, struct vfs_dirent *out)
{
    struct fat32_file *f = (struct fat32_file *)node->fs_data;
    struct fat32_volume *vol = f ? f->volume : (struct fat32_volume *)0;
    struct fat32_file *slot = (struct fat32_file *)0;
    uint8_t sfn[11];
    uint32_t dir_cluster;
    int rc;

    if (!vol)
        return VFS_DIR_ERROR;

    dir_cluster = dir_cluster_from_node(node);
    if (!dir_cluster)
        return VFS_DIR_ERROR;

    if (fat32_lock(vol) != 0)
        return VFS_DIR_ERROR;
    rc = fat32_dir_listing_at(vol, dir_cluster, index, &slot);
    if (rc != 0) {
        fat32_unlock(vol);
        return rc < 0 ? VFS_DIR_ERROR : VFS_DIR_END;
    }

    fat32_strcpy(out->name, slot->node.name, VFS_MAX_NAME);
    __builtin_memcpy(sfn, slot->sfn, sizeof(sfn));
    out->inode = slot->node.inode;
    out->type = slot->node.type;
    /* What fat32_vfs_stat reports, from the directory record just read: a
     * listing takes no open-file slot for each child. */
    __builtin_memset(&out->st, 0, sizeof(out->st));
    out->st.size = (uint64_t)slot->file_size;
    out->st.type = out->type;
    out->has_stat = 1;
    fat32_unlock(vol);
    /* The alias, spelled as stored, for an entry the name of which is not its
     * own 8.3 name: a name read from the short entry alone is that entry
     * rendered for a listing, and has no alias of its own, as on FastFAT.
     * Rendered from the copy, after the lock: it reads nothing the volume owns. */
    {
        char listed[FAT32_SFN_STR];

        fat32_short_name_to_str(sfn, listed);
        if (strcmp(listed, out->name) != 0)
            fat32_short_name_stored(sfn, out->short_name);
    }
    return VFS_DIR_ENTRY;
}

/* The node for the file `src` describes in directory `dir_cluster`: the one
 * already handed out for it (same directory, place and on-disk short name), else a
 * free slot. A node nobody holds open is refreshed from the listing; an open
 * one keeps what its own writes made of it. Never the slot of `dir`, the
 * directory the caller is reading. NULL when every slot is open. */
_Static_assert(FAT32_MAX_OPEN_FILES <= 64, "the held-directory mask is one 64-bit word");

/* The slots that are the directory of a node a handle holds, one bit each: a
 * held node can still be deleted on close through its directory, so that
 * slot keeps its directory. Volume lock held. */
static uint64_t fat32_held_parents(const struct fat32_volume *vol)
{
    const struct fat32_file *base = &vol->open_files[0];
    uint64_t mask = 0;
    uint32_t k;

    for (k = 0; k < FAT32_MAX_OPEN_FILES; k++) {
        const struct fat32_file *c = &vol->open_files[k];
        const struct fat32_file *p;

        if (!c->in_use || c->node.ref_count == 0 || !c->node.parent)
            continue;
        p = (const struct fat32_file *)c->node.parent->fs_data;
        if (p >= base && p < base + FAT32_MAX_OPEN_FILES && &p->node == c->node.parent)
            mask |= 1ULL << (uint32_t)(p - base);
    }
    return mask;
}

/* Volume lock held: the slot is chosen and filled in the same hold as the
 * lookup that found `src`, so two lookups never fill one slot with two files. */
static struct vfs_node *fat32_open_node_locked(struct fat32_volume *vol, uint32_t dir_cluster,
                                               const struct fat32_file *src,
                                               const struct vfs_node *dir)
{
    struct fat32_file *slot = (struct fat32_file *)0;
    struct fat32_file *o;
    uint32_t i;

    for (i = 0; i < FAT32_MAX_OPEN_FILES; i++) {
        o = &vol->open_files[i];
        if (o->in_use && o->dir_cluster == dir_cluster && o->dirent_cluster == src->dirent_cluster &&
            o->dirent_offset == src->dirent_offset && __builtin_memcmp(o->sfn, src->sfn, 11) == 0) {
            slot = o;
            break;
        }
    }
    if (!slot) {
        uint64_t held_dirs = fat32_held_parents(vol);

        for (i = 0; i < FAT32_MAX_OPEN_FILES; i++) {
            o = &vol->open_files[i];
            if (&o->node == dir || (o->in_use && o->node.ref_count != 0) || (held_dirs & (1ULL << i)))
                continue;
            if (!o->in_use) {
                slot = o;
                break;
            }
            if (!slot || o->last_use < slot->last_use)
                slot = o;
        }
        if (!slot)
            return (struct vfs_node *)0;
        __builtin_memset(slot, 0, sizeof(*slot));
        slot->in_use = 1;
        slot->dir_cluster = dir_cluster;
        __builtin_memcpy(slot->sfn, src->sfn, sizeof(slot->sfn));
        slot->dirent_cluster = src->dirent_cluster;
        slot->dirent_offset = src->dirent_offset;
    }
    if (slot->node.ref_count == 0) {
        fat32_strcpy(slot->node.name, src->node.name, VFS_MAX_NAME);
        slot->node.type = src->node.type;
        slot->node.inode = src->node.inode;
        slot->node.size = src->node.size;
        slot->first_cluster = src->first_cluster;
        slot->file_size = src->file_size;
        /* The directory it was found in, for delete-on-close; a held node
         * keeps that directory's slot (fat32_is_held_parent). */
        slot->node.parent = (struct vfs_node *)dir;
    }
    slot->node.ops = (slot->node.type & VFS_DIRECTORY) ? &fat32_dir_ops : &fat32_file_ops;
    slot->node.fs_data = slot;
    slot->volume = vol;
    slot->last_use = ++vol->open_tick;
    return &slot->node;
}

static struct vfs_node *fat32_finddir(struct vfs_node *node, const char *name)
{
    struct fat32_file *f = (struct fat32_file *)node->fs_data;
    struct fat32_volume *vol = f ? f->volume : (struct fat32_volume *)0;
    struct vfs_node *found = (struct vfs_node *)0;
    struct fat32_file *slot;
    uint32_t dir_cluster;

    if (!vol)
        return (struct vfs_node *)0;

    dir_cluster = dir_cluster_from_node(node);
    if (!dir_cluster)
        return (struct vfs_node *)0;

    /* The listing is read, searched and the node opened in one hold of the
     * volume lock: nothing changes the directory between the match and the
     * node it fills. */
    if (fat32_lock(vol) != 0)
        return (struct vfs_node *)0;
    slot = fat32_dir_listing_find(vol, dir_cluster, name);
    if (slot && !fat32_entry_misplaced(vol, dir_cluster, slot->first_cluster))
        found = fat32_open_node_locked(vol, dir_cluster, slot, node);
    fat32_unlock(vol);
    return found;
}

/* Whether the listing of `dir_cluster` has `name`, by its long or its 8.3
 * spelling: 0 when it does, 1 when it ends without it, -1 when it could not
 * be read. Under the volume lock. */
static int fat32_listing_has(struct fat32_volume *vol, uint32_t dir_cluster, const char *name)
{
    struct fat32_file *slot = (struct fat32_file *)0;
    char shown[FAT32_SFN_STR];
    uint32_t i;
    int rc;

    for (i = 0; (rc = fat32_dir_listing_at(vol, dir_cluster, i, &slot)) == 0; i++) {
        fat32_short_name_to_str(slot->sfn, shown);
        if (fat32_strcasecmp(slot->node.name, name) || fat32_strcasecmp(shown, name))
            break;
    }
    return rc;
}

/* VFS_NAME_* for `name` in `node`: every window of the listing is read under
 * one hold of the volume lock, so a name deleted meanwhile cannot move another
 * past the walk. A caller acts on a name being absent, and one sector read
 * wrong can end a listing early and stay cached: so ABSENT is what two
 * listings say, the second read from the device. */
static int fat32_name_state(struct vfs_node *node, const char *name)
{
    struct fat32_volume *vol = vol_from_node(node);
    uint32_t dir_cluster = vol ? dir_cluster_from_node(node) : 0;
    int rc;

    if (!dir_cluster || fat32_lock(vol) != 0)
        return VFS_NAME_UNKNOWN;
    rc = fat32_listing_has(vol, dir_cluster, name);
    if (rc > 0) {
        fat32_dir_names_changed(vol, dir_cluster);
        scache_forget_clean(vol);
        rc = fat32_listing_has(vol, dir_cluster, name);
    }
    fat32_unlock(vol);
    return rc == 0 ? VFS_NAME_PRESENT : rc > 0 ? VFS_NAME_ABSENT : VFS_NAME_UNKNOWN;
}

/* ---- VFS wrapper functions ---- */

static int fat32_vfs_create(struct vfs_node *parent, const char *name,
                            uint8_t type)
{
    struct fat32_volume *vol = vol_from_node(parent);
    uint32_t dir_cluster = dir_cluster_from_node(parent);
    int rc;

    if (!vol || !dir_cluster) return -1;
    if (vol->read_only) return -VFS_OPEN_EROFS;

    if (fat32_lock_mutate(vol) != 0)
        return -1;
    if (type & VFS_DIRECTORY)
        rc = fat32_create_dir_vol(vol, dir_cluster, name);
    else
        rc = fat32_create_file_vol(vol, dir_cluster, name);
    if (rc == 0) {
        /* The parent's listing and index no longer match it; a listing or
         * index of any other directory still matches the disk, so a copy
         * that lists one directory while creating in another keeps its
         * place. */
        fat32_dir_names_changed(vol, dir_cluster);
        /* Flush scache so the new dirent reaches disk before any
         * subsequent fat32_read_sectors_multi (which bypasses scache
         * via direct blkdev_read). Without this, vfs_open's
         * VFS_O_CREATE re-walk reads stale on-disk sectors and misses
         * the freshly-created file. */
        scache_flush(vol);
    }
    fat32_unlock(vol);
    return rc;
}

static int fat32_vfs_unlink(struct vfs_node *parent, const char *name)
{
    struct fat32_volume *vol = vol_from_node(parent);
    uint32_t dir_cluster = dir_cluster_from_node(parent);
    int rc;

    if (!vol || !dir_cluster) return -1;
    if (vol->read_only) return -1;
    if (fat32_lock_mutate(vol) != 0)
        return -1;
    /* The removal keeps the cached listing current (fat32_dir_remove_entries). */
    rc = fat32_delete_file_vol(vol, dir_cluster, name);
    if (rc == 0)
        scache_flush(vol);
    fat32_unlock(vol);
    return rc;
}

static int fat32_vfs_rename(struct vfs_node *parent,
                            const char *old_name, const char *new_name,
                            uint32_t flags)
{
    struct fat32_volume *vol = vol_from_node(parent);
    uint32_t dir_cluster = dir_cluster_from_node(parent);
    int rc;

    if (!vol || !dir_cluster) return -1;
    if (vol->read_only) return -1;
    if (fat32_lock_mutate(vol) != 0)
        return -1;
    rc = fat32_rename_vol(vol, dir_cluster, old_name, new_name, flags);
    if (rc == 0)
        fat32_dir_names_changed(vol, dir_cluster);
    fat32_unlock(vol);
    return rc;
}

/* The size is a snapshot under the volume lock, so a stat never reads a
 * size a writer is half way through changing. */
static int fat32_vfs_stat(struct vfs_node *node, struct vfs_stat *st)
{
    struct fat32_volume *vol;
    struct fat32_file *f;
    uint64_t size;

    if (!node || !st)
        return -1;
    vol = vol_from_node(node);
    if (vol && fat32_lock(vol) != 0)
        return -1;
    f = (struct fat32_file *)node->fs_data;
    size = f ? (uint64_t)f->file_size : 0;
    if (vol)
        fat32_unlock(vol);
    st->size   = size;
    st->type   = node->type;
    st->ctime  = 0;
    st->mtime  = 0;
    st->atime  = 0;
    st->blocks = 0;
    return 0;
}

/* Zero bytes [from, to) of `cluster` (to <= the cluster's size): a boundary
 * sector the range covers in part is read so its other bytes stay, and whole
 * sectors go out several at a time. 0 on success. */
static int fat32_zero_span(struct fat32_volume *vol, uint32_t cluster, uint32_t from, uint32_t to)
{
    uint32_t sec = cluster_to_sector(vol, cluster);
    uint32_t full_lo = (from + 511u) / 512u;   /* whole sectors [full_lo, full_hi) */
    uint32_t full_hi = to / 512u;
    uint8_t one[512];
    uint8_t *zeros;
    uint32_t batch, k;

    if (from >= to)
        return 0;
    if (full_lo > full_hi) {                   /* inside one sector */
        if (fat32_read_sectors_multi(vol, sec + from / 512u, 1, one) != 0)
            return -1;
        for (k = from & 511u; k < ((to - 1u) & 511u) + 1u; k++)
            one[k] = 0;
        return fat32_write_sectors_multi(vol, sec + from / 512u, 1, one);
    }
    if ((from & 511u) != 0) {
        if (fat32_read_sectors_multi(vol, sec + from / 512u, 1, one) != 0)
            return -1;
        for (k = from & 511u; k < 512u; k++)
            one[k] = 0;
        if (fat32_write_sectors_multi(vol, sec + from / 512u, 1, one) != 0)
            return -1;
    }
    if ((to & 511u) != 0) {
        if (fat32_read_sectors_multi(vol, sec + full_hi, 1, one) != 0)
            return -1;
        for (k = 0; k < (to & 511u); k++)
            one[k] = 0;
        if (fat32_write_sectors_multi(vol, sec + full_hi, 1, one) != 0)
            return -1;
    }
    if (full_lo == full_hi)
        return 0;
    zeros = (uint8_t *)kmalloc(4096u);
    batch = zeros ? 8u : 1u;
    if (!zeros)
        zeros = one;
    for (k = 0; k < batch * 512u; k++)
        zeros[k] = 0;
    for (k = full_lo; k < full_hi; k += batch) {
        uint32_t n = (full_hi - k < batch) ? full_hi - k : batch;

        if (fat32_write_sectors_multi(vol, sec + k, n, zeros) != 0)
            break;
    }
    if (zeros != one)
        kfree(zeros);
    return k < full_hi ? -1 : 0;
}

/* Give `f` the clusters `new_size` (larger than its size) needs, holding zeros
 * from the old size up: the bytes of clusters the chain already has are zeroed
 * where the new size exposes them (only those: a small growth writes a sector,
 * not the rest of the cluster), and missing clusters are allocated, zeroed and
 * chained apart from the file, then hung on its end in one link. A chain longer
 * than the size (a growth whose size never reached the entry) is reused, so a
 * retry after a failed update succeeds. Every link is on disk before this
 * returns 0, so the caller may then record the size. On failure the chain and
 * size are as they were, or the chain only holds more zeroed clusters past the
 * size. Called with vol->lock held. */
static int fat32_grow_zero(struct fat32_volume *vol, struct fat32_file *f, struct vfs_node *node,
                           uint32_t new_size)
{
    uint32_t bpc = vol->bpb.sectors_per_cluster * 512u;
    uint32_t lastc = fat32_last_cluster(vol);
    uint32_t size = f->file_size;
    uint32_t want = (uint32_t)(((uint64_t)new_size + bpc - 1u) / bpc);
    uint32_t s0 = size / bpc;   /* the first cluster the growth exposes bytes of */
    uint32_t len = 0;           /* clusters the chain holds */
    uint32_t tail = 0;          /* its last, 0 = it has none */
    uint32_t c = f->first_cluster;
    uint32_t head = 0, prev = 0;
    uint32_t i;

    if (c >= 2 && c <= lastc) {
        uint32_t at_s0 = 0;

        /* The whole chain, to its end marker: grown past a broken or looping
         * chain, the new bytes would land on whatever the FAT names next. A
         * chain proven since needs no walk, only its tail checked; its
         * cluster s0 is then reached from the cursor. */
        if (fat32_chain_extent(vol, f, &len, &tail) == 0) {
            if (s0 < len) {
                uint32_t k = 0;

                c = f->first_cluster;
                if (f->cur_index <= s0) {
                    k = f->cur_index;
                    c = f->cur_cluster;
                }
                for (; k < s0; k++)
                    if (fat32_next_cluster_checked(vol, c, &c) != 0 || c < 2 || c >= FAT32_EOC)
                        return -1;
                at_s0 = c;
            }
        } else if (fat32_chain_ends(vol, c, s0, &at_s0, &len, &tail) != 0) {
            return -1;
        }
        if ((uint64_t)len * bpc < size)
            return -1;          /* shorter than its size */
        fat32_chain_mark(vol, f, len - 1u, tail, len, tail);
        c = at_s0;
        for (i = s0; i < len && i < want; i++) {
            uint32_t from = (i == s0) ? size - s0 * bpc : 0u;
            uint32_t to = (i + 1u == want) ? new_size - i * bpc : bpc;

            if (fat32_zero_span(vol, c, from, to) != 0)
                return -1;
            if (i + 1u < len && i + 1u < want && fat32_next_cluster_checked(vol, c, &c) != 0)
                return -1;
        }
    } else if (c != 0 && c < FAT32_EOC) {
        return -1;              /* cluster 1 or off the volume */
    } else if (size != 0) {
        return -1;              /* a size with no chain */
    }

    for (i = len; i < want; i++) {
        uint32_t n = fat32_alloc_cluster(vol);

        if (n == 0 || fat32_zero_cluster(vol, n) != 0 ||
            (prev && fat32_set_fat_link(vol, prev, n) != 0)) {
            if (n != 0 && (prev == 0 || fat32_get_fat_entry(vol, prev) != n))
                fat32_free_chain(vol, n);
            if (head)
                fat32_free_chain(vol, head);
            return -1;
        }
        if (!head)
            head = n;
        prev = n;
    }
    /* Reusing the chain past the size: a link an earlier attempt left in the
     * cache (its flush failed) reaches the disk before the caller records
     * the size, or the growth fails again. */
    if (!head)
        return scache_flush(vol) == 0 ? 0 : -1;
    /* The zeros and the new chain reach the device before any link names
     * them, and the link before the caller records the size: a size that
     * reached the disk ahead of its link would outrun the chain. */
    if (scache_flush(vol) != 0) {
        fat32_free_chain(vol, head);
        return -1;
    }
    if (tail) {
        if (fat32_link_fresh(vol, tail, head) != 0)
            return -1;
    } else {
        int lrc = fat32_link_first_cluster(vol, f, head, 0);

        if (lrc != 0) {
            if (lrc != FAT32_LINK_UNSURE)
                fat32_free_chain(vol, head);
            return -1;
        }
        f->first_cluster = head;
        node->inode = head;
    }
    if (scache_flush(vol) != 0)
        return -1;
    fat32_chain_mark(vol, f, want - 1u, prev, want, prev);
    return 0;
}

static int fat32_vfs_truncate(struct vfs_node *node, uint64_t new_size)
{
    struct fat32_file *f = (struct fat32_file *)node->fs_data;
    struct fat32_volume *vol = f ? f->volume : (struct fat32_volume *)0;
    int rc;

    if (!vol || vol->read_only) return -1;
    if (node->type & VFS_DIRECTORY)
        return -1;

    /* FAT32 4 GiB file size guard */
    if (new_size > 0xFFFFFFFF) {
        klog(LOG_WARN, "fat32", "4 GiB file size limit: %s", node->name);
        return -1;
    }

    if (node->name[0]) {
        if (fat32_lock_mutate(vol) != 0)
            return -1;
        /* A larger size is zeros the file holds on disk, as on Windows and
         * Linux: an entry whose size outruns its chain is corrupt. */
        rc = fat32_name_owed(vol, f) ? -1       /* before any cluster is taken for it */
           : (new_size > f->file_size) ? fat32_grow_zero(vol, f, node, (uint32_t)new_size) : 0;
        if (rc == 0)
            rc = fat32_truncate_file(vol, f, (uint32_t)new_size);
        if (rc == 0) {
            /* Refresh cached state: post-truncate writes consult
             * f->file_size + f->first_cluster directly. Without this
             * a truncate-on-open + short write would skip the dirent
             * update because end_pos <= stale f->file_size. */
            f->file_size = (uint32_t)new_size;
            if (new_size == 0)
                f->first_cluster = 0;
            node->size = new_size;
            scache_flush(vol);
        }
        fat32_unlock(vol);
        return rc;
    }

    return -1;
}

/* A native overwrite or supersede: the hidden and system check and the
 * replacement are one step on the file's own entry under the volume lock, so
 * no attribute change lands between them and a failure changes nothing. */
static int fat32_vfs_replace(struct vfs_node *node, uint32_t attributes)
{
    struct fat32_file *f = (struct fat32_file *)node->fs_data;
    struct fat32_volume *vol = f ? f->volume : (struct fat32_volume *)0;
    uint32_t old_chain = 0;
    int rc;

    if (!vol || vol->read_only || (node->type & VFS_DIRECTORY) || !node->name[0])
        return -1;
    /* A volume whose clean marker is staged takes no replace: the marker
     * would vouch for a chain the replace has not yet settled. */
    if (fat32_lock_mutate(vol) != 0)
        return -1;
    rc = fat32_replace_entry(vol, f, attributes, 0, &old_chain);
    if (rc == 0)
        node->size = 0;
    if (rc == 0 && old_chain >= 2)
        vol->reclaims_pending++;   /* an unmount until the free settles leaves no clean marker */
    fat32_unlock(vol);
    if (rc != 0 || old_chain < 2)
        return rc;
    /* The old chain is unreachable from the entry now; it becomes free space
     * only after the device has made the entry durable, so no order of cache
     * write-back can leave the old entry naming freed clusters. A failed sync
     * keeps the chain allocated (lost space for repair), never a reused one. */
    if (fat32_device_sync(vol) != 0) {
        /* A relock refused (a panic began) leaves reclaims_pending raised: no
         * clean marker, the safe side. */
        if (fat32_lock(vol) == 0) {
            fat32_ask_repair(vol);
            vol->reclaims_pending--;
            fat32_unlock(vol);
        }
        klog(LOG_WARN, "fat32", "replace: device sync failed, chain at cluster %u kept for repair",
             (uint64_t)old_chain);
        return 0;
    }
    if (fat32_lock(vol) != 0)
        return 0;   /* the chain stays allocated: lost space for repair, never reused */
    fat32_free_chain(vol, old_chain);
    (void)scache_flush(vol);
    if (scache_fat_owed(vol)) {     /* a directory sector owed is another change's */
        fat32_ask_repair(vol);
        klog(LOG_WARN, "fat32", "replace: freeing the chain at cluster %u did not reach the device",
             (uint64_t)old_chain);
    }
    vol->reclaims_pending--;
    fat32_unlock(vol);
    return 0;
}

static int fat32_vfs_mkdir(struct vfs_node *parent, const char *name)
{
    struct fat32_volume *vol = vol_from_node(parent);
    uint32_t dir_cluster = dir_cluster_from_node(parent);
    int rc;

    if (!vol || !dir_cluster) return -1;
    if (vol->read_only) return -1;
    if (fat32_lock_mutate(vol) != 0)
        return -1;
    rc = fat32_create_dir_vol(vol, dir_cluster, name);
    fat32_unlock(vol);
    return rc;
}

static int fat32_vfs_rmdir(struct vfs_node *parent, const char *name)
{
    struct fat32_volume *vol = vol_from_node(parent);
    uint32_t dir_cluster = dir_cluster_from_node(parent);
    int rc;

    if (!vol || !dir_cluster) return -1;
    if (vol->read_only) return -1;
    if (fat32_lock_mutate(vol) != 0)
        return -1;
    rc = fat32_rmdir(vol, dir_cluster, name);
    fat32_unlock(vol);
    return rc;
}

static int fat32_vfs_delete_open(struct vfs_node *node)
{
    struct fat32_volume *vol = vol_from_node(node);
    int rc;

    if (!vol || vol->read_only)
        return -1;
    if (fat32_lock_mutate(vol) != 0)
        return -1;
    rc = fat32_delete_open(vol, (const struct fat32_file *)node->fs_data);
    if (rc == 0)
        scache_flush(vol);
    fat32_unlock(vol);
    return rc;
}

static int fat32_vfs_rename_open(struct vfs_node *node, const char *new_name, uint32_t flags)
{
    struct fat32_volume *vol = vol_from_node(node);
    const struct fat32_file *f = (const struct fat32_file *)node->fs_data;
    int rc;

    if (!vol || vol->read_only)
        return -1;
    if (fat32_lock_mutate(vol) != 0)
        return -1;
    rc = fat32_rename_open(vol, f, new_name, flags);
    if (rc == 0)
        fat32_dir_names_changed(vol, f->dir_cluster);
    fat32_unlock(vol);
    return rc;
}

static int fat32_vfs_set_attr(struct vfs_node *node, uint32_t attributes)
{
    struct fat32_volume *vol = vol_from_node(node);
    int rc;

    if (!vol || !node->name[0]) return -1;
    if (vol->read_only) return -1;
    if (fat32_lock_mutate(vol) != 0)
        return -1;
    rc = fat32_set_attr(vol, (const struct fat32_file *)node->fs_data, (uint8_t)attributes);
    fat32_unlock(vol);
    return rc;
}

static int fat32_vfs_set_times(struct vfs_node *node,
                               const filetime_t *ctime_p,
                               const filetime_t *mtime_p,
                               const filetime_t *atime_p)
{
    struct fat32_volume *vol = vol_from_node(node);
    int rc;

    if (!vol || !node->name[0]) return -1;
    if (vol->read_only) return -1;
    if (fat32_lock_mutate(vol) != 0)
        return -1;
    rc = fat32_set_times(vol, (const struct fat32_file *)node->fs_data, ctime_p, mtime_p, atime_p);
    fat32_unlock(vol);
    return rc;
}

static int fat32_vfs_set_basic(struct vfs_node *node, const filetime_t *ctime_p, const filetime_t *mtime_p,
                               const filetime_t *atime_p, uint32_t attributes)
{
    struct fat32_volume *vol = vol_from_node(node);
    int rc;

    if (!vol || !node->name[0]) return -1;
    if (vol->read_only) return -1;
    if (fat32_lock_mutate(vol) != 0)
        return -1;
    rc = fat32_set_basic(vol, (const struct fat32_file *)node->fs_data, ctime_p, mtime_p, atime_p, attributes);
    fat32_unlock(vol);
    return rc;
}

static int fat32_vfs_flush(struct vfs_node *node)
{
    struct fat32_volume *vol = vol_from_node(node);
    int rc;
    if (!vol) return -1;
    if (vol->read_only) return -1;
    if (fat32_lock(vol) != 0)
        return -1;
    rc = fat32_flush_disk(vol);   /* FSInfo, then the cache; either failing fails */
    fat32_unlock(vol);
    if (fat32_device_sync(vol) != 0)
        rc = -1;
    return rc;
}

/* The device-cache sync of what reached blkdev_write, OUTSIDE vol->lock. */
int fat32_device_sync(struct fat32_volume *vol)
{
    int rc = 0;

    /* Device-cache sync OUTSIDE the volume lock: sync_mutex is never taken
     * under it, because a device flush callback may take the volume lock
     * (lock order: sync_mutex, then vol->lock). The sectors were submitted
     * via blkdev_write under vol->lock, so the sync covers them. Skip the (millisecond-class) device flush
     * when nothing reached blkdev_write since the last successful sync
     * -- NtFlushBuffersFile on an unchanged handle must not cost a
     * FLUSH CACHE EXT. The gate + sync pair runs under sync_mutex
     * (sleepable) so a concurrent flusher cannot observe the cleared
     * flag and return success while the first sync is still in flight. */
    mutex_lock(&vol->sync_mutex);
    if (__atomic_exchange_n(&vol->dirty_since_sync, 0, __ATOMIC_ACQ_REL)) {
        if (blkdev_sync(vol->dev) != 0) {
            __atomic_store_n(&vol->dirty_since_sync, 1, __ATOMIC_RELEASE);
            rc = -1;
        }
    }
    mutex_unlock(&vol->sync_mutex);
    return rc;
}

/* ---- fat32_stat: file metadata lookup ---- */

/* The walk reads directories through the sector cache: under the volume lock. */
static int fat32_stat_held(struct fat32_volume *vol, const char *path,
                           struct fat32_stat_info *info);

int fat32_stat(struct fat32_volume *vol, const char *path,
               struct fat32_stat_info *info)
{
    int rc;

    if (!vol || fat32_lock(vol) != 0)
        return -1;
    rc = fat32_stat_held(vol, path, info);
    fat32_unlock(vol);
    return rc;
}

static int fat32_stat_held(struct fat32_volume *vol, const char *path,
                           struct fat32_stat_info *info)
{
    uint32_t cluster = vol->bpb.root_cluster;
    struct fat32_dirent_loc loc;

    if (!info || !path)
        return -1;
    __builtin_memset(info, 0, sizeof(*info));
    while (*path == '/' || *path == '\\')
        path++;
    if (*path == '\0') {
        info->attributes = FAT32_ATTR_DIRECTORY;
        info->type = VFS_DIRECTORY;
        info->first_cluster = cluster;
        return 0;
    }

    /* Each component by the one lookup rule every other operation uses. */
    for (;;) {
        char target[FAT32_MAX_NAME];
        int n = 0;

        while (*path && *path != '/' && *path != '\\') {
            if (n >= FAT32_MAX_NAME - 1)
                return -1;
            target[n++] = *path++;
        }
        target[n] = '\0';
        while (*path == '/' || *path == '\\')
            path++;

        if (fat32_dir_lookup(vol, cluster, target, &loc) != 1)
            return -1;
        cluster = ((uint32_t)loc.de.first_cluster_hi << 16) | (uint32_t)loc.de.first_cluster_lo;
        if (*path == '\0')
            break;
        if (!(loc.de.attr & FAT32_ATTR_DIRECTORY))
            return -1;
    }
    info->size = loc.de.file_size;
    info->attributes = loc.de.attr;
    info->type = (loc.de.attr & FAT32_ATTR_DIRECTORY) ? VFS_DIRECTORY : VFS_FILE;
    info->create_date = loc.de.create_date;
    info->create_time = loc.de.create_time;
    info->modify_date = loc.de.modify_date;
    info->modify_time = loc.de.modify_time;
    info->first_cluster = cluster;
    return 0;
}

/* ---- Public API ---- */

/* Read the FSInfo sector into the volume. Its free count is a hint: it is
 * used only when `trust_count` is set, and otherwise (a volume that was not
 * cleanly unmounted, whose count missed the allocations and the repair since)
 * `counted` replaces it (the count a repair took), or when that is unknown the
 * FAT is counted; either is written back. A count that cannot be had stays
 * unknown and is written nowhere. */
void fat32_load_fsinfo(struct fat32_volume *vol, int trust_count, uint32_t counted)
{
    vol->fsinfo_valid = 0;
    vol->fsinfo_unread = 0;
    vol->fsinfo_dirty = 0;
    vol->fsinfo_free_count = FSINFO_UNKNOWN;
    vol->fsinfo_next_free = 2;

    {
        uint8_t fsi[512];
        int rc = fat32_fsinfo_read(vol, fsi, &vol->fsinfo_free_count, &vol->fsinfo_next_free);

        vol->fsinfo_valid = rc == 1;
        if (rc < 0)                    /* a read that works does not undo a write that failed */
            vol->fsinfo_failed = 1;
        vol->fsinfo_unread = rc < 0;   /* written at the next flush, or no clean marker */
        if (rc == 1)
            klog(LOG_DEBUG, "fat32",
                 "FSInfo: %u free clusters, hint cluster %u",
                 (uint64_t)vol->fsinfo_free_count,
                 (uint64_t)vol->fsinfo_next_free);
    }
    vol->fsinfo_count_exact = 0;   /* a count read from FSInfo is a hint */
    if (!trust_count) {
        vol->fsinfo_free_count = counted;
        vol->fsinfo_count_exact = counted != FSINFO_UNKNOWN;
        vol->fsinfo_dirty = vol->fsinfo_valid && counted != FSINFO_UNKNOWN;
    }

    /* FSInfo FreeCount fallback: if unknown (0xFFFFFFFF), do a full FAT scan */
    if (vol->fsinfo_valid && vol->fsinfo_free_count == FSINFO_UNKNOWN) {
        vol->fsinfo_free_count = fat32_count_free_clusters(vol);
        /* A scan that could not read the FAT leaves the count unknown and
         * writes nothing back. */
        vol->fsinfo_dirty = vol->fsinfo_free_count != FSINFO_UNKNOWN;
        vol->fsinfo_count_exact = vol->fsinfo_free_count != FSINFO_UNKNOWN;
        klog(LOG_INFO, "fat32",
             "FSInfo: FreeCount %s -- scanned: %u free clusters",
             trust_count ? "was unknown" : "not trusted after an unclean unmount",
             (uint64_t)vol->fsinfo_free_count);
    }
}

struct fat32_volume *fat32_init(const struct blkdev *dev)
{
    struct fat32_volume *vol;
    uint32_t pages_needed;
    int was_dirty;
    int mirrors_checked = 0;

    if (!dev) {
        klog(LOG_ERROR, "fat32", "FAT32: null block device");
        return (struct fat32_volume *)0;
    }
    /* The sector cache holds 512-byte sectors; a device read returns one
     * whole logical sector, so other sizes are refused before the first read
     * (4Kn support: 05-storage-filesystems/TODO-04 "Mount FAT32 volumes with
     * 1024-, 2048- and 4096-byte logical sectors"). */
    if (dev->sector_size != 512u) {
        klog(LOG_WARN, "fat32", "FAT32: %u-byte logical sectors not supported yet",
             (uint64_t)dev->sector_size);
        return (struct fat32_volume *)0;
    }

    /* Allocate volume via PMM -- ~40 KB, too large for kmalloc */
    pages_needed = (sizeof(struct fat32_volume) + 4095) / 4096;
    vol = (struct fat32_volume *)pmm_alloc_run(pages_needed);
    if (!vol) {
        klog(LOG_ERROR, "fat32", "FAT32: cannot allocate volume (%u pages)",
               (uint64_t)pages_needed);
        return (struct fat32_volume *)0;
    }

    /* Zero the volume struct */
    {
        uint8_t *p = (uint8_t *)vol;
        uint32_t sz = pages_needed * 4096;
        uint32_t i;
        for (i = 0; i < sz; i++)
            p[i] = 0;
    }

    vol->dev = dev;
    /* A device without a write path (a partition from a possibly stale GPT
     * copy, a write-protected disk) mounts read-only: every mutation is
     * refused before it touches the cache, so nothing is left dirty. */
    vol->read_only = blkdev_writable(dev) ? 0 : 1;
    vol->mounted_read_only = (uint8_t)vol->read_only;
    mutex_init(&vol->lock, "fat32_volume");
    mutex_init(&vol->sync_mutex, "fat32_sync");

    /* Read the boot sector */
    if (fat32_read_sector(vol, 0, vol->sector_buf) != 0) {
        klog(LOG_ERROR, "fat32", "FAT32: cannot read boot sector");
        goto fail;
    }

    /* Signature, BPB decode and the strict checks (fat32_parse.c). */
    if (fat32_parse_boot_sector(vol->sector_buf, dev->sector_count,
                                &vol->bpb, vol->label) != 0)
        goto fail;

    /* Check dirty volume marker via FAT[1] bit 27 */
    vol->fsinfo_free_count = FSINFO_UNKNOWN;   /* until fsck or FSInfo says */
    vol->fsinfo_count_exact = 0;
    fat32_read_dirty_marker(vol);
    was_dirty = vol->volume_dirty;

    /* Auto-run fsck on dirty mount BEFORE exposing the volume to VFS.
     * Without this, a power-loss-corrupted FAT32 volume would mount
     * cleanly with stale FAT/cluster state, then silently corrupt
     * subsequent writes. Previously the only auto-fsck path was the
     * BlackBox-specific gate in partition.c (GPT name == "BlackBox"),
     * leaving every other FAT32 volume unrepaired. The dirty-mount
     * repair belongs in the FS driver itself so all volumes get the
     * same self-heal contract. fat32_fsck(vol, fix=1) walks the full
     * directory tree, detects cross-linked chains and lost clusters,
     * and repairs them; on success, clear the in-memory dirty flag so
     * set_clean_marker on unmount fires correctly. Failure leaves
     * volume_dirty=1 so the next mount retries. */
    if (vol->volume_dirty) {
        klog(LOG_WARN, "fat32",
             "auto-fsck: dirty volume detected; running repair before mount");
        int fsck_rc = fat32_fsck(vol, 1);
        /* Something is left to repair, so the next mount must look again: the
         * in-use marker the repair may have just written has to outlast a
         * power loss. One that was read rather than written may still be only
         * in the device's cache, from a mount whose sync failed, so this sync
         * is never skipped. It is here, not in fsck, because a device's flush
         * may take the volume lock an online fsck holds. */
        if (fsck_rc == 0 && vol->needs_repair && !vol->read_only) {
            __atomic_store_n(&vol->dirty_since_sync, 1, __ATOMIC_RELEASE);
            if (fat32_device_sync(vol) != 0) {
                klog(LOG_WARN, "fat32", "auto-fsck: in-use marker did not reach the device");
                fsck_rc = -1;
            }
        }
        if (fsck_rc == 0) {
            if (vol->needs_repair)
                klog(LOG_WARN, "fat32",
                     "auto-fsck: volume usable; lost clusters kept, so it stays marked for repair");
            else
                klog(LOG_INFO, "fat32",
                     "auto-fsck: repair completed; volume now clean");
            vol->volume_dirty = 0;
            mirrors_checked = 1;   /* fsck compared and repaired them */
        } else {
            /* Fail-safe: refuse to expose a writable volume that fsck
             * could not fully repair (traversal failed -- partial walk
             * means lost-cluster scan was skipped, leaving the FS in
             * an unknown state). A degraded mount would let normal
             * VFS writes corrupt a FAT that fsck just declared
             * inconsistent. Free the volume struct via the same
             * pmm_free_frame loop the caller would use; otherwise
             * repeated mount attempts on a corrupted volume leak
             * pages_needed PMM frames per try. The dirty bit stays
             * set on disk (no clean marker written), so the next
             * mount retries fsck automatically once the underlying
             * issue is gone. Operator workaround: boot to recovery,
             * run chkdsk D: /fat32 /fix manually, then remount. */
            klog(LOG_ERROR, "fat32",
                 "auto-fsck: errors remain (%d); refusing to mount "
                 "writable; operator must run chkdsk from recovery",
                 (uint64_t)fsck_rc);
            goto fail;
        }
    }

    /* Compare FAT1 vs FAT2; repair FAT2 if they differ. Runs on every
     * mount fsck did not repair, as defense in depth: it catches drift on
     * clean volumes. A repair that succeeded already compared every FAT
     * sector of both copies, and a second pass would read them all again. */
    if (!mirrors_checked && fat32_compare_repair_fats(vol, FAT32_CMP_FIX) != 0)
        klog(LOG_WARN, "fat32", "mount: FAT mirror could not be fully compared or repaired");

    /* Set up root node */
    fat32_strcpy(vol->root_file.node.name, "A:\\", VFS_MAX_NAME);
    vol->root_file.node.type = VFS_DIRECTORY | VFS_MOUNTPOINT;
    vol->root_file.node.inode = vol->bpb.root_cluster;
    vol->root_file.node.size = 0;
    vol->root_file.node.ops = &fat32_dir_ops;
    vol->root_file.node.fs_data = &vol->root_file;
    vol->root_file.node.parent = (struct vfs_node *)0;
    vol->root_file.first_cluster = vol->bpb.root_cluster;
    vol->root_file.file_size = 0;
    vol->root_file.volume = vol;

    {
        uint64_t vol_mb = (uint64_t)vol->bpb.total_sectors * 512 / (1024*1024);
        klog(LOG_INFO, "fat32",
             "FAT32: \"%s\" %u MiB, %u sectors/cluster, root cluster %u",
               vol->label,
               vol_mb,
               (uint64_t)vol->bpb.sectors_per_cluster,
               (uint64_t)vol->bpb.root_cluster);
    }

    /* After a repair the count is the one fsck took from the whole FAT. */
    fat32_load_fsinfo(vol, !was_dirty, vol->fsinfo_free_count);

    return vol;

fail:
    /* Centralized cleanup for every post-allocation failure path.
     * Without this, repeated mount attempts on a corrupted, malformed,
     * or auto-fsck-failing volume would leak `pages_needed` PMM frames
     * per try. Every failure label above goes through here so the
     * frames are always returned. */
    fat32_dir_index_release(vol);
    {
        uintptr_t base = mm_hhdm_to_phys(vol);
        uint32_t pg;
        for (pg = 0; pg < pages_needed; pg++)
            pmm_free_frame(base + (uintptr_t)pg * 4096u);
    }
    return (struct fat32_volume *)0;
}

struct vfs_fs_driver *fat32_get_driver(void)
{
    return &fat32_driver;
}

struct vfs_node *fat32_get_root(struct fat32_volume *vol)
{
    if (!vol)
        return (struct vfs_node *)0;
    return &vol->root_file.node;
}

/* The exact number of free clusters, FSINFO_UNKNOWN when the FAT cannot be
 * read. A count already taken from the FAT (and kept by every allocation and
 * release since) is the count: only a hint read from FSInfo is counted, and the
 * count is kept. Volume lock held. */
uint32_t fat32_exact_free_locked(struct fat32_volume *vol)
{
    uint32_t free_cl;

    if (vol->fsinfo_count_exact && vol->fsinfo_free_count != FSINFO_UNKNOWN)
        return vol->fsinfo_free_count;
    free_cl = fat32_count_free_clusters(vol);
    if (free_cl != FSINFO_UNKNOWN) {
        /* The corrected hint is written back only to a volume that takes
         * writes: a query never schedules one behind the clean marker of a
         * sealed volume, nor on a read-only one. */
        if (free_cl != vol->fsinfo_free_count && vol->fsinfo_valid && !vol->sealed && !vol->read_only)
            vol->fsinfo_dirty = 1;
        vol->fsinfo_free_count = free_cl;   /* corrects a stale hint */
        vol->fsinfo_count_exact = 1;
    }
    return free_cl;
}

int fat32_get_free_bytes(struct fat32_volume *vol, uint64_t *out)
{
    uint32_t free_cl;

    if (out)
        *out = 0;
    if (!vol || !out)
        return -1;
    /* Under the volume lock: a scan reads through the sector cache, which
     * every writer of the volume changes. A scan's count is kept, and
     * allocation and release maintain it from then on, so the next query
     * reads it instead of scanning again. */
    if (fat32_lock(vol) != 0)
        return -1;
    free_cl = vol->fsinfo_free_count;
    if (free_cl == FSINFO_UNKNOWN) {
        free_cl = fat32_count_free_clusters(vol);
        if (free_cl != FSINFO_UNKNOWN) {
            vol->fsinfo_free_count = free_cl;
            vol->fsinfo_count_exact = 1;
            if (vol->fsinfo_valid)
                vol->fsinfo_dirty = 1;
        }
    }
    fat32_unlock(vol);
    if (free_cl == FSINFO_UNKNOWN)   /* the FAT could not be read: unknown, not full */
        return -1;
    *out = (uint64_t)free_cl * vol->bpb.sectors_per_cluster * 512;
    return 0;
}

int fat32_count_free_bytes(struct fat32_volume *vol, uint64_t *out)
{
    uint32_t free_cl;

    if (out)
        *out = 0;
    if (!vol || !out)
        return -1;
    if (fat32_lock(vol) != 0)
        return -1;
    free_cl = fat32_exact_free_locked(vol);
    fat32_unlock(vol);
    if (free_cl == FSINFO_UNKNOWN)
        return -1;
    *out = (uint64_t)free_cl * vol->bpb.sectors_per_cluster * 512;
    return 0;
}

/* The bytes the volume's data clusters hold, what the free count is out of:
 * the reserved sectors and the FATs are not space a file can have. */
uint64_t fat32_get_total_bytes(struct fat32_volume *vol)
{
    if (!vol) return 0;
    return (uint64_t)(fat32_last_cluster(vol) - 1u) * vol->bpb.sectors_per_cluster *
           vol->bpb.bytes_per_sector;
}

struct fat32_volume *fat32_volume_from_root(struct vfs_node *root)
{
    /* Another filesystem's root carries its own fs_data: only a FAT32
     * directory node holds a struct fat32_file. */
    if (!root || root->ops != &fat32_dir_ops || !root->fs_data)
        return (struct fat32_volume *)0;
    struct fat32_file *ff = (struct fat32_file *)root->fs_data;
    return ff->volume;
}

/* The name of the file a node has open, copied under the volume lock: a rename
 * writes it under that lock (fat32_open_slot_renamed). */
static int fat32_vfs_name(struct vfs_node *node, char *out, uint32_t cap)
{
    struct fat32_volume *vol = vol_from_node(node);
    uint32_t i;
    int rc = 0;

    if (!vol || !out || cap == 0)
        return -1;
    if (fat32_lock(vol) != 0)
        return -1;
    for (i = 0; i < VFS_MAX_NAME && node->name[i]; i++) {
        if (i + 1 >= cap) {
            rc = -1;
            break;
        }
        out[i] = node->name[i];
    }
    out[rc ? 0 : i] = '\0';
    fat32_unlock(vol);
    return rc;
}

/* The root directory's volume-label entry, the label Windows reads: 1 with its
 * 11 bytes in raw[], 0 when the root has none, -1 when the root cannot be read.
 * A label entry is one whose attributes, archive aside, are the volume-label
 * bit alone, as the FAT driver of Windows tests it. Volume lock held. */
static int fat32_root_label(struct fat32_volume *vol, uint8_t raw[11])
{
    struct fat32_chain_walk walk = FAT32_CHAIN_WALK_INIT;
    uint32_t spc = vol->bpb.sectors_per_cluster;
    uint32_t cluster = vol->bpb.root_cluster, next, n, max_clusters;
    int found = 0, decided = 0;
    uint8_t sec[512];

    if (spc == 0)
        return -1;
    /* One walk of the chain to its end, its entries read until the label or
     * the end entry is met and its links checked all the way: a link that is
     * free, reserved, out of range or back into the chain is a broken root,
     * and so is one longer than a directory can be (65536 entries), refused
     * rather than read sector by sector under the volume lock. What the
     * entries said stands only once the chain has ended. */
    max_clusters = (FAT32_DIR_INDEX_NAMES * 32u + spc * 512u - 1u) / (spc * 512u);
    for (n = 0; cluster < FAT32_EOC; n++) {
        uint32_t s, off;

        if (cluster < 2 || n >= max_clusters || fat32_chain_visit(vol, cluster, &walk) != 0)
            return FAT32_ROOT_BROKEN;
        next = FAT32_LINK_UNREAD;
        if (fat32_next_cluster_checked(vol, cluster, &next) != 0)
            return next == FAT32_LINK_UNREAD ? -1 : FAT32_ROOT_BROKEN;
        for (s = 0; !decided && s < spc; s++) {
            if (fat32_read_sector(vol, cluster_to_sector(vol, cluster) + s, sec) != 0)
                return -1;
            for (off = 0; !decided && off < 512u; off += 32u) {
                const struct fat32_dir_entry *de = (const struct fat32_dir_entry *)&sec[off];
                int kind = fat32_dirent_kind(de);

                if (kind == FAT32_DE_END) {
                    decided = 1;
                } else if (kind == FAT32_DE_LABEL &&
                           (de->attr & (uint8_t)~FAT32_ATTR_ARCHIVE) == FAT32_ATTR_VOLUME_ID) {
                    memcpy(raw, de->name, 11);
                    if (raw[0] == 0x05)   /* a first byte of 0xE5 is stored as 0x05 */
                        raw[0] = 0xE5;
                    found = decided = 1;
                }
            }
        }
        cluster = next;
    }
    return found;
}

/* vol->label made current: the root's label entry read once, BS_VolLab kept
 * when the root has none. -1 when the root cannot be read: after a failed
 * read the label stays unread and a later query tries again; a root chain
 * that is itself broken stays broken until the volume is mounted again (its
 * repair is the mount's fsck), so it is not walked again on every query.
 * Volume lock held. */
static int fat32_label_current(struct fat32_volume *vol)
{
    uint8_t raw[11];
    int rc;

    if (vol->label_read == FAT32_LABEL_BROKEN)
        return -1;
    if (vol->label_read == FAT32_LABEL_READ)
        return 0;
    rc = fat32_root_label(vol, raw);
    if (rc == FAT32_ROOT_BROKEN)
        vol->label_read = FAT32_LABEL_BROKEN;
    if (rc < 0)
        return -1;
    if (rc > 0 && !fat32_label_from_field(raw, vol->label)) {
        /* A damaged label entry is no label to report, not its first part. */
        vol->label_read = FAT32_LABEL_BROKEN;
        return -1;
    }
    vol->label_read = FAT32_LABEL_READ;
    return 0;
}

/* The volume label, its OEM bytes as UTF-8, empty when it has none. */
static int fat32_vfs_volume_label(struct vfs_node *node, char *out, uint32_t cap)
{
    struct fat32_volume *vol = vol_from_node(node);
    char label[FAT32_SFN_STR];
    uint32_t i;
    int rc;

    if (!vol || !out || cap == 0)
        return -1;
    if (fat32_lock(vol) != 0)
        return -1;
    rc = fat32_label_current(vol);
    if (rc == 0)
        fat32_label_to_str(vol->label, label);
    fat32_unlock(vol);
    if (rc != 0)
        return -1;
    for (i = 0; label[i]; i++) {
        if (i + 1 >= cap)
            return -1;
        out[i] = label[i];
    }
    out[i] = '\0';
    return 0;
}

/* What the volume says of itself. The free count is exact: a hint read from
 * FSInfo is counted from the FAT first, as fat32_count_free_bytes does, and
 * only when the sizes are asked for. */
static int fat32_vfs_volume_info(struct vfs_node *node, struct vfs_volume_info *out, uint32_t want)
{
    static const char name[] = "FAT32";
    struct fat32_volume *vol = vol_from_node(node);
    uint32_t free_cl = 0;

    if (!vol || !out)
        return -1;
    if (fat32_lock(vol) != 0)
        return -1;
    if (want & VFS_VOLINFO_SIZE) {
        free_cl = fat32_exact_free_locked(vol);
        if (free_cl == FSINFO_UNKNOWN) {
            fat32_unlock(vol);
            return -1;
        }
        out->total_units = fat32_last_cluster(vol) - 1u;
        out->free_units = free_cl;
        out->sectors_per_unit = vol->bpb.sectors_per_cluster;
        out->bytes_per_sector = vol->bpb.bytes_per_sector;
    }
    out->serial = vol->bpb.volume_id;
    /* Read-only when sealed too: a volume quiesced for shutdown takes no change
     * (fat32_lock_mutate) until fat32_mark_dirty opens it again. */
    out->fs_flags = VFS_FS_CASE_PRESERVED | VFS_FS_UNICODE_ON_DISK |
                    ((vol->read_only || vol->sealed) ? VFS_FS_READ_ONLY : 0u);
    fat32_unlock(vol);
    out->max_component = 255;
    memcpy(out->fs_name, name, sizeof(name));
    return 0;
}


int fat32_is_dirty(struct fat32_volume *vol)
{
    return vol ? (vol->volume_dirty || vol->needs_repair) : 0;
}

void fat32_mark_dirty(struct fat32_volume *vol)
{
    if (!vol)
        return;
    if (fat32_lock(vol) != 0)
        return;
    vol->clean_staged = 0;   /* the clean bit in the cache is stale from here on */
    if (fat32_set_dirty_marker(vol) != 0)
        klog(LOG_WARN, "fat32", "in-use marker not written; the first write tries again");
    vol->sealed = 0;   /* marked in use again: replaces are admitted */
    fat32_unlock(vol);
}

int fat32_mark_clean(struct fat32_volume *vol)
{
    int staged = 0;

    if (!vol)
        return -1;
    /* The clean marker vouches for everything a mount would otherwise check:
     * the FAT, the directories and the FSInfo free count. They reach the
     * device first; a volume whose metadata did not land stays dirty, so the
     * next mount repairs it and counts its free space instead of trusting a
     * count that may be stale. A caller refused the lock leaves the volume
     * dirty, so the next mount checks it. */
    if (fat32_lock(vol) != 0)
        return -1;
    /* Mounted without a write path: the session changed nothing on the
     * device, and its marker stays as the mount found it. */
    if (vol->mounted_read_only) {
        vol->sealed = 1;
        fat32_unlock(vol);
        return 0;
    }
    /* The pending metadata goes out before the seal, through the write path
     * that puts the in-use marker on the device first: flushed sealed, it
     * would land under the old clean marker, and a flush cut short would
     * leave a half-written volume the next mount trusts. The lock is held,
     * so no replace starts between the flush and the seal. A failed FSInfo
     * hint does not hold back the cache: the directories and the FAT in it
     * are what a later mount cannot rebuild, and this is shutdown's only
     * write-back of a volume it leaves dirty. */
    int info_rc = fat32_fsinfo_flush(vol);
    int cache_rc = scache_flush_all(vol);
    int flushed = info_rc == 0 && cache_rc == 0;

    vol->sealed = 1;   /* no replace starts after this, until fat32_mark_dirty */
    if (!flushed)
        klog(LOG_WARN, "fat32", "clean marker withheld: volume metadata did not reach the device");
    else if (vol->needs_repair || vol->reclaims_pending)
        klog(LOG_WARN, "fat32", "clean marker withheld: this session left space or an entry for repair");
    else {
        fat32_set_clean_marker(vol);
        staged = vol->clean_staged;
    }
    fat32_unlock(vol);
    return staged ? 0 : -1;
}

int fat32_seal_volume(struct vfs_node *root, char letter)
{
    struct fat32_volume *vol = fat32_volume_from_root(root);
    int left;

    if (!vol)
        return 0;
    /* A volume left dirty has had its one flush: another would only
     * ask a failing device again, and the next mount repairs it. */
    left = fat32_mark_clean(vol) != 0;
    if (!left && vol->mounted_read_only)   /* fixed at mount: nothing to flush */
        return 0;
    if (!left && vfs_flush(root) != 0) {
        klog(LOG_WARN, "fat32", "%c: cache flush failed: the clean marker may not be durable", (uint64_t)letter);
        left = 1;
    }
    /* A repair asked for marked the volume in use when it was asked for, which may be later
     * than any flush, or it met an error: written if it is missing, and made durable. */
    if (vol->needs_repair) {
        if (fat32_lock(vol) == 0) {
            fat32_mark_for_repair(vol);
            fat32_unlock(vol);
        }
        if (fat32_device_sync(vol) != 0)
            klog(LOG_WARN, "fat32", "%c: the repair mark may not be durable", (uint64_t)letter);
        left = 1;
    }
    return left ? -1 : 0;
}

int fat32_seal_mounted(struct vfs_node *(*root_of)(char letter))
{
    int failed = 0;
    int letter;

    if (!root_of)
        return 0;
    /* Every written volume is marked in use, so a volume left out here is
     * repaired in full at its next mount. A volume mounted under two letters
     * is sealed twice, which writes the same marker again. */
    for (letter = 'A'; letter <= 'Z'; letter++)
        failed += fat32_seal_volume(root_of((char)letter), (char)letter) != 0;
    return failed;
}

int fat32_run_fsck(struct fat32_volume *vol, int fix)
{
    int rc;

    if (!vol || fat32_lock(vol) != 0)
        return -1;
    /* A replace that has detached its old chain and waits on the device sync
     * frees that chain itself; a repair now would free it first, and the
     * replace's free would then release clusters a new file may hold. */
    if (fix && (vol->reclaims_pending || vol->sealed)) {
        fat32_unlock(vol);
        return -1;
    }
    rc = fat32_fsck(vol, fix);
    fat32_unlock(vol);
    return rc;
}
