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

/* A block the allocator may hand out. One the last commit calls used is not,
 * though it was freed since: a crash brings that commit back, and the file
 * that owned the block with it. */
static int ixfs_block_free(const struct ixfs_volume *vol, uint32_t block)
{
    return !bitmap_test(vol->block_bitmap, block) && !(vol->j.on && bitmap_test(vol->j.committed, block));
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
    vol->j.pending = 0;

    for (g = 0; g < vol->group_count; g++) {
        uint32_t start = g * IXFS_BLOCKS_PER_GROUP;
        uint32_t end = start + IXFS_BLOCKS_PER_GROUP;
        if (end > total) end = total;

        vol->groups[g].bg_start = start;
        vol->groups[g].bg_count = end - start;
        vol->groups[g].bg_free = 0;
        vol->groups[g].bg_next_free = end;     /* past the end: none is free */
        vol->j.group_pending[g] = 0;

        /* Count free blocks and find the first free block: only blocks the
         * allocator may hand out, never the metadata below s_data_start. One
         * the last commit calls used is free only after the next. */
        for (b = (start < vol->sb.s_data_start) ? vol->sb.s_data_start : start; b < end; b++) {
            if (bitmap_test(vol->block_bitmap, b))
                continue;
            if (vol->j.on && bitmap_test(vol->j.committed, b)) {
                if (vol->j.group_pending[g]++ == 0)
                    vol->j.group_first[g] = b;
                vol->j.pending++;
            } else {
                vol->groups[g].bg_free++;
                if (b < vol->groups[g].bg_next_free)
                    vol->groups[g].bg_next_free = b;
            }
        }
    }
}

/* After a commit: what was freed before it can be handed out. */
void ixfs_groups_settle(struct ixfs_volume *vol)
{
    uint32_t g;

    for (g = 0; vol->j.pending != 0 && g < vol->group_count; g++) {
        if (vol->j.group_pending[g] == 0)
            continue;
        vol->groups[g].bg_free += vol->j.group_pending[g];
        vol->j.group_pending[g] = 0;
        if (vol->j.group_first[g] < vol->groups[g].bg_next_free)
            vol->groups[g].bg_next_free = vol->j.group_first[g];
    }
    vol->j.pending = 0;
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
        free_blocks += (uint64_t)vol->groups[g].bg_free + vol->j.group_pending[g];
    }
    if (covered != vol->sb.s_total_blocks || free_blocks > covered)
        return -1;
    *out = free_blocks;
    return 0;
}

/* An operation allocates no more than it can give back. */
static int ixfs_op_full(const struct ixfs_volume *vol)
{
    return vol->j.op_active && vol->j.op_nalloc >= IXFS_OP_BLOCKS;
}

/* Mark a free block used, in the bitmap and its group. */
static void ixfs_take_block(struct ixfs_volume *vol, uint32_t block)
{
    struct ixfs_block_group *bg = &vol->groups[block / IXFS_BLOCKS_PER_GROUP];

    bitmap_set(vol->block_bitmap, block);
    ixfs_bitmap_touch(vol, block);
    ixfs_journal_drop(vol, block);
    if (vol->j.op_active)
        vol->j.op_alloc[vol->j.op_nalloc++] = block;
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

    if (vol->sb.s_free_blocks == 0 || ixfs_op_full(vol))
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
            if (ixfs_block_free(vol, b)) {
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
                if (ixfs_block_free(vol, b)) {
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
    if (ixfs_op_full(vol))
        return 0;
    if (after >= vol->sb.s_data_start && after + 1u < total && ixfs_block_free(vol, after + 1u)) {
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
        run = ixfs_block_free(vol, b) ? run + 1u : 0;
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

/* Give a block back to the bitmap and its group: at once when the last commit
 * did not call it used, else with the next one. Its stored checksum stays, as
 * its bytes do; the next write replaces both. */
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

    gi = block / IXFS_BLOCKS_PER_GROUP;
    if (vol->j.op_active)
        ixfs_op_gave_back(vol, block);
    if (gi < vol->group_count && vol->j.on && bitmap_test(vol->j.committed, block)) {
        if (vol->j.group_pending[gi]++ == 0 || block < vol->j.group_first[gi])
            vol->j.group_first[gi] = block;
        vol->j.pending++;
        return;
    }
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

/* 1 when a commit has anything to write: a block of the transaction or the
 * bitmap, new data in the cache, a checksum, or a count in the superblock (its
 * transaction number and checksums are no change of their own). */
int ixfs_owes_writes(const struct ixfs_volume *vol)
{
    struct ixfs_superblock was = vol->sb_written;
    uint32_t i;

    was.s_journal_seq = vol->sb.s_journal_seq;
    was.s_checksum = vol->sb.s_checksum;
    was.s_table_crc = vol->sb.s_table_crc;
    if (vol->j.nused != 0 || vol->checksum_ndirty != 0 || __builtin_memcmp(&was, &vol->sb, sizeof(was)) != 0)
        return 1;
    for (i = 0; i < sizeof(vol->bitmap_dirty) / sizeof(vol->bitmap_dirty[0]); i++)
        if (vol->bitmap_dirty[i] != 0)
            return 1;
    for (i = 0; i < IXFS_CACHE_SIZE; i++)
        if (vol->cache[i].block != 0xFFFFFFFF && vol->cache[i].dirty)
            return 1;
    return 0;
}

/* Bitmap block `bi` as it goes on the disk, zeros past the volume's end. */
void ixfs_bitmap_image(const struct ixfs_volume *vol, uint32_t bi, uint8_t *buf)
{
    const uint64_t at = (uint64_t)bi * IXFS_BLOCK_SIZE;
    uint64_t n = at < vol->bitmap_bytes ? vol->bitmap_bytes - at : 0;

    if (n > IXFS_BLOCK_SIZE)
        n = IXFS_BLOCK_SIZE;
    __builtin_memset(buf, 0, IXFS_BLOCK_SIZE);
    __builtin_memcpy(buf, vol->block_bitmap + at, n);
}
