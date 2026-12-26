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

/* LEN bytes from the start of BLOCK, as the device gives them once: the sectors they lie in and no
 * other, so a bad one behind a short structure takes nothing away. BUF holds whole sectors. Only
 * ixfs_read_proved and the read of several table blocks, each proved after it, ask the device. */
static int ixfs_disk_read(struct ixfs_volume *vol, uint32_t block, uint64_t len, void *buf)
{
    const uint32_t spb = IXFS_DEV_SECTORS_PER_BLK(vol->dev);
    uint8_t *to = (uint8_t *)buf;
    uint64_t lba, left;

    if (spb == 0)
        return -1;
    lba = (uint64_t)block * spb;
    left = (len * spb + IXFS_BLOCK_SIZE - 1u) / IXFS_BLOCK_SIZE;
    while (left != 0) {
        const uint32_t k = left < IXFS_IO_BLOCKS * spb ? (uint32_t)left : IXFS_IO_BLOCKS * spb;

        if (blkdev_read(vol->dev, lba, k, to) != 0)
            return -1;
        lba += k;
        left -= k;
        to += (uint64_t)k * (IXFS_BLOCK_SIZE / spb);
    }
    return 0;
}

/* Every read of the volume's own structures. A read can fail, go wrong or give what stood there
 * before, once, with the disk sound; so at most TRIES reads are made, until PROOF takes one (1; 0 =
 * read again, -1 = no read of it can be proved; no PROOF takes the first). 0 when one was taken, 1
 * when the last one brought bytes and none was, -1 when it did not: BUF then holds no read whole. */
int ixfs_read_proved(struct ixfs_volume *vol, uint32_t block, uint64_t len, void *buf, ixfs_proof_fn proof, void *arg,
                     uint32_t tries)
{
    int rc = -1, taken = 0;

    while (tries-- != 0 && taken >= 0) {
        rc = -1;
        if (ixfs_disk_read(vol, block, len, buf) != 0)
            continue;
        taken = proof ? proof(vol, block, buf, arg) : 1;
        if (taken > 0)
            return 0;
        rc = 1;
    }
    return rc;
}

/* What the reads of one block have shown so far. */
struct ixfs_sum_reads {
    uint32_t wrong;                 /* those that brought the whole block and not what its checksum says */
    uint32_t seal;                  /* the last word of one that met IXFS_SUM_OF_SEALED, */
    int      sealed;                /* when there was one */
};

static int ixfs_proof_sum(struct ixfs_volume *vol, uint32_t block, void *buf, void *arg)
{
    struct ixfs_sum_reads *r = (struct ixfs_sum_reads *)arg;

    if (ixfs_checksum_meets(vol, block, buf)) {
        uint32_t seal;
        int same;

        if (vol->sb.s_version < 3u || !vol->checksum_table || vol->checksum_table[block] != IXFS_SUM_OF_SEALED)
            return 1;
        seal = ((const uint32_t *)buf)[IXFS_BLOCK_SIZE / 4u - 1u];
        same = r->sealed && r->seal == seal;
        r->seal = seal;
        r->sealed = 1;
        return same;
    }
    r->wrong++;
    return vol->checksum_table && vol->checksum_table[block] != 0 ? 0 : -1;  /* 0: its table block is lost */
}

/* Read a block that has a checksum, by ixfs_read_proved. */
int ixfs_disk_read_sound(struct ixfs_volume *vol, uint32_t block, void *buf)
{
    struct ixfs_sum_reads r = {0};

    return ixfs_read_proved(vol, block, IXFS_BLOCK_SIZE, buf, ixfs_proof_sum, &r, IXFS_READS_MAX);
}

/* The read before gave the same. */
struct ixfs_again {
    void *last;
    int   have;
};

static int ixfs_proof_again(struct ixfs_volume *vol, uint32_t block, void *buf, void *arg)
{
    struct ixfs_again *a = (struct ixfs_again *)arg;

    (void)vol;
    (void)block;
    if (a->have && __builtin_memcmp(buf, a->last, IXFS_HEAD_SIZE) == 0)
        return 1;
    __builtin_memcpy(a->last, buf, IXFS_HEAD_SIZE);
    a->have = 1;
    return 0;
}

/* Read the superblock or a commit record, which no checksum of the volume's table covers, with AGAIN as
 * a second buffer: two reads in a row have to give the same, by ixfs_read_proved. What it says of itself
 * proves it whole, never that it is the newest: an older one passes. */
int ixfs_disk_read_twice(struct ixfs_volume *vol, uint32_t block, void *buf, void *again)
{
    struct ixfs_again a = { again, 0 };

    return ixfs_read_proved(vol, block, IXFS_HEAD_SIZE, buf, ixfs_proof_again, &a, IXFS_READS_MAX);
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
    struct ixfs_sum_reads r = {0};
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
    bad = ixfs_read_proved(vol, block, IXFS_BLOCK_SIZE, ce->data, ixfs_proof_sum, &r, IXFS_READS_MAX);
    if (bad < 0) {
        /* A last read that failed does not take back what the ones before it showed. */
        if (r.wrong != 0 && vol->sb.s_version >= 3u) {
            klog(LOG_WARN, "ixfs", "block %u does not meet its checksum, and then could not be read", (uint64_t)block);
            vol->j.damaged = 1;
        }
        return -1;
    }

    /* Wrong data is no data: the caller gets an error and the volume takes no
     * more changes once what it owes is committed (ixfs_settle). A version 2
     * volume, whose checksums a crash could leave behind its data, is only
     * read, with the warning. */
    if (bad && (ixfs_checksum_verify(vol, block, ce->data) != 0 || r.sealed) && vol->sb.s_version >= 3u) {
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

struct ixfs_table_proof {
    uint32_t bi, crc;
};

static int ixfs_proof_table(struct ixfs_volume *vol, uint32_t block, void *buf, void *arg)
{
    const struct ixfs_table_proof *p = (const struct ixfs_table_proof *)arg;
    uint32_t *entries = (uint32_t *)buf;
    const uint32_t stored = entries[IXFS_CSUMS_PER_BLOCK];

    (void)vol;
    (void)block;
    return stored == p->crc && ixfs_checksum_block_crc(entries, p->bi) == stored;
}

/* Read block BI of the table, its last entry then spent, by ixfs_read_proved: it is the one loaded. */
int ixfs_checksum_block_read(struct ixfs_volume *vol, uint32_t bi, uint32_t *entries)
{
    struct ixfs_table_proof p = { bi, vol->checksum_crc[bi] };

    return ixfs_read_proved(vol, vol->sb.s_checksum_start + bi, IXFS_BLOCK_SIZE, entries, ixfs_proof_table, &p,
                            IXFS_READS_MAX);
}

/* One CRC over the table blocks' own: what the superblock vouches for. */
uint32_t ixfs_checksum_table_crc(const struct ixfs_volume *vol)
{
    return ixfs_crc32c(vol->checksum_crc, vol->sb.s_checksum_blocks * (uint32_t)sizeof(uint32_t));
}

/* A load of the checksum table: what is known of each of its blocks. */
struct ixfs_table_load {
    uint8_t *run;               /* IXFS_IO_BLOCKS blocks, then the three arrays */
    uint8_t *asked;             /* requests that took the block in, IXFS_READS_MAX at most */
    uint8_t *whole;             /* it came and met its own sum: the reads in a row that gave the same */
    uint8_t *failed;            /* requests for it that gave nothing, since it last came whole */
    uint32_t need;              /* so many of them settle a block */
    uint32_t first;             /* in an older version, the blocks before this one are whole */
};

/* How many blocks a request for block BI may take in, 0 when it is not read: it is whole, or was asked for
 * often enough. After a request that gave nothing the runs get shorter, so a bad sector costs its own block. */
static uint32_t ixfs_table_span(const struct ixfs_table_load *t, uint32_t bi)
{
    if (t->asked[bi] >= IXFS_READS_MAX || t->whole[bi] >= t->need)
        return 0;
    return IXFS_IO_BLOCKS >> (2u * (t->failed[bi] < 2u ? t->failed[bi] : 2u));
}

/* One turn: every block that is wanted and has reads left is asked for once, those side by side together.
 * An older version has no sum of its own to meet, and no part of its table can be kept: a request that gave
 * nothing ends its turn, so no more is read before that block is settled. Returns the requests made. */
static uint32_t ixfs_table_turn(struct ixfs_volume *vol, struct ixfs_table_load *t)
{
    const uint32_t blocks = vol->sb.s_checksum_blocks, per = ixfs_csums_per_block(&vol->sb);
    uint32_t bi, n, i, requests = 0;

    for (bi = t->first; bi < blocks; bi += n) {
        const uint32_t span = ixfs_table_span(t, bi);

        for (n = 0; n < span && bi + n < blocks && ixfs_table_span(t, bi + n) == span; n++)
            t->asked[bi + n]++;
        if (n == 0) {
            n = 1;
            continue;
        }
        requests++;
        if (ixfs_disk_read(vol, vol->sb.s_checksum_start + bi, (uint64_t)n * IXFS_BLOCK_SIZE, t->run) != 0) {
            for (i = 0; i < n; i++)
                t->failed[bi + i]++;
            if (vol->sb.s_version < 3u)
                break;
            continue;
        }
        for (i = 0; i < n; i++) {
            uint32_t *entries = (uint32_t *)(t->run + (uint64_t)i * IXFS_BLOCK_SIZE);
            const uint64_t base = (uint64_t)(bi + i) * per;
            const uint64_t left = base < vol->checksum_count ? vol->checksum_count - base : 0;
            uint8_t same = 0;

            if (vol->sb.s_version >= 3u) {
                const uint32_t stored = entries[IXFS_CSUMS_PER_BLOCK];

                if (ixfs_checksum_block_crc(entries, bi + i) != stored)
                    continue;
                if (vol->checksum_crc[bi + i] == stored)
                    same = t->whole[bi + i];
                vol->checksum_crc[bi + i] = stored;
            }
            t->whole[bi + i] = (uint8_t)(same + 1u);
            t->failed[bi + i] = 0;
            if (same == 0)      /* else the entries are there */
                __builtin_memcpy(vol->checksum_table + base, entries, (left < per ? left : per) * sizeof(uint32_t));
        }
    }
    return requests;
}

/* Read the table in turns until its blocks make the one the superblock names:
 * a block that meets its own sum may be an older one, read wrong once, so then
 * all with reads left are asked for again, and each stays as it was last read
 * whole. With a block lost there is no such total to meet, so each of the
 * others has to come the same twice in a row, and one that did not is lost too:
 * the one whole read of it may have been the wrong one. -1 when a block of it cannot be
 * read or, in version 3, does not pass its own check, or the table stays
 * another one: the entries are then no proof of anything. */
int ixfs_checksum_load(struct ixfs_volume *vol)
{
    const uint32_t blocks = vol->sb.s_checksum_blocks;
    const uint64_t bytes = IXFS_IO_BLOCKS * IXFS_BLOCK_SIZE + (uint64_t)blocks * 3u;
    const int own = vol->sb.s_version >= 3u;
    struct ixfs_table_load t = {0};
    uint32_t bi, requests;
    int whole, met;

    if (vol->sb.s_checksum_start == 0 || ixfs_checksum_alloc(vol) != 0)
        return -1;
    t.run = (uint8_t *)ixfs_table_alloc(bytes);
    if (!t.run) {
        ixfs_checksum_free(vol);
        return -1;
    }
    t.asked = t.run + IXFS_IO_BLOCKS * IXFS_BLOCK_SIZE;
    t.whole = t.asked + blocks;
    t.failed = t.whole + blocks;
    __builtin_memset(t.asked, 0, (uint64_t)blocks * 3u);
    t.need = 1u;
    do {
        int lost = 0;

        requests = ixfs_table_turn(vol, &t);
        whole = 1;
        for (bi = t.first; bi < blocks && (own || whole); bi++) {
            if (t.whole[bi])
                continue;
            whole = 0;
            lost |= t.asked[bi] >= IXFS_READS_MAX;
            t.first = own ? 0u : bi;
        }
        met = whole && (!own || ixfs_checksum_table_crc(vol) == vol->sb.s_table_crc);
        if (lost && !own)
            break;
        t.need = whole ? IXFS_READS_MAX + 1u : lost ? 2u : 1u;
    } while (requests != 0 && !met);
    for (bi = 0; own && !met && bi < blocks; bi++) {
        const uint64_t base = (uint64_t)bi * IXFS_CSUMS_PER_BLOCK;
        const uint64_t left = base < vol->checksum_count ? vol->checksum_count - base : 0;

        if (t.whole[bi] != 1u)      /* never whole: nothing was taken from it */
            continue;
        whole = 0;
        __builtin_memset(vol->checksum_table + base, 0,
                         (left < IXFS_CSUMS_PER_BLOCK ? left : IXFS_CSUMS_PER_BLOCK) * sizeof(uint32_t));
    }
    ixfs_table_free(t.run, bytes);
    if (met)
        return 0;
    klog(LOG_ERROR, "ixfs", "the checksum table cannot be read or is damaged");
    /* Version 3 keeps the sound part of a damaged table. A lost entry is 0,
     * which no block matches: what cannot be checked is not read. */
    if (!own || whole)
        ixfs_checksum_free(vol);
    return -1;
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
