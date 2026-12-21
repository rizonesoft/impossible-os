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

/* The bitmap block covering `block` is owed to the disk. */
void ixfs_bitmap_touch(struct ixfs_volume *vol, uint32_t block)
{
    uint32_t bi = block / IXFS_BLOCKS_PER_GROUP;

    if (bi < IXFS_MAX_BLOCK_GROUPS)
        vol->bitmap_dirty[bi / 32u] |= 1u << (bi % 32u);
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
        vol->groups[g].bg_next_free = end;     /* past the end: none is free */

        /* Count free blocks and find the first free block: only blocks the
         * allocator may hand out, never the metadata below s_data_start. */
        for (b = (start < vol->sb.s_data_start) ? vol->sb.s_data_start : start; b < end; b++) {
            if (!bitmap_test(vol->block_bitmap, b)) {
                vol->groups[g].bg_free++;
                if (b < vol->groups[g].bg_next_free)
                    vol->groups[g].bg_next_free = b;
            }
        }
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

/* Mark a free block used, in the bitmap and its group. */
static void ixfs_take_block(struct ixfs_volume *vol, uint32_t block)
{
    struct ixfs_block_group *bg = &vol->groups[block / IXFS_BLOCKS_PER_GROUP];

    bitmap_set(vol->block_bitmap, block);
    ixfs_bitmap_touch(vol, block);
    if (vol->refcount_table && block < vol->refcount_bytes)
        vol->refcount_table[block] = 1;     /* one owner, whatever count it had when it was freed */
    bg->bg_free--;
    vol->sb.s_free_blocks--;
    if (block == bg->bg_next_free)
        bg->bg_next_free = block + 1;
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
                ixfs_take_block(vol, b);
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
                    ixfs_take_block(vol, b);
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

/* Allocate the next block of a file whose block before it is AFTER (0: none), with WANT
 * still to come, itself included. An inode maps few runs, so the block that goes on
 * from AFTER is taken when it is free, and else the first of a run that holds them
 * all, or of the longest there is in the first IXFS_RUN_SCAN blocks looked at. A
 * group with none free is not looked through. */
uint32_t ixfs_alloc_block_after(struct ixfs_volume *vol, uint32_t after, uint32_t want)
{
    uint32_t total = vol->sb.s_total_blocks, g = vol->sb.s_data_start / IXFS_BLOCKS_PER_GROUP;
    uint32_t covered = vol->group_count * IXFS_BLOCKS_PER_GROUP, b, looked = 0, run = 0, best = 0, best_run = 0;

    if (total > covered)
        total = covered;
    if (after >= vol->sb.s_data_start && after + 1u < total && !bitmap_test(vol->block_bitmap, after + 1u)) {
        ixfs_take_block(vol, after + 1u);
        return after + 1u;
    }
    if (want <= 1u || g >= vol->group_count)
        return ixfs_alloc_block(vol);
    b = vol->groups[g].bg_next_free;
    if (b < vol->sb.s_data_start)
        b = vol->sb.s_data_start;
    for (; b < total && looked < IXFS_RUN_SCAN && best_run < want; b++) {
        if (vol->groups[b / IXFS_BLOCKS_PER_GROUP].bg_free == 0) {
            b |= IXFS_BLOCKS_PER_GROUP - 1u;    /* its last block */
            run = 0;
            continue;
        }
        looked++;
        run = bitmap_test(vol->block_bitmap, b) ? 0 : run + 1u;
        if (run > best_run) {
            best_run = run;
            best = b + 1u - run;
        }
    }
    if (best_run == 0)
        return ixfs_alloc_block(vol);
    ixfs_take_block(vol, best);
    return best;
}

/* Give a block back to the bitmap and its group. Its stored checksum stays:
 * the bytes did not change, so it is still the right one, and the next write
 * replaces it. Clearing it would let a crash put the cleared entry on the
 * disk before the folder that gave the block up, and a listing with no stored
 * checksum mounts read-only. */
void ixfs_free_block(struct ixfs_volume *vol, uint32_t block)
{
    uint32_t gi;

    if (block < vol->sb.s_data_start || block >= vol->sb.s_total_blocks)
        return;

    if (!bitmap_test(vol->block_bitmap, block))
        return;  /* already free */

    bitmap_clear(vol->block_bitmap, block);
    ixfs_bitmap_touch(vol, block);
    vol->sb.s_free_blocks++;

    /* Update the owning group */
    gi = block / IXFS_BLOCKS_PER_GROUP;
    if (gi < vol->group_count) {
        vol->groups[gi].bg_free++;
        /* Move hint back if this block is earlier */
        if (block < vol->groups[gi].bg_next_free)
            vol->groups[gi].bg_next_free = block;
    }
}

/* Every bitmap block is owed to the disk: a format rewrote it. */
void ixfs_bitmap_touch_all(struct ixfs_volume *vol)
{
    __builtin_memset(vol->bitmap_dirty, 0xFF, sizeof(vol->bitmap_dirty));
}

/* 1 when a bitmap block changed since its last write. A block past the map
 * (a bitmap larger than the groups need) is always written. */
static int ixfs_bitmap_owed(const struct ixfs_volume *vol, uint32_t bi)
{
    return bi >= IXFS_MAX_BLOCK_GROUPS || ((vol->bitmap_dirty[bi / 32u] >> (bi % 32u)) & 1u);
}

/* 1 when a flush has anything to write: a bitmap block, the superblock (its
 * journal number and checksum change with every transaction and are not a
 * change of their own), a cached block or a checksum block. */
int ixfs_owes_writes(const struct ixfs_volume *vol)
{
    struct ixfs_superblock was = vol->sb_written;
    uint32_t i;

    was.s_journal_seq = vol->sb.s_journal_seq;
    was.s_checksum = vol->sb.s_checksum;
    if (__builtin_memcmp(&was, &vol->sb, sizeof(was)) != 0)
        return 1;
    for (i = 0; i < vol->sb.s_bitmap_blocks; i++)
        if (ixfs_bitmap_owed(vol, i))
            return 1;
    for (i = 0; i < IXFS_CACHE_SIZE; i++)
        if (vol->cache[i].block != 0xFFFFFFFF && vol->cache[i].dirty)
            return 1;
    if (!vol->checksum_table)
        return 0;
    if (!vol->checksum_dirty)
        return 1;                       /* no map: every flush writes the table */
    for (i = 0; i < (vol->sb.s_checksum_blocks + 7u) / 8u; i++)
        if (vol->checksum_dirty[i] != 0)
            return 1;
    return 0;
}

/* Flush the changed bitmap blocks to disk */
int ixfs_flush_bitmap(struct ixfs_volume *vol)
{
    uint32_t i;
    for (i = 0; i < vol->sb.s_bitmap_blocks; i++) {
        uint32_t offset = i * IXFS_BLOCK_SIZE;
        uint32_t remaining = vol->bitmap_bytes - offset;
        uint32_t j;

        if (!ixfs_bitmap_owed(vol, i))
            continue;
        if (remaining > IXFS_BLOCK_SIZE)
            remaining = IXFS_BLOCK_SIZE;

        /* Copy bitmap chunk to buffer, zero-pad */
        for (j = 0; j < remaining; j++)
            vol->blk_buf[j] = vol->block_bitmap[offset + j];
        for (; j < IXFS_BLOCK_SIZE; j++)
            vol->blk_buf[j] = 0;

        if (ixfs_write_block(vol, vol->sb.s_bitmap_start + i, vol->blk_buf) != 0)
            return -1;
        if (i < IXFS_MAX_BLOCK_GROUPS)
            vol->bitmap_dirty[i / 32u] &= ~(1u << (i % 32u));   /* the cache owes it now */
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
    vol->sb_written = vol->sb;

    return ixfs_cache_flush(vol);  /* the superblock must reach disk */
}
