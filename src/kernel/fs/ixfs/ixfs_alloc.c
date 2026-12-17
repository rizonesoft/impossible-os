/* ============================================================================
 * ixfs_alloc.c -- Bitmap operations, block groups, alloc/free, flush
 * ============================================================================ */

#include "ixfs_internal.h"

/* --- Internal: bitmap operations --- */

void bitmap_set(uint8_t *bmap, uint32_t bit)
{
    bmap[bit / 8] |= (uint8_t)(1 << (bit % 8));
}

void bitmap_clear(uint8_t *bmap, uint32_t bit)
{
    bmap[bit / 8] &= (uint8_t)~(1 << (bit % 8));
}

int bitmap_test(const uint8_t *bmap, uint32_t bit)
{
    return (bmap[bit / 8] >> (bit % 8)) & 1;
}

/* --- Block group state (in-memory only) --- */

/* Initialize block group descriptors from the bitmap.
 * Must be called after the bitmap is loaded into memory. */
void ixfs_init_groups(struct ixfs_volume *vol)
{
    uint32_t g, b;
    uint32_t total = vol->sb.s_total_blocks;

    vol->group_count = (total + IXFS_BLOCKS_PER_GROUP - 1) / IXFS_BLOCKS_PER_GROUP;
    if (vol->group_count > IXFS_MAX_BLOCK_GROUPS)
        vol->group_count = IXFS_MAX_BLOCK_GROUPS;

    for (g = 0; g < vol->group_count; g++) {
        uint32_t start = g * IXFS_BLOCKS_PER_GROUP;
        uint32_t end = start + IXFS_BLOCKS_PER_GROUP;
        if (end > total) end = total;

        vol->groups[g].bg_start = start;
        vol->groups[g].bg_count = end - start;
        vol->groups[g].bg_free = 0;
        vol->groups[g].bg_next_free = start;

        /* Count free blocks and find the first free block: only blocks the
         * allocator may hand out, never the metadata below s_data_start. */
        for (b = (start < vol->sb.s_data_start) ? vol->sb.s_data_start : start; b < end; b++) {
            if (!bitmap_test(vol->block_bitmap, b)) {
                vol->groups[g].bg_free++;
                if (vol->groups[g].bg_next_free == start ||
                    b < vol->groups[g].bg_next_free)
                    vol->groups[g].bg_next_free = b;
            }
        }

        /* If no free blocks, set hint past end */
        if (vol->groups[g].bg_free == 0)
            vol->groups[g].bg_next_free = end;
    }
}

/* The free blocks the bitmap holds, through the group counts built from it and
 * kept by allocation and free: 0 with *out, -1 when the groups do not cover the
 * volume (more than IXFS_MAX_BLOCK_GROUPS of them). */
int ixfs_groups_free(const struct ixfs_volume *vol, uint64_t *out)
{
    uint64_t covered = 0, free_blocks = 0;
    uint32_t g;

    for (g = 0; g < vol->group_count; g++) {
        covered += vol->groups[g].bg_count;
        free_blocks += vol->groups[g].bg_free;
    }
    if (covered != vol->sb.s_total_blocks || free_blocks > covered)
        return -1;
    *out = free_blocks;
    return 0;
}

/* Allocate a block, preferring the given block group index for locality.
 * Pass preferred_group = 0xFFFFFFFF to allocate from any group.
 * Returns block number or 0 on failure.
 * NEVER allocates blocks below s_data_start (metadata area). */
uint32_t ixfs_alloc_block_near(struct ixfs_volume *vol, uint32_t preferred_group)
{
    uint32_t tries;
    uint32_t start_group;
    uint32_t data_floor = vol->sb.s_data_start;

    if (vol->sb.s_free_blocks == 0)
        return 0;

    /* Determine starting group */
    start_group = (preferred_group < vol->group_count) ? preferred_group : 0;

    /* Try each group, starting from the preferred one */
    for (tries = 0; tries < vol->group_count; tries++) {
        uint32_t gi = (start_group + tries) % vol->group_count;
        struct ixfs_block_group *bg = &vol->groups[gi];
        uint32_t b, end;

        if (bg->bg_free == 0)
            continue;

        /* Start from the hint, wrap around within the group */
        end = bg->bg_start + bg->bg_count;
        b = bg->bg_next_free;
        if (b < bg->bg_start || b >= end)
            b = bg->bg_start;

        /* Never allocate below s_data_start (metadata area) */
        if (b < data_floor)
            b = data_floor;

        /* Scan from hint to end of group */
        for (; b < end; b++) {
            if (!bitmap_test(vol->block_bitmap, b)) {
                bitmap_set(vol->block_bitmap, b);
                bg->bg_free--;
                vol->sb.s_free_blocks--;
                /* Advance hint to next block */
                bg->bg_next_free = b + 1;
                return b;
            }
        }

        /* Wrap: scan from group start (or data_floor) to hint */
        {
            uint32_t wrap_start = (bg->bg_start < data_floor)
                                ? data_floor : bg->bg_start;
            for (b = wrap_start; b < bg->bg_next_free && b < end; b++) {
                if (!bitmap_test(vol->block_bitmap, b)) {
                    bitmap_set(vol->block_bitmap, b);
                    bg->bg_free--;
                    vol->sb.s_free_blocks--;
                    bg->bg_next_free = b + 1;
                    return b;
                }
            }
        }

        /* Shouldn't reach here if bg_free > 0, but mark full just in case */
        bg->bg_free = 0;
        bg->bg_next_free = end;
    }

    return 0;  /* no free blocks */
}

/* Convenience: allocate from any group (no locality preference) */
uint32_t ixfs_alloc_block(struct ixfs_volume *vol)
{
    /* Default: prefer group 0 (where data starts), fallback to any */
    uint32_t data_group = vol->sb.s_data_start / IXFS_BLOCKS_PER_GROUP;
    return ixfs_alloc_block_near(vol, data_group);
}

/* Give a block back to the bitmap and its group. A block that held data
 * has its stored checksum cleared; a reservation cancelled before anything
 * was written to it keeps the checksum it had, which is still the right one
 * when a damaged bitmap handed out a block in use. */
static void ixfs_release_block(struct ixfs_volume *vol, uint32_t block, int written)
{
    uint32_t gi;

    if (block < vol->sb.s_data_start || block >= vol->sb.s_total_blocks)
        return;

    if (!bitmap_test(vol->block_bitmap, block))
        return;  /* already free */

    bitmap_clear(vol->block_bitmap, block);
    vol->sb.s_free_blocks++;

    /* Clear the stored block checksum so a future read of this block --
     * before it is re-allocated and re-written -- does not warn with
     * a stale checksum. ixfs_checksum_verify() short-circuits on
     * stored == 0 (treat as uninitialized), which matches the
     * post-format and never-written cases too. */
    if (written && vol->checksum_table && block < vol->checksum_count)
        ixfs_checksum_set(vol, block, 0u);

    /* Update the owning group */
    gi = block / IXFS_BLOCKS_PER_GROUP;
    if (gi < vol->group_count) {
        vol->groups[gi].bg_free++;
        /* Move hint back if this block is earlier */
        if (block < vol->groups[gi].bg_next_free)
            vol->groups[gi].bg_next_free = block;
    }
}

/* Free a block that held data back to the bitmap and its group. */
void ixfs_free_block(struct ixfs_volume *vol, uint32_t block)
{
    ixfs_release_block(vol, block, 1);
}

/* Cancel a block allocated but never written. */
void ixfs_cancel_block(struct ixfs_volume *vol, uint32_t block)
{
    ixfs_release_block(vol, block, 0);
}

/* Flush bitmap to disk */
int ixfs_flush_bitmap(struct ixfs_volume *vol)
{
    uint32_t i;
    for (i = 0; i < vol->sb.s_bitmap_blocks; i++) {
        uint32_t offset = i * IXFS_BLOCK_SIZE;
        uint32_t remaining = vol->bitmap_bytes - offset;
        uint32_t j;

        if (remaining > IXFS_BLOCK_SIZE)
            remaining = IXFS_BLOCK_SIZE;

        /* Copy bitmap chunk to buffer, zero-pad */
        for (j = 0; j < remaining; j++)
            vol->blk_buf[j] = vol->block_bitmap[offset + j];
        for (; j < IXFS_BLOCK_SIZE; j++)
            vol->blk_buf[j] = 0;

        if (ixfs_write_block(vol, vol->sb.s_bitmap_start + i, vol->blk_buf) != 0)
            return -1;
    }
    return ixfs_cache_flush(vol);  /* the bitmap blocks must reach disk */
}

/* Flush superblock to disk */
int ixfs_flush_superblock(struct ixfs_volume *vol)
{
    uint32_t i;
    uint8_t *sp = (uint8_t *)&vol->sb;

    /* Recompute superblock self-checksum before writing */
    vol->sb.s_checksum = 0;
    vol->sb.s_checksum = ixfs_crc32c(&vol->sb, 112);

    /* Zero the buffer, copy superblock into it */
    for (i = 0; i < IXFS_BLOCK_SIZE; i++)
        vol->blk_buf[i] = 0;
    for (i = 0; i < sizeof(struct ixfs_superblock); i++)
        vol->blk_buf[i] = sp[i];

    if (ixfs_write_block(vol, 0, vol->blk_buf) != 0)
        return -1;

    return ixfs_cache_flush(vol);  /* the superblock must reach disk */
}
