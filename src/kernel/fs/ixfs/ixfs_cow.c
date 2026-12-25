/* ============================================================================
 * ixfs_cow.c -- Copy-on-Write, refcounts, snapshots, and stat
 * ============================================================================ */

#include "ixfs_internal.h"

/* Initialize refcount table (all blocks start at refcount 1 if allocated, 0 if free) */
int ixfs_refcount_init(struct ixfs_volume *vol)
{
    uint32_t i;

    vol->refcount_bytes = vol->sb.s_total_blocks;
    vol->refcount_table = (uint8_t *)ixfs_table_alloc(vol->refcount_bytes);
    if (!vol->refcount_table) return -1;

    /* Set refcount = 1 for allocated blocks, 0 for free */
    for (i = 0; i < vol->refcount_bytes; i++) {
        if (bitmap_test(vol->block_bitmap, i))
            vol->refcount_table[i] = 1;
        else
            vol->refcount_table[i] = 0;
    }
    return 0;
}

/* Flush refcount table to disk */
int ixfs_refcount_flush(struct ixfs_volume *vol)
{
    uint32_t i, j;
    uint32_t base = vol->sb.s_refcount_start;

    /* An absent extent (start 0) has no disk home: writing from 0 would
     * land on the superblock and the bitmap. */
    if (base == 0 || !vol->refcount_table)
        return -1;
    for (i = 0; i < IXFS_REFCOUNT_BLOCKS; i++) {
        for (j = 0; j < IXFS_BLOCK_SIZE; j++) {
            uint32_t idx = i * IXFS_BLOCK_SIZE + j;
            if (idx < vol->refcount_bytes)
                vol->blk_buf[j] = vol->refcount_table[idx];
            else
                vol->blk_buf[j] = 0;
        }
        if (ixfs_write_block(vol, base + i, vol->blk_buf) != 0)
            return -1;
    }
    return 0;
}

/* Load refcount table from disk */
int ixfs_refcount_load(struct ixfs_volume *vol)
{
    uint32_t i, j;
    uint32_t base = vol->sb.s_refcount_start;
    uint8_t *tmp = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!tmp) return -1;

    vol->refcount_bytes = vol->sb.s_total_blocks;
    vol->refcount_table = (uint8_t *)ixfs_table_alloc(vol->refcount_bytes);
    if (!vol->refcount_table) { kfree(tmp); return -1; }

    for (i = 0; i < IXFS_REFCOUNT_BLOCKS; i++) {
        if (ixfs_read_block(vol, base + i, tmp) != 0) {
            /* No partial table: nothing reads one. */
            ixfs_table_free(vol->refcount_table, vol->refcount_bytes);
            vol->refcount_table = (uint8_t *)0;
            vol->refcount_bytes = 0;
            kfree(tmp);
            return -1;
        }
        for (j = 0; j < IXFS_BLOCK_SIZE; j++) {
            uint32_t idx = i * IXFS_BLOCK_SIZE + j;
            if (idx < vol->refcount_bytes)
                vol->refcount_table[idx] = tmp[j];
        }
    }

    /* If all zeros, initialize from bitmap */
    {
        int all_zero = 1;
        for (i = 0; i < vol->refcount_bytes && all_zero; i++) {
            if (vol->refcount_table[i] != 0)
                all_zero = 0;
        }
        if (all_zero) {
            for (i = 0; i < vol->refcount_bytes; i++) {
                if (bitmap_test(vol->block_bitmap, i))
                    vol->refcount_table[i] = 1;
            }
            /* Metadata blocks are always in use even if bitmap is unset */
            for (i = 0; i < vol->sb.s_data_start && i < vol->refcount_bytes; i++)
                vol->refcount_table[i] = 1;
        }
    }

    kfree(tmp);
    return 0;
}

/* Flush snapshot table to disk */
int ixfs_snapshot_flush(struct ixfs_volume *vol)
{
    uint32_t i;
    uint8_t *src;

    if (vol->sb.s_snapshot_start == 0)
        return -1;   /* absent extent: block 0 is the superblock */
    for (i = 0; i < IXFS_BLOCK_SIZE; i++)
        vol->blk_buf[i] = 0;

    src = (uint8_t *)vol->snapshots;
    for (i = 0; i < sizeof(vol->snapshots) && i < IXFS_BLOCK_SIZE; i++)
        vol->blk_buf[i] = src[i];

    return ixfs_write_block(vol, vol->sb.s_snapshot_start, vol->blk_buf);
}

/* Load snapshot table from disk */
int ixfs_snapshot_load(struct ixfs_volume *vol)
{
    uint8_t *tmp = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    uint8_t *dst;
    uint32_t i;
    if (!tmp) return -1;

    if (ixfs_read_block(vol, vol->sb.s_snapshot_start, tmp) != 0) {
        kfree(tmp);
        return -1;
    }

    dst = (uint8_t *)vol->snapshots;
    for (i = 0; i < sizeof(vol->snapshots); i++)
        dst[i] = tmp[i];

    kfree(tmp);
    return 0;
}

/* CoW: if the target block has refcount > 1, allocate a new block and copy data.
 * Maps the new block at file_block_idx and returns it, the old block when it is
 * not shared, or 0 when the copy could not be made. */
uint32_t ixfs_cow_block(struct ixfs_volume *vol,
                                struct ixfs_inode *inode,
                                uint32_t file_block_idx,
                                uint32_t old_disk_block)
{
    uint32_t new_blk;
    uint8_t *copy_buf;

    if (!vol->refcount_table || old_disk_block == 0)
        return old_disk_block;

    if (old_disk_block >= vol->refcount_bytes)
        return old_disk_block;

    if (vol->refcount_table[old_disk_block] <= 1)
        return old_disk_block;  /* not shared, no CoW needed */

    /* Shared block -- copy on write. Every failure returns 0 with the
     * shared block, its mapping and its refcount untouched, so the caller
     * fails the write instead of writing a block a snapshot still owns. */
    new_blk = ixfs_alloc_block(vol);
    if (new_blk == 0)
        return 0;
    copy_buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!copy_buf) {
        ixfs_free_block(vol, new_blk);
        return 0;
    }
    if (ixfs_read_block(vol, old_disk_block, copy_buf) != 0 ||
        ixfs_write_block(vol, new_blk, copy_buf) != 0 ||
        ixfs_extent_map(inode, file_block_idx, new_blk) != 0) {
        kfree(copy_buf);
        ixfs_free_block(vol, new_blk);
        return 0;
    }
    kfree(copy_buf);

    if (new_blk < vol->refcount_bytes)
        vol->refcount_table[new_blk] = 1;
    vol->refcount_table[old_disk_block]--;
    return new_blk;
}

/* Get volume pointer (for snapshot API) */
struct ixfs_volume *ixfs_get_active_volume(void)
{
    uint32_t vi;
    for (vi = 0; volumes && vi < IXFS_MAX_VOLUMES; vi++) {
        if (ixfs_in_use(&volumes[vi]))
            return &volumes[vi];
    }
    return (struct ixfs_volume *)0;
}

/* List all active snapshots */
int ixfs_snapshot_list(void)
{
    struct ixfs_volume *vol = ixfs_get_active_volume();
    uint32_t i;
    uint32_t count = 0;

    if (!vol) return -1;

    klog(LOG_INFO, "ixfs", "Snapshots:");
    for (i = 0; i < IXFS_MAX_SNAPSHOTS; i++) {
        if (vol->snapshots[i].se_flags != 0) {
            klog(LOG_INFO, "ixfs", "  [%u] \"%s\" (time=%u, block=%u)",
                   (uint64_t)i,
                   vol->snapshots[i].se_name,
                   (uint64_t)vol->snapshots[i].se_timestamp,
                   (uint64_t)vol->snapshots[i].se_root_block);
            count++;
        }
    }
    if (count == 0)
        klog(LOG_INFO, "ixfs", "  (none)");
    return (int)count;
}

/* Whether the volume carries any snapshot (a published table entry or
 * the superblock's count). */
int ixfs_has_snapshots(const struct ixfs_volume *vol)
{
    uint32_t i;

    if (vol->sb.s_snapshot_count != 0)
        return 1;
    for (i = 0; i < IXFS_MAX_SNAPSHOTS; i++)
        if (vol->snapshots[i].se_flags != 0)
            return 1;
    return 0;
}

/* Stat: report file metadata including sparse info */
int ixfs_stat(struct vfs_node *node, uint64_t *logical_size,
              uint32_t *actual_blocks)
{
    struct ixfs_vnode *v;
    if (!node || !node->fs_data) return -1;
    v = (struct ixfs_vnode *)node->fs_data;

    if (logical_size)
        *logical_size = v->inode.i_size;
    if (actual_blocks)
        *actual_blocks = ixfs_inode_alloc_blocks(&v->inode);
    return 0;
}

/* Snapshot create, restore and delete are refused (Q94). A snapshot needs
 * an ownership model this volume does not have yet: a block must carry its
 * live reference from allocation, a truncate or unlink must release only
 * that reference, the backup and its allocation must be durable before the
 * snapshot is published, and a restore must stage the whole table before
 * replacing it. Without them a snapshot protects nothing, so none is made;
 * the IXFS CoW and snapshot verification work owns the model, and a
 * volume that already carries one mounts read-only. */
static int ixfs_snapshot_refused(const char *op)
{
    klog(LOG_INFO, "ixfs", "IXFS snapshot %s refused: snapshots are not available yet", op);
    return -1;
}

int ixfs_snapshot_create(const char *name)
{
    (void)name;
    return ixfs_snapshot_refused("create");
}

int ixfs_snapshot_restore(const char *name)
{
    (void)name;
    return ixfs_snapshot_refused("restore");
}

int ixfs_snapshot_delete(const char *name)
{
    (void)name;
    return ixfs_snapshot_refused("delete");
}
