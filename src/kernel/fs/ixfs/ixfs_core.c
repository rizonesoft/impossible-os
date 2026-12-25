/* ============================================================================
 * ixfs_core.c -- String helpers, raw disk I/O, and buffer cache
 * ============================================================================ */

#include "ixfs_internal.h"
#include "kernel/kchecksum.h"
#include "kernel/mm/pmm.h"

#ifdef KERNEL_TESTS
uint32_t ixfs_test_now;
#endif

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

static int ixfs_checksum_meets(const struct ixfs_volume *vol, uint32_t block, const void *data);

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

/* Read a block that has a checksum: 0 when its bytes meet it, 1 when they never did, -1 when it
 * cannot be read. A read can go wrong once with the disk sound, and a volume takes no more changes
 * for damage, so it is read again before it is called that. Bytes that meet the sum are the block's. */
int ixfs_disk_read_sound(struct ixfs_volume *vol, uint32_t block, void *buf)
{
    uint32_t reads;

    for (reads = 0; reads < IXFS_READS_MAX; reads++) {
        if (ixfs_disk_read(vol, block, buf) != 0)
            return -1;
        if (ixfs_checksum_meets(vol, block, buf))
            return 0;
        if (!vol->checksum_table)
            break;                  /* no read of it can be proved */
    }
    return 1;
}

/* Read a block no checksum of the volume's table covers, with AGAIN as a second buffer: 0 once two
 * reads in a row gave the same bytes, 1 when none of IXFS_READS_MAX did, -1 when it cannot be read.
 * What such a block says of itself proves it whole, never that it is the newest: an older one passes. */
int ixfs_disk_read_twice(struct ixfs_volume *vol, uint32_t block, void *buf, void *again)
{
    uint32_t reads;

    if (ixfs_disk_read(vol, block, buf) != 0)
        return -1;
    for (reads = 1; reads < IXFS_READS_MAX; reads++) {
        if (ixfs_disk_read(vol, block, again) != 0)
            return -1;
        if (__builtin_memcmp(buf, again, IXFS_BLOCK_SIZE) == 0)
            return 0;
        __builtin_memcpy(buf, again, IXFS_BLOCK_SIZE);
    }
    return 1;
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
 * the checksum table owes nothing. What the transaction and the cache hold
 * still reads (the volume as it was acknowledged); an evicted block is dropped,
 * never written, so a read past the cache misses to the disk, where its
 * checksum refuses it. The disk holds the last commit, whole. */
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
    vol->checksum_ndirty = 0;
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

/* Write every dirty block to its place: new data, which no block on the disk
 * names yet (and, while a volume is formatted, everything). */
int ixfs_cache_flush(struct ixfs_volume *vol)
{
    uint32_t i;

    /* The first failed write ends it; the rest stays dirty for the next. */
    for (i = 0; i < IXFS_CACHE_SIZE; i++) {
        if (vol->cache[i].block != 0xFFFFFFFF && vol->cache[i].dirty) {
            if (ixfs_disk_write(vol, vol->cache[i].block, vol->cache[i].data) != 0)
                return -1;
            vol->cache[i].dirty = 0;
        }
    }
    return 0;
}

/* --- Cached block I/O (used by all ixfs code) --- */

/* Read a block via the cache. Returns 0 on success. */
int ixfs_read_block(struct ixfs_volume *vol, uint32_t block, void *buf)
{
    struct ixfs_cache_entry *ce;
    const uint8_t *held;
    uint32_t i;
    int bad;

#ifdef KERNEL_TESTS
    vol->test_block_reads++;
#endif
    /* An extent may name a block that is not this volume's, and IXFS_NO_BLOCK is also the name of an
     * empty cache slot. */
    if (block >= vol->sb.s_total_blocks)
        return -1;
    /* Every block this reads has an entry in a version 3 volume's table. The superblock, the journal
     * and the table itself are read by their own readers: an extent that names one is damage, and
     * its bytes are no file's and no folder's. */
    if (vol->sb.s_version >= 3u && !ixfs_checksum_covers(vol, block))
        return -1;
    /* What the transaction holds is newer than the cache and the disk. */
    held = ixfs_journal_find(vol, block);
    if (held) {
        __builtin_memcpy(buf, held, IXFS_BLOCK_SIZE);
        return 0;
    }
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
    bad = ixfs_disk_read_sound(vol, block, ce->data);
    if (bad < 0)
        return -1;

    /* Wrong data is no data: the caller gets an error and the volume takes no
     * more changes once what it owes is committed (ixfs_settle). A version 2
     * volume, whose checksums a crash could leave behind its data, is only
     * read, with the warning. */
    if (bad && ixfs_checksum_verify(vol, block, ce->data) != 0 && vol->sb.s_version >= 3u) {
        vol->j.damaged = 1;
        return -1;
    }
    ce->block = block;
    ce->dirty = 0;
    ce->lru_tick = ++vol->cache_tick;

    /* Copy to caller's buffer */
    {
        uint8_t *dst = (uint8_t *)buf;
        const uint8_t *src = ce->data;
        for (i = 0; i < IXFS_BLOCK_SIZE; i++)
            dst[i] = src[i];
    }
    return 0;
}

/* Write a block. One the running operation allocated goes through the cache to
 * its place; every other goes into the transaction, and a write outside an
 * operation is one of its own. With no journal (a format, or a repair before
 * it is attached) the cache takes them all. */
int ixfs_write_block(struct ixfs_volume *vol, uint32_t block, const void *buf)
{
    struct ixfs_cache_entry *ce;
    uint32_t i;
    const uint8_t *src = (const uint8_t *)buf;

    /* A read-only volume (v1 format, or a device without a write path such
     * as a partition published from a stale GPT copy) takes no change into
     * the cache, where it would look written and be lost. Nor does a block that is not the volume's. */
    if (vol->read_only || block >= vol->sb.s_total_blocks ||
        (vol->sb.s_version >= 3u && !ixfs_checksum_covers(vol, block)))     /* as ixfs_read_block */
        return -1;
#ifdef KERNEL_TESTS
    if (vol->test_write_fail_in != 0 && --vol->test_write_fail_in == 0) {
        if (vol->test_write_fail_sticky)
            vol->test_write_fail_in = 1;
        return -1;
    }
#endif

    if (vol->j.on && !vol->j.op_active)
        return ixfs_op_begin(vol, 1u, 0) != 0 ? -1
             : ixfs_op_end(vol, ixfs_journal_store(vol, block, buf) == 0);
    if (vol->j.on && !ixfs_op_owns(vol, block))
        return ixfs_journal_store(vol, block, buf);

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

/* What s_checksum must hold: the whole superblock with that field 0, or in
 * version 2 its first 112 bytes. */
uint32_t ixfs_superblock_crc(const struct ixfs_superblock *sb)
{
    struct ixfs_superblock copy;

    if (sb->s_version < 3u)
        return ixfs_crc32c(sb, 112);
    copy = *sb;
    copy.s_checksum = 0;
    return ixfs_crc32c(&copy, sizeof(copy));
}

/* --- Per-block checksum table --- */

/* Cleared memory for a table that grows with the volume, or NULL. A volume of 32 GiB has 41 MiB of them
 * and the heap ends at 16 MiB until the registry is read from that volume: past one page they are page
 * runs. ixfs_table_free takes the size that was asked for. */
void *ixfs_table_alloc(uint64_t bytes)
{
    void *p = bytes <= PMM_FRAME_SIZE ? kmalloc(bytes) : pmm_alloc_run((bytes + PMM_FRAME_SIZE - 1u) / PMM_FRAME_SIZE);

    if (p)
        __builtin_memset(p, 0, bytes);
    return p;
}

void ixfs_table_free(void *table, uint64_t bytes)
{
    if (!table)
        return;
    if (bytes <= PMM_FRAME_SIZE)
        kfree(table);
    else
        pmm_free_run(table, (bytes + PMM_FRAME_SIZE - 1u) / PMM_FRAME_SIZE);
}

void ixfs_checksum_free(struct ixfs_volume *vol)
{
    ixfs_table_free(vol->checksum_table, vol->checksum_bytes);
    vol->checksum_bytes = 0;
    vol->checksum_table = (uint32_t *)0;
    vol->checksum_crc = (uint32_t *)0;
    vol->checksum_dirty = (uint8_t *)0;
    vol->checksum_count = 0;
    vol->checksum_ndirty = 0;
}

/* An empty table for the volume vol->sb describes: no entry stored. */
int ixfs_checksum_alloc(struct ixfs_volume *vol)
{
    const uint64_t total = vol->sb.s_total_blocks, blocks = vol->sb.s_checksum_blocks;

    ixfs_checksum_free(vol);
    if (total == 0 || blocks == 0)
        return -1;
    /* One piece of memory: the entries, each table block's own sum, and the dirty bits. */
    vol->checksum_bytes = (total + blocks) * sizeof(uint32_t) + (blocks + 7u) / 8u;
    vol->checksum_table = (uint32_t *)ixfs_table_alloc(vol->checksum_bytes);
    if (!vol->checksum_table)
        return -1;
    vol->checksum_crc = vol->checksum_table + total;
    vol->checksum_dirty = (uint8_t *)(vol->checksum_crc + blocks);
    vol->checksum_count = (uint32_t)total;
    return 0;
}

/* A table block's own CRC32C stands in its last entry, taken with the block's
 * number there, so one block of the table does not pass for another. */
uint32_t ixfs_checksum_block_crc(uint32_t *entries, uint32_t bi)
{
    entries[IXFS_CSUMS_PER_BLOCK] = bi;
    return ixfs_crc32c(entries, IXFS_BLOCK_SIZE);
}

/* Read block BI of the table, its last entry then spent: 0 when it meets its own sum, 1 when no
 * read did, -1 when it cannot be read (ixfs_disk_read_sound). *CRC gets the sum of the bytes.
 * READS of its IXFS_READS_MAX the caller has already made. */
int ixfs_checksum_block_read(struct ixfs_volume *vol, uint32_t bi, uint32_t *entries, uint32_t *crc, uint32_t reads)
{
    for (; reads < IXFS_READS_MAX; reads++) {
        uint32_t stored;

        if (ixfs_disk_read(vol, vol->sb.s_checksum_start + bi, entries) != 0)
            return -1;
        stored = entries[IXFS_CSUMS_PER_BLOCK];
        *crc = ixfs_checksum_block_crc(entries, bi);
        if (*crc == stored)
            return 0;
    }
    return 1;
}

/* One CRC over the table blocks' own: what the superblock vouches for. */
uint32_t ixfs_checksum_table_crc(const struct ixfs_volume *vol)
{
    return ixfs_crc32c(vol->checksum_crc, vol->sb.s_checksum_blocks * (uint32_t)sizeof(uint32_t));
}

/* Block BI of the table, as a read of several gave it in ENTRIES (`got`), else read now. As
 * ixfs_checksum_block_read; an older version has no sum of its own to meet. */
static int ixfs_checksum_block_take(struct ixfs_volume *vol, uint32_t bi, uint32_t *entries, int got)
{
    if (vol->sb.s_version < 3u)
        return got ? 0 : ixfs_disk_read(vol, vol->sb.s_checksum_start + bi, entries);
    if (got) {
        const uint32_t stored = entries[IXFS_CSUMS_PER_BLOCK];

        vol->checksum_crc[bi] = ixfs_checksum_block_crc(entries, bi);
        if (vol->checksum_crc[bi] == stored)
            return 0;
    }
    return ixfs_checksum_block_read(vol, bi, entries, &vol->checksum_crc[bi], got ? 1u : 0u);
}

/* Read the table until its blocks make the one the superblock names, at most
 * IXFS_READS_MAX times: a block that meets its own sum may be an older one, read
 * wrong once. -1 when a block of it cannot be read or, in version 3, does not
 * pass its own check, or the table stays another one: the entries are then no
 * proof of anything. */
int ixfs_checksum_load(struct ixfs_volume *vol)
{
    const uint32_t start = vol->sb.s_checksum_start, per = ixfs_csums_per_block(&vol->sb);
    const int own = vol->sb.s_version >= 3u;
    uint8_t *run;
    uint32_t bi, reads = 0;
    int rc, stale, got = 0;

    if (start == 0 || ixfs_checksum_alloc(vol) != 0)
        return -1;
    run = (uint8_t *)ixfs_table_alloc(IXFS_IO_BLOCKS * IXFS_BLOCK_SIZE);
    if (!run) {
        ixfs_checksum_free(vol);
        return -1;
    }
    do {
        rc = 0;
        /* Version 3 keeps the sound part of a damaged table. A lost entry is 0,
         * which no block matches: what cannot be checked is not read. */
        for (bi = 0; bi < vol->sb.s_checksum_blocks && (rc == 0 || own); bi++) {
            const uint64_t base = (uint64_t)bi * per;
            const uint32_t at = bi % IXFS_IO_BLOCKS, more = vol->sb.s_checksum_blocks - bi;
            uint32_t *entries = (uint32_t *)(run + (uint64_t)at * IXFS_BLOCK_SIZE);
            uint64_t n = base < vol->checksum_count ? vol->checksum_count - base : 0;

            if (n > per)
                n = per;
            if (at == 0)
                got = ixfs_run_io(vol, start + bi, more < IXFS_IO_BLOCKS ? more : IXFS_IO_BLOCKS, run, 0) == 0;
            if (ixfs_checksum_block_take(vol, bi, entries, got) != 0) {
                rc = -1;
                __builtin_memset(vol->checksum_table + base, 0, n * sizeof(uint32_t));
                continue;
            }
            __builtin_memcpy(vol->checksum_table + base, entries, n * sizeof(uint32_t));
        }
        /* Every block is sound and the whole is another table: one is an older one, and nothing says which. */
        stale = rc == 0 && own && ixfs_checksum_table_crc(vol) != vol->sb.s_table_crc;
    } while (stale && ++reads < IXFS_READS_MAX);
    ixfs_table_free(run, IXFS_IO_BLOCKS * IXFS_BLOCK_SIZE);
    if (stale)
        rc = -1;
    if (rc != 0) {
        klog(LOG_ERROR, "ixfs", "the checksum table cannot be read or is damaged");
        if (!own || stale)
            ixfs_checksum_free(vol);
    }
    return rc;
}

void ixfs_checksum_image(struct ixfs_volume *vol, uint32_t bi, uint8_t *buf)
{
    uint32_t *entries = (uint32_t *)buf;
    const uint32_t base = bi * IXFS_CSUMS_PER_BLOCK;
    uint32_t i;

    for (i = 0; i < IXFS_CSUMS_PER_BLOCK; i++)
        entries[i] = base + i < vol->checksum_count ? vol->checksum_table[base + i] : 0u;
    vol->checksum_crc[bi] = ixfs_checksum_block_crc(entries, bi);
    entries[IXFS_CSUMS_PER_BLOCK] = vol->checksum_crc[bi];
}

/* Set one block's checksum: its table block goes into the next commit. */
void ixfs_checksum_set(struct ixfs_volume *vol, uint32_t block, uint32_t crc)
{
    uint32_t tb;

    if (!vol->checksum_table || block >= vol->checksum_count || vol->checksum_table[block] == crc)
        return;   /* an unchanged entry leaves its table block clean */
    vol->checksum_table[block] = crc;
    tb = block / ixfs_csums_per_block(&vol->sb);
    if (tb < vol->sb.s_checksum_blocks && !(vol->checksum_dirty[tb / 8u] & (1u << (tb % 8u)))) {
        vol->checksum_dirty[tb / 8u] |= (uint8_t)(1u << (tb % 8u));
        vol->checksum_ndirty++;
    }
}

int ixfs_checksum_covers(const struct ixfs_volume *vol, uint64_t block)
{
    return ixfs_block_has_checksum(&vol->sb, block);
}

/* Update the checksum for a single block (called on write) */
void ixfs_checksum_update(struct ixfs_volume *vol, uint32_t block,
                           const void *data)
{
    if (vol->checksum_table && ixfs_checksum_covers(vol, block))
        ixfs_checksum_set(vol, block, ixfs_block_checksum(data));
}

/* 1 when DATA may be used as BLOCK's: it meets the stored checksum, or has none to meet. */
static int ixfs_checksum_meets(const struct ixfs_volume *vol, uint32_t block, const void *data)
{
    if (!ixfs_checksum_covers(vol, block))
        return 1;
    if (!vol->checksum_table)
        return vol->sb.s_version < 3u;
    return (vol->checksum_table[block] == 0 && vol->sb.s_version < 3u) ||
           ixfs_block_checksum(data) == vol->checksum_table[block];
}

/* Check a block just read against its entry: 0 when it is what was written,
 * -1 when it is not or, in version 3, when a covered block has no entry or
 * the volume no table (no memory for it). */
int ixfs_checksum_verify(struct ixfs_volume *vol, uint32_t block,
                          const void *data)
{
    if (ixfs_checksum_meets(vol, block, data))
        return 0;
    if (vol->checksum_table)
        klog(LOG_WARN, "ixfs", "checksum mismatch on block %u (stored=0x%x, computed=0x%x)", (uint64_t)block,
             (uint64_t)vol->checksum_table[block], (uint64_t)ixfs_block_checksum(data));
    return -1;
}
