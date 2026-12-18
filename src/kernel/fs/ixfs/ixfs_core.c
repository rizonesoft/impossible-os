/* ============================================================================
 * ixfs_core.c -- String helpers, raw disk I/O, and buffer cache
 * ============================================================================ */

#include "ixfs_internal.h"
#include "kernel/kchecksum.h"

/* --- Internal: string helpers --- */

void ixfs_strcpy(char *dst, const char *src, uint32_t max)
{
    uint32_t i;
    for (i = 0; i < max - 1 && src[i]; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

int ixfs_strcmp(const char *a, const char *b)
{
    /* Case-insensitive compare (matches VFS uppercase fold in walk_path) */
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? *a + 32 : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? *b + 32 : *b;
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == *b;
}

/* --- Raw disk I/O (low-level, used by cache layer only) --- */

/* Read a single IXFS block (IXFS_BLOCK_SIZE bytes) directly from disk, in
 * the device's own sectors: 8 on 512-byte media, 1 on 4 KiB media. */
int ixfs_disk_read(struct ixfs_volume *vol, uint32_t block, void *buf)
{
    uint32_t spb = IXFS_DEV_SECTORS_PER_BLK(vol->dev);

    if (spb == 0)
        return -1;
    return blkdev_read(vol->dev, (uint64_t)block * spb, spb, buf);
}

/* Write a single IXFS block directly to disk, in the device's own sectors. */
int ixfs_disk_write(struct ixfs_volume *vol, uint32_t block, const void *buf)
{
    uint32_t spb = IXFS_DEV_SECTORS_PER_BLK(vol->dev);

    /* A read-only volume writes nothing, from the cache or from a repair:
     * one made read-only by a failed mount repair must not finish it later
     * from a dirty block or checksum. */
    if (spb == 0 || vol->read_only)
        return -1;
    return blkdev_write(vol->dev, (uint64_t)block * spb, spb, buf);
}

/* The volume stops writing, after a write that failed: read-only first, so
 * nothing owed is written later, then every cached block is marked clean and
 * the checksum table owes nothing. What the cache holds still reads (the
 * volume as it was acknowledged); an evicted block is dropped, never written,
 * so a read past the cache misses to the disk and never waits on a block that
 * can no longer be written. What already landed is a prefix the next mount
 * checks (Q166), as a journal abort leaves it on other systems. */
void ixfs_enter_read_only(struct ixfs_volume *vol)
{
    uint32_t i;

    vol->read_only = 1;
    vol->tables_incomplete = 1;   /* memory holds what the failed write meant to store */
    vol->writes_lost = 1;         /* and a later flush must not report it stored */
    for (i = 0; i < IXFS_CACHE_SIZE; i++)
        vol->cache[i].dirty = 0;
    if (vol->checksum_dirty)
        __builtin_memset(vol->checksum_dirty, 0, (vol->sb.s_checksum_blocks + 7u) / 8u);
}

/* --- Buffer cache (LRU, write-back) --- */

/* Initialize the cache (call on format/mount) */
void ixfs_cache_init(struct ixfs_volume *vol)
{
    uint32_t i;
    for (i = 0; i < IXFS_CACHE_SIZE; i++) {
        vol->cache[i].block = 0xFFFFFFFF;
        vol->cache[i].dirty = 0;
        vol->cache[i].lru_tick = 0;
    }
    vol->cache_tick = 0;
}

/* Find a cache entry for the given block, or NULL on miss */
struct ixfs_cache_entry *ixfs_cache_find(struct ixfs_volume *vol, uint32_t block)
{
    uint32_t i;
    for (i = 0; i < IXFS_CACHE_SIZE; i++) {
        if (vol->cache[i].block == block) {
            vol->cache[i].lru_tick = ++vol->cache_tick;
            return &vol->cache[i];
        }
    }
    return (struct ixfs_cache_entry *)0;
}

/* Find the LRU (least recently used) entry for eviction */
struct ixfs_cache_entry *ixfs_cache_lru(struct ixfs_volume *vol)
{
    uint32_t i;
    uint32_t min_tick = 0xFFFFFFFF;
    uint32_t min_idx = 0;

    /* Prefer an empty slot */
    for (i = 0; i < IXFS_CACHE_SIZE; i++) {
        if (vol->cache[i].block == 0xFFFFFFFF)
            return &vol->cache[i];
    }

    /* Otherwise evict the least recently used */
    for (i = 0; i < IXFS_CACHE_SIZE; i++) {
        if (vol->cache[i].lru_tick < min_tick) {
            min_tick = vol->cache[i].lru_tick;
            min_idx = i;
        }
    }
    return &vol->cache[min_idx];
}

/* Flush all dirty cache entries to disk */
int ixfs_cache_flush(struct ixfs_volume *vol)
{
    uint32_t i;
    int err = 0;
    /* The flush stops at its first failed write: what reached the disk is a
     * prefix of what was owed, and nothing written after a failure (a later
     * block, or the checksums of blocks that did not land) can make a
     * half-done change look done. The rest stays dirty for the next flush. */
    for (i = 0; i < IXFS_CACHE_SIZE; i++) {
        if (vol->cache[i].block != 0xFFFFFFFF && vol->cache[i].dirty) {
            if (ixfs_disk_write(vol, vol->cache[i].block, vol->cache[i].data) != 0)
                return -1;
            vol->cache[i].dirty = 0;
        }
    }
    /* Then the checksum-table blocks those writes changed; a failure there
     * is a failed flush, not a stale table reported as success. */
    if (vol->checksum_table && ixfs_checksum_flush(vol) != 0)
        err = -1;
    return err;
}

/* The flush, then the device's own cache: what was written is on the medium,
 * checksums too, before anything written after it. */
int ixfs_cache_flush_sync(struct ixfs_volume *vol)
{
    return ixfs_cache_flush(vol) == 0 && blkdev_sync(vol->dev) == 0 ? 0 : -1;
}

/* --- Cached block I/O (used by all ixfs code) --- */

/* Read a block via the cache. Returns 0 on success. */
int ixfs_read_block(struct ixfs_volume *vol, uint32_t block, void *buf)
{
    struct ixfs_cache_entry *ce;
    uint32_t i;

#ifdef KERNEL_TESTS
    vol->test_block_reads++;
#endif
    /* Cache hit */
    ce = ixfs_cache_find(vol, block);
    if (ce) {
        uint8_t *dst = (uint8_t *)buf;
        const uint8_t *src = ce->data;
        for (i = 0; i < IXFS_BLOCK_SIZE; i++)
            dst[i] = src[i];
        return 0;
    }

    /* Cache miss -- find slot (evict LRU if needed) */
    ce = ixfs_cache_lru(vol);

    /* Flush dirty evictee. A failed write keeps the entry dirty and the
     * slot unused: an acknowledged change is never dropped from the cache. */
    if (ce->block != 0xFFFFFFFF && ce->dirty) {
        if (ixfs_disk_write(vol, ce->block, ce->data) != 0)
            return -1;
        ce->dirty = 0;
    }

    /* The slot stops naming its old block before the read overwrites it: a
     * device can copy part of a block and then fail, and the old name on
     * those bytes would serve them as that block. The new name goes on only
     * after the whole block arrived. */
    ce->block = 0xFFFFFFFF;
    if (ixfs_disk_read(vol, block, ce->data) != 0)
        return -1;

    ce->block = block;
    ce->dirty = 0;
    ce->lru_tick = ++vol->cache_tick;

    /* Verify checksum on data just read from disk */
    ixfs_checksum_verify(vol, block, ce->data);

    /* Copy to caller's buffer */
    {
        uint8_t *dst = (uint8_t *)buf;
        const uint8_t *src = ce->data;
        for (i = 0; i < IXFS_BLOCK_SIZE; i++)
            dst[i] = src[i];
    }
    return 0;
}

/* Write a block via the cache (deferred -- only marks dirty). */
int ixfs_write_block(struct ixfs_volume *vol, uint32_t block, const void *buf)
{
    struct ixfs_cache_entry *ce;
    uint32_t i;
    const uint8_t *src = (const uint8_t *)buf;

    /* A read-only volume (v1 format, or a device without a write path such
     * as a partition published from a stale GPT copy) takes no change into
     * the cache, where it would look written and be lost. */
    if (vol->read_only)
        return -1;
#ifdef KERNEL_TESTS
    if (vol->test_write_fail_in != 0 && --vol->test_write_fail_in == 0) {
        if (vol->test_write_fail_sticky)
            vol->test_write_fail_in = 1;
        return -1;
    }
#endif

    /* Check if already cached */
    ce = ixfs_cache_find(vol, block);
    if (!ce) {
        /* Not cached -- get a slot; a dirty evictee that cannot be written
         * stays cached and the new write is refused. */
        ce = ixfs_cache_lru(vol);
        if (ce->block != 0xFFFFFFFF && ce->dirty) {
            if (ixfs_disk_write(vol, ce->block, ce->data) != 0)
                return -1;
            ce->dirty = 0;
        }
        ce->block = block;
    }

    /* Copy data and mark dirty */
    for (i = 0; i < IXFS_BLOCK_SIZE; i++)
        ce->data[i] = src[i];
    ce->dirty = 1;
    ce->lru_tick = ++vol->cache_tick;

    /* Update checksum for this block */
    ixfs_checksum_update(vol, block, buf);

    return 0;
}

/* Zero a block (via cache -- deferred to disk) */
int ixfs_zero_block(struct ixfs_volume *vol, uint32_t block)
{
    uint32_t i;
    for (i = 0; i < IXFS_BLOCK_SIZE; i++)
        vol->blk_buf[i] = 0;
    return ixfs_write_block(vol, block, vol->blk_buf);
}

/* --- CRC32C (Castagnoli) -- delegates to the shared kernel checksum layer
 * (kcrc32c), which selects the SSE4.2 hardware path when uniformly available
 * and is byte-identical to the former bitwise loop. Kept as a thin alias so the
 * many ixfs call sites and the on-disk superblock/block checksums are
 * unchanged. --- */

uint32_t ixfs_crc32c(const void *data, uint32_t len)
{
    return kcrc32c(data, len);
}

/* --- Per-block checksum table --- */

/* Load checksum table from disk into memory */
int ixfs_checksum_load(struct ixfs_volume *vol)
{
    uint32_t start = vol->sb.s_checksum_start;
    uint32_t blocks = vol->sb.s_checksum_blocks;
    uint32_t total = vol->sb.s_total_blocks;
    uint32_t i, bi;

    if (start == 0 || blocks == 0)
        return -1;

    vol->checksum_count = total;
    vol->checksum_table = (uint32_t *)kmalloc(total * sizeof(uint32_t));
    if (!vol->checksum_table)
        return -1;
    ixfs_checksum_dirty_init(vol);

    /* Zero the table first */
    for (i = 0; i < total; i++)
        vol->checksum_table[i] = 0;

    /* Read from disk (each block holds 1024 uint32_t entries) */
    for (bi = 0; bi < blocks; bi++) {
        uint8_t *buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
        if (!buf) return -1;   /* the caller mounts read-only */

        if (ixfs_disk_read(vol, start + bi, buf) != 0) {
            kfree(buf);
            return -1;
        }

        /* Copy entries from this block */
        {
            uint32_t *entries = (uint32_t *)buf;
            uint32_t base = bi * (IXFS_BLOCK_SIZE / sizeof(uint32_t));
            uint32_t count = IXFS_BLOCK_SIZE / sizeof(uint32_t);
            for (i = 0; i < count && (base + i) < total; i++)
                vol->checksum_table[base + i] = entries[i];
        }
        kfree(buf);
    }
    return 0;
}

/* Entries per checksum-table block. */
#define IXFS_CSUMS_PER_BLOCK (IXFS_BLOCK_SIZE / sizeof(uint32_t))

/* Allocate the dirty map for a freshly loaded or formatted table (nothing
 * dirty). Without one every flush writes the whole table. */
void ixfs_checksum_dirty_init(struct ixfs_volume *vol)
{
    uint32_t n = (vol->sb.s_checksum_blocks + 7u) / 8u, i;

    vol->checksum_dirty = n ? (uint8_t *)kmalloc(n) : (uint8_t *)0;
    for (i = 0; vol->checksum_dirty && i < n; i++)
        vol->checksum_dirty[i] = 0;
}

/* Set one block's checksum and mark its table block for the next flush. */
void ixfs_checksum_set(struct ixfs_volume *vol, uint32_t block, uint32_t crc)
{
    uint32_t tb;

    if (!vol->checksum_table || block >= vol->checksum_count || vol->checksum_table[block] == crc)
        return;   /* an unchanged entry leaves its table block clean */
    vol->checksum_table[block] = crc;
    tb = block / IXFS_CSUMS_PER_BLOCK;
    if (vol->checksum_dirty && tb < vol->sb.s_checksum_blocks)
        vol->checksum_dirty[tb / 8u] |= (uint8_t)(1u << (tb % 8u));
}

/* Write the checksum-table blocks changed since their last write (all of
 * them without a dirty map). The first block whose write fails stops the
 * flush: it and the rest stay dirty for the next one, and the flush reports
 * the failure. */
int ixfs_checksum_flush(struct ixfs_volume *vol)
{
    uint32_t start = vol->sb.s_checksum_start;
    uint32_t blocks = vol->sb.s_checksum_blocks;
    uint32_t total = vol->checksum_count;
    uint32_t bi, i;
    uint8_t *buf = (uint8_t *)0;
    int err = 0;

    if (!vol->checksum_table || start == 0)
        return -1;

    for (bi = 0; bi < blocks; bi++) {
        uint32_t *entries;
        uint32_t base = bi * IXFS_CSUMS_PER_BLOCK;

        if (vol->checksum_dirty && !(vol->checksum_dirty[bi / 8u] & (1u << (bi % 8u))))
            continue;
        if (!buf) {
            buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
            if (!buf)
                return -1;
        }
        entries = (uint32_t *)buf;
        for (i = 0; i < IXFS_CSUMS_PER_BLOCK; i++)
            entries[i] = (base + i) < total ? vol->checksum_table[base + i] : 0u;
        if (ixfs_disk_write(vol, start + bi, buf) != 0) {
            err = -1;
            break;
        }
        if (vol->checksum_dirty)
            vol->checksum_dirty[bi / 8u] &= (uint8_t)~(1u << (bi % 8u));
    }
    if (buf)
        kfree(buf);
    return err;
}

/* Update the checksum for a single block (called on write) */
void ixfs_checksum_update(struct ixfs_volume *vol, uint32_t block,
                           const void *data)
{
    if (vol->checksum_table && block < vol->checksum_count)
        ixfs_checksum_set(vol, block, ixfs_block_checksum(data));
}

/* Verify the checksum for a single block (called on read from disk).
 * Returns 0 on match, -1 on mismatch. Logs warning but does not fail. */
int ixfs_checksum_verify(struct ixfs_volume *vol, uint32_t block,
                          const void *data)
{
    uint32_t stored, computed;

    if (!vol->checksum_table || block >= vol->checksum_count)
        return 0;  /* no table -- skip check */

    /* Skip metadata blocks: superblock, bitmap, checksum table, inode table,
     * journal, refcount table, snapshot table. These are managed by subsystems
     * that write via ixfs_disk_write() directly, bypassing checksum updates. */
    if (block < vol->sb.s_data_start)
        return 0;

    stored = vol->checksum_table[block];
    if (stored == 0)
        return 0;  /* uninitialized entry -- skip */

    computed = ixfs_block_checksum(data);
    if (computed != stored) {
        klog(LOG_WARN, "ixfs",
             "checksum mismatch on block %u (stored=0x%x, computed=0x%x)",
             (unsigned)block, (unsigned)stored, (unsigned)computed);
        return -1;
    }
    return 0;
}
