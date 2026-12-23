/* ============================================================================
 * ixfs_extent.c -- Extent-based block lookup and allocation
 * ============================================================================ */

#include "ixfs_internal.h"

/* Given a file block index, return the disk block number via extent search.
 * Extents with e_start == 0 represent holes (sparse regions). One that names a block past
 * any 32-bit number gives IXFS_NO_BLOCK, which is on no volume. */
uint32_t ixfs_get_block(struct ixfs_volume *vol, const struct ixfs_inode *inode, uint32_t index)
{
    uint32_t i;
    uint64_t file_offset = 0;
    uint32_t ec;

#ifdef KERNEL_TESTS
    if (vol)
        vol->test_block_lookups++;
#endif
    (void)vol;  /* not needed for inline extents */

    /* Inline files have no disk blocks -- data lives in i_extents[] */
    if (inode->i_extent_flags & IXFS_INLINE)
        return 0;

    ec = ixfs_extent_count_clamped(inode);  /* corrupt count must not over-read */

    for (i = 0; i < ec; i++) {
        uint32_t count = inode->i_extents[i].e_count;
        if (count == 0) continue;

        if (index < file_offset + count) {
            /* Block is within this extent */
            if (inode->i_extents[i].e_start == 0)
                return 0;  /* Hole extent: sparse region */
            if (inode->i_extents[i].e_start >= IXFS_NO_BLOCK ||
                index - file_offset >= IXFS_NO_BLOCK - inode->i_extents[i].e_start)
                return IXFS_NO_BLOCK;
            return (uint32_t)(inode->i_extents[i].e_start +
                              (index - file_offset));
        }
        file_offset += count;
    }

    /* TODO: check overflow extent block if IXFS_EXTENT_OVERFLOW set */
    return 0;  /* block not mapped */
}

/* Allocate a new disk block and add it to the inode's extent list.
 * Merges with the last extent if contiguous. Returns the disk block or 0. */
uint32_t ixfs_add_block_to_extent(struct ixfs_volume *vol,
                                          struct ixfs_inode *inode)
{
    uint32_t new_blk;
    uint32_t ec = ixfs_extent_count_clamped(inode);  /* corrupt count safe */
    uint32_t last_end;

    /* The block that goes on from the last extent, when it is free */
    if (ec > 0 && inode->i_extents[ec - 1].e_count > 0) {
        last_end = (uint32_t)(inode->i_extents[ec - 1].e_start +
                              inode->i_extents[ec - 1].e_count);
    } else {
        last_end = 0;
    }

    new_blk = ixfs_alloc_block_after(vol, last_end ? last_end - 1u : 0, 1u);
    if (new_blk == 0) return 0;

    /* Try to merge with the last extent (never with a hole: its start of 0
     * is not a block address) */
    if (ec > 0 && inode->i_extents[ec - 1].e_start != 0 && new_blk == last_end) {
        /* Contiguous -- extend the last extent */
        inode->i_extents[ec - 1].e_count++;
        inode->i_blocks++;
        return new_blk;
    }

    /* Need a new extent */
    if (ec < IXFS_INLINE_EXTENTS) {
        inode->i_extents[ec].e_start = (uint64_t)new_blk;
        inode->i_extents[ec].e_count = 1;
        inode->i_extent_count = ec + 1;
        inode->i_blocks++;
        return new_blk;
    }

    /* Out of inline extents: the block was never written, so the
     * reservation is cancelled with its stored checksum kept. */
    ixfs_free_block(vol, new_blk);
    return 0;
}

/* Free all blocks referenced by an inode's extents */
void ixfs_free_all_extents(struct ixfs_volume *vol,
                                   struct ixfs_inode *inode)
{
    uint32_t i, j;

    /* Inline files have no disk blocks -- just zero the data area */
    if (inode->i_extent_flags & IXFS_INLINE) {
        uint8_t *data = (uint8_t *)inode->i_extents;
        for (i = 0; i < IXFS_INLINE_MAX; i++)
            data[i] = 0;
        inode->i_extent_flags &= (uint8_t)~IXFS_INLINE;
        inode->i_extent_count = 0;
        inode->i_blocks = 0;
        inode->i_size = 0;
        return;
    }

    {
        uint32_t n = ixfs_extent_count_clamped(inode);  /* corrupt count safe */
        for (i = 0; i < n; i++) {
            uint64_t start = inode->i_extents[i].e_start;
            uint32_t count = inode->i_extents[i].e_count;
            /* A hole (start 0) owns no blocks; freeing from 0 would release
             * other files' blocks, as would a number past the volume, cut to 32 bits. */
            for (j = 0; start != 0 && start < vol->sb.s_total_blocks && j < count &&
                        start + j < vol->sb.s_total_blocks; j++) {
                ixfs_free_block(vol, (uint32_t)(start + j));
            }
            inode->i_extents[i].e_start = 0;
            inode->i_extents[i].e_count = 0;
        }
    }
    inode->i_extent_count = 0;
    inode->i_blocks = 0;
}

/* Blocks an extent-mapped inode owns on disk: its mapped extents, holes
 * (start 0) excluded. An inline inode owns none. */
uint32_t ixfs_inode_alloc_blocks(const struct ixfs_inode *inode)
{
    uint32_t i, n, total = 0;

    if (inode->i_extent_flags & IXFS_INLINE)
        return 0;
    n = ixfs_extent_count_clamped(inode);
    for (i = 0; i < n; i++)
        if (inode->i_extents[i].e_start != 0)
            total += inode->i_extents[i].e_count;
    return total;
}

/* Map logical block idx of an extent-mapped inode to physical block phys.
 * The extents cover logical blocks 0..L-1 in order (a start of 0 is a hole).
 * idx at or past L appends, with a hole for any gap; idx inside an extent
 * splits it into the part before, the one block and the part after, each
 * keeping its own mapping. Returns -1, with the inode unchanged, when the
 * result needs more than IXFS_INLINE_EXTENTS extents. i_blocks becomes L. */
int ixfs_extent_map(struct ixfs_inode *inode, uint32_t idx, uint32_t phys)
{
    struct ixfs_extent out[IXFS_INLINE_EXTENTS + 3];
    uint32_t ec = ixfs_extent_count_clamped(inode);
    uint32_t n = 0, i, off = 0, k;
    int placed = 0;

    if (phys == 0)
        return -1;
    for (i = 0; i < ec; i++) {
        struct ixfs_extent e = inode->i_extents[i];

        if (e.e_count == 0)
            continue;
        if (!placed && idx >= off && idx < off + e.e_count) {
            uint32_t pre = idx - off, post = e.e_count - pre - 1;

            if (pre) {
                out[n].e_start = e.e_start;
                out[n++].e_count = pre;
            }
            out[n].e_start = phys;
            out[n++].e_count = 1;
            if (post) {
                out[n].e_start = e.e_start ? e.e_start + pre + 1 : 0;
                out[n++].e_count = post;
            }
            placed = 1;
        } else {
            out[n++] = e;
        }
        off += e.e_count;   /* n stays at most ec + 2, inside out[] */
    }
    if (!placed) {
        if (idx > off) {
            out[n].e_start = 0;
            out[n++].e_count = idx - off;
        }
        out[n].e_start = phys;
        out[n++].e_count = 1;
        off = idx + 1;
    }
    /* Merge neighbours that continue each other (two holes, or two runs of
     * consecutive blocks). */
    for (i = 0, k = 0; i < n; i++) {
        if (k > 0 && ((out[k - 1].e_start == 0 && out[i].e_start == 0) ||
                      (out[k - 1].e_start != 0 &&
                       out[k - 1].e_start + out[k - 1].e_count == out[i].e_start)))
            out[k - 1].e_count += out[i].e_count;
        else
            out[k++] = out[i];
    }
    if (k > IXFS_INLINE_EXTENTS)
        return -1;
    for (i = 0; i < IXFS_INLINE_EXTENTS; i++) {
        inode->i_extents[i].e_start = (i < k) ? out[i].e_start : 0;
        inode->i_extents[i].e_count = (i < k) ? out[i].e_count : 0;
    }
    inode->i_extent_count = k;
    inode->i_blocks = off;
    return 0;
}
