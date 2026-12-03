/* ============================================================================
 * ixfs_cow.c -- Copy-on-Write, refcounts, snapshots, and stat
 * ============================================================================ */

#include "ixfs_internal.h"

/* Initialize refcount table (all blocks start at refcount 1 if allocated, 0 if free) */
int ixfs_refcount_init(struct ixfs_volume *vol)
{
    uint32_t i;

    vol->refcount_bytes = vol->sb.s_total_blocks;
    vol->refcount_table = (uint8_t *)kmalloc(vol->refcount_bytes);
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
    vol->refcount_table = (uint8_t *)kmalloc(vol->refcount_bytes);
    if (!vol->refcount_table) { kfree(tmp); return -1; }

    for (i = 0; i < IXFS_REFCOUNT_BLOCKS; i++) {
        if (ixfs_read_block(vol, base + i, tmp) != 0) {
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
        if (volumes[vi].in_use)
            return &volumes[vi];
    }
    return (struct ixfs_volume *)0;
}

/* Create a snapshot: save inode table + increment all block refcounts */
static int ixfs_snapshot_create_held(const char *name)
{
    struct ixfs_volume *vol = ixfs_get_active_volume();
    uint32_t i, si;
    uint32_t saved_block;
    uint8_t *buf;

    if (!vol || vol->read_only || !vol->refcount_table) return -1;

    /* Find free snapshot slot */
    si = IXFS_MAX_SNAPSHOTS;
    for (i = 0; i < IXFS_MAX_SNAPSHOTS; i++) {
        if (vol->snapshots[i].se_flags == 0) {
            si = i;
            break;
        }
    }
    if (si == IXFS_MAX_SNAPSHOTS) {
        klog(LOG_ERROR, "ixfs", "IXFS snapshot: no free slot (max %u)",
               (uint64_t)IXFS_MAX_SNAPSHOTS);
        return -1;
    }

    /* Reserve the whole inode-table backup as one run, so no block of it
     * can hold or later receive file data; the snapshot is published only
     * after every block is copied. */
    saved_block = ixfs_alloc_run(vol, vol->sb.s_inode_blocks);
    if (saved_block == 0) {
        klog(LOG_ERROR, "ixfs", "IXFS snapshot: no free run of %u blocks for the inode backup",
             (uint64_t)vol->sb.s_inode_blocks);
        return -1;
    }

    buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!buf) {
        for (i = 0; i < vol->sb.s_inode_blocks; i++)
            ixfs_free_block(vol, saved_block + i);
        return -1;
    }
    for (i = 0; i < vol->sb.s_inode_blocks; i++) {
        if (ixfs_read_block(vol, vol->sb.s_inode_start + i, buf) != 0 ||
            ixfs_write_block(vol, saved_block + i, buf) != 0) {
            uint32_t k;

            kfree(buf);
            for (k = 0; k < vol->sb.s_inode_blocks; k++)
                ixfs_free_block(vol, saved_block + k);
            klog(LOG_ERROR, "ixfs", "IXFS snapshot: inode table copy failed");
            return -1;
        }
    }
    kfree(buf);

    /* Increment refcount for all allocated data blocks */
    for (i = vol->sb.s_data_start; i < vol->sb.s_total_blocks; i++) {
        if (bitmap_test(vol->block_bitmap, i)) {
            if (i < vol->refcount_bytes && vol->refcount_table[i] < 255)
                vol->refcount_table[i]++;
        }
    }

    /* Fill snapshot entry */
    ixfs_strcpy(vol->snapshots[si].se_name, name, IXFS_SNAP_NAME_LEN);
    vol->snapshots[si].se_timestamp = (uint32_t)uptime();
    vol->snapshots[si].se_root_block = saved_block;
    vol->snapshots[si].se_inode_blocks = vol->sb.s_inode_blocks;
    vol->snapshots[si].se_flags = 1;
    vol->sb.s_snapshot_count++;

    /* Flush to disk */
    ixfs_snapshot_flush(vol);
    ixfs_refcount_flush(vol);
    ixfs_flush_superblock(vol);

    klog(LOG_DEBUG, "ixfs", "IXFS snapshot \"%s\" created (slot %u, block %u)",
           name, (uint64_t)si, (uint64_t)saved_block);
    return 0;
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

/* Restore a snapshot: swap current inode table with saved copy */
static int ixfs_snapshot_restore_held(const char *name)
{
    struct ixfs_volume *vol = ixfs_get_active_volume();
    uint32_t i, si;
    uint8_t *buf;

    if (!vol || vol->read_only) return -1;

    /* Find the named snapshot */
    si = IXFS_MAX_SNAPSHOTS;
    for (i = 0; i < IXFS_MAX_SNAPSHOTS; i++) {
        if (vol->snapshots[i].se_flags != 0) {
            uint32_t j;
            int match = 1;
            for (j = 0; j < IXFS_SNAP_NAME_LEN; j++) {
                if (vol->snapshots[i].se_name[j] != name[j]) {
                    match = 0;
                    break;
                }
                if (name[j] == '\0') break;
            }
            if (match) { si = i; break; }
        }
    }
    if (si == IXFS_MAX_SNAPSHOTS) {
        klog(LOG_ERROR, "ixfs", "IXFS snapshot \"%s\" not found", name);
        return -1;
    }

    buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!buf) return -1;

    /* Restore: copy saved inode table back to active location */
    for (i = 0; i < vol->snapshots[si].se_inode_blocks; i++) {
        if (ixfs_read_block(vol, vol->snapshots[si].se_root_block + i, buf) == 0) {
            ixfs_write_block(vol, vol->sb.s_inode_start + i, buf);
        }
    }
    kfree(buf);

    /* Flush changes */
    ixfs_cache_flush(vol);

    /* Reload vnodes from disk so in-memory state matches */
    for (i = 0; i < vol->vnode_count; i++) {
        ixfs_read_inode(vol, vol->vnodes[i].ino, &vol->vnodes[i].inode);
        vol->vnodes[i].node.size = vol->vnodes[i].inode.i_size;
    }

    klog(LOG_DEBUG, "ixfs", "IXFS snapshot \"%s\" restored", name);
    return 0;
}

/* Delete a snapshot: decrement refcounts, free unreferenced blocks */
static int ixfs_snapshot_delete_held(const char *name)
{
    struct ixfs_volume *vol = ixfs_get_active_volume();
    uint32_t i, si;

    if (!vol || vol->read_only || !vol->refcount_table) return -1;

    /* Find the named snapshot */
    si = IXFS_MAX_SNAPSHOTS;
    for (i = 0; i < IXFS_MAX_SNAPSHOTS; i++) {
        if (vol->snapshots[i].se_flags != 0) {
            uint32_t j;
            int match = 1;
            for (j = 0; j < IXFS_SNAP_NAME_LEN; j++) {
                if (vol->snapshots[i].se_name[j] != name[j]) {
                    match = 0;
                    break;
                }
                if (name[j] == '\0') break;
            }
            if (match) { si = i; break; }
        }
    }
    if (si == IXFS_MAX_SNAPSHOTS) {
        klog(LOG_ERROR, "ixfs", "IXFS snapshot \"%s\" not found", name);
        return -1;
    }

    /* Decrement refcount for all allocated data blocks */
    for (i = vol->sb.s_data_start; i < vol->sb.s_total_blocks; i++) {
        if (i < vol->refcount_bytes && vol->refcount_table[i] > 1)
            vol->refcount_table[i]--;
    }

    /* Free the saved inode table block(s) */
    for (i = 0; i < vol->snapshots[si].se_inode_blocks; i++)
        ixfs_free_block(vol, vol->snapshots[si].se_root_block + i);

    /* Clear snapshot entry */
    {
        uint8_t *p = (uint8_t *)&vol->snapshots[si];
        for (i = 0; i < sizeof(struct ixfs_snapshot_entry); i++)
            p[i] = 0;
    }
    if (vol->sb.s_snapshot_count > 0)
        vol->sb.s_snapshot_count--;

    /* Flush changes */
    ixfs_snapshot_flush(vol);
    ixfs_refcount_flush(vol);
    ixfs_flush_superblock(vol);

    klog(LOG_DEBUG, "ixfs", "IXFS snapshot \"%s\" deleted", name);
    return 0;
}

/* Stat: report file metadata including sparse info */
int ixfs_stat(struct vfs_node *node, uint32_t *logical_size,
              uint32_t *actual_blocks)
{
    struct ixfs_vnode *v;
    if (!node || !node->fs_data) return -1;
    v = (struct ixfs_vnode *)node->fs_data;

    if (logical_size)
        *logical_size = v->inode.i_size;
    if (actual_blocks)
        *actual_blocks = v->inode.i_blocks;
    return 0;
}

/* Under the volume lock, as every VFS operation is (ixfs_internal.h). */
int ixfs_snapshot_create(const char *name)
{
    struct ixfs_volume *vol = ixfs_get_active_volume();
    int rc;

    if (!vol)
        return -1;
    mutex_lock(&vol->lock);
    rc = ixfs_snapshot_create_held(name);
    mutex_unlock(&vol->lock);
    return rc;
}

/* Under the volume lock, as every VFS operation is (ixfs_internal.h). */
int ixfs_snapshot_restore(const char *name)
{
    struct ixfs_volume *vol = ixfs_get_active_volume();
    int rc;

    if (!vol)
        return -1;
    mutex_lock(&vol->lock);
    rc = ixfs_snapshot_restore_held(name);
    mutex_unlock(&vol->lock);
    return rc;
}

/* Under the volume lock, as every VFS operation is (ixfs_internal.h). */
int ixfs_snapshot_delete(const char *name)
{
    struct ixfs_volume *vol = ixfs_get_active_volume();
    int rc;

    if (!vol)
        return -1;
    mutex_lock(&vol->lock);
    rc = ixfs_snapshot_delete_held(name);
    mutex_unlock(&vol->lock);
    return rc;
}
