/* ============================================================================
 * ixfs_journal.c -- The redo journal: operations, commit, recovery
 *
 * An operation changes memory only. A block it writes over goes into a slot of
 * the running transaction, never into the write-back cache, whose blocks can
 * reach the disk at any time; a block it allocated is named by nothing yet and
 * is written in place through the cache. When the operation succeeds its slots
 * become the transaction's, and when it fails they are dropped and its blocks
 * freed, so the transaction holds whole operations only (Q183).
 *
 * A commit puts the transaction's blocks, the changed bitmap and checksum
 * blocks and the superblock into one journal area, makes them durable, writes
 * the commit record, makes that durable, and only then writes each block to
 * its place. The next commit's first flush makes those places durable before
 * the area is needed again, two commits later. A crash therefore finds the old
 * volume or a recorded transaction that says how to finish the new one.
 * ============================================================================ */

#include "ixfs_internal.h"
#include "kernel/mm/pmm.h"
#include "kernel/sched/event.h"
#include "kernel/sched/sched.h"

/* --- Slots --- */

static uint8_t *ixfs_slot_data(const struct ixfs_volume *vol, uint32_t i)
{
    return vol->j.mem + (uint64_t)i * IXFS_BLOCK_SIZE;
}

static int ixfs_slot_index(const struct ixfs_volume *vol, uint32_t block, uint32_t state)
{
    uint32_t i;

    for (i = 0; vol->j.nused != 0 && i < vol->j.more; i++)
        if (vol->j.slot[i].state == state && vol->j.slot[i].block == block)
            return (int)i;
    return -1;
}

static void ixfs_slot_free(struct ixfs_volume *vol, int i)
{
    if (i < 0)
        return;
    vol->j.slot[i].state = IXFS_JSLOT_FREE;
    vol->j.nused--;
}

/* The block as the transaction holds it, the running operation's copy before
 * an earlier one's; NULL when it holds none. */
const uint8_t *ixfs_journal_find(const struct ixfs_volume *vol, uint32_t block)
{
    int i;

    if (vol->j.nused == 0)
        return (const uint8_t *)0;
    i = ixfs_slot_index(vol, block, IXFS_JSLOT_OP);
    if (i < 0)
        i = ixfs_slot_index(vol, block, IXFS_JSLOT_TXN);
    return i < 0 ? (const uint8_t *)0 : ixfs_slot_data(vol, (uint32_t)i);
}

/* The transaction's copy of a block that was handed out again is no longer
 * what it holds. */
void ixfs_journal_drop(struct ixfs_volume *vol, uint32_t block)
{
    if (vol->j.nused != 0)
        ixfs_slot_free(vol, ixfs_slot_index(vol, block, IXFS_JSLOT_TXN));
}

/* The running operation's new contents of a block it did not allocate. */
int ixfs_journal_store(struct ixfs_volume *vol, uint32_t block, const void *buf)
{
    int i = ixfs_slot_index(vol, block, IXFS_JSLOT_OP);
    uint32_t k;

    if (!vol->j.op_active)
        return -1;
    for (k = 0; i < 0 && k < vol->j.more; k++) {
        if (vol->j.slot[k].state != IXFS_JSLOT_FREE)
            continue;
        vol->j.slot[k].state = IXFS_JSLOT_OP;
        vol->j.slot[k].block = block;
        vol->j.nused++;
        i = (int)k;
    }
    if (i < 0)
        return -1;      /* it asked for less than it needs: the operation fails, whole */
    __builtin_memcpy(ixfs_slot_data(vol, (uint32_t)i), buf, IXFS_BLOCK_SIZE);
    return 0;
}

/* --- Operations --- */

int ixfs_op_owns(const struct ixfs_volume *vol, uint32_t block)
{
    uint32_t i;

    for (i = 0; vol->j.op_active && i < vol->j.op_nalloc; i++)
        if (vol->j.op_alloc[i] == block)
            return 1;
    return 0;
}

/* The cache lets a block go, unwritten. */
static void ixfs_cache_forget(struct ixfs_volume *vol, uint32_t block)
{
    struct ixfs_cache_entry *ce = ixfs_cache_find(vol, block);

    if (ce) {
        ce->block = 0xFFFFFFFFu;
        ce->dirty = 0;
    }
}

/* The running operation frees a block: one of its own leaves its list, unwritten. */
void ixfs_op_gave_back(struct ixfs_volume *vol, uint32_t block)
{
    struct ixfs_journal *j = &vol->j;
    uint32_t i;

    for (i = 0; i < j->op_nalloc; i++) {
        if (j->op_alloc[i] != block)
            continue;
        j->op_alloc[i] = j->op_alloc[--j->op_nalloc];
        ixfs_cache_forget(vol, block);
        return;
    }
    j->op_freed = 1;
}

/* Whether `slots` more blocks and what they dirty fit the running transaction:
 * the checksum entry of each block written may lie in a table block of its
 * own, and one more covers the bitmap's. */
static int ixfs_op_fits(const struct ixfs_volume *vol, uint32_t slots, uint32_t blocks)
{
    uint64_t sums = (uint64_t)vol->checksum_ndirty + slots + blocks + 1u;

    if (sums > vol->sb.s_checksum_blocks)
        sums = vol->sb.s_checksum_blocks;
    return vol->j.nused + slots + sums <= vol->j.more;
}

int ixfs_op_begin(struct ixfs_volume *vol, uint32_t slots, uint32_t blocks)
{
    struct ixfs_journal *j = &vol->j;

    ixfs_settle(vol);
    if (vol->read_only || !j->on || j->op_active || j->damaged || blocks > IXFS_OP_BLOCKS)
        return -1;
    if ((!ixfs_op_fits(vol, slots, blocks) ||
         (j->pending != 0 && vol->sb.s_free_blocks < j->pending + blocks)) &&
        ixfs_commit(vol) != 0)
        return -1;
    if (vol->read_only || !ixfs_op_fits(vol, slots, blocks))
        return -1;
    j->op_active = 1;
    j->op_nalloc = 0;
    j->op_freed = 0;
    j->op_sb = vol->sb;
    return 0;
}

static void ixfs_op_abort(struct ixfs_volume *vol)
{
    struct ixfs_journal *j = &vol->j;
    uint32_t i;

    for (i = 0; i < j->more; i++)
        if (j->slot[i].state == IXFS_JSLOT_OP)
            ixfs_slot_free(vol, (int)i);
    while (j->op_nalloc != 0) {
        uint32_t block = j->op_alloc[j->op_nalloc - 1u];

        ixfs_free_block(vol, block);        /* takes it off the list and out of the cache */
    }
    vol->sb = j->op_sb;
    if (j->op_freed) {
        /* Not reachable while every operation frees last; the bitmap in memory
         * now calls blocks free that a file still owns, so it is not written. */
        klog(LOG_ERROR, "ixfs", "an operation failed after it freed blocks; the volume is now read-only");
        ixfs_enter_read_only(vol);
    }
}

int ixfs_op_end(struct ixfs_volume *vol, int ok)
{
    struct ixfs_journal *j = &vol->j;
    uint32_t i;

    if (!j->op_active)
        return -1;
    if (!ok) {
        ixfs_op_abort(vol);
        j->op_active = 0;
        ixfs_settle(vol);
        return -1;
    }
    for (i = 0; i < j->more; i++) {
        const uint32_t block = j->slot[i].block;

        if (j->slot[i].state != IXFS_JSLOT_OP)
            continue;
        ixfs_slot_free(vol, ixfs_slot_index(vol, block, IXFS_JSLOT_TXN));
        j->slot[i].state = IXFS_JSLOT_TXN;
        ixfs_checksum_update(vol, block, ixfs_slot_data(vol, i));
        ixfs_cache_forget(vol, block);      /* what it holds is older, written or not */
    }
    j->op_active = 0;
    j->op_nalloc = 0;
    ixfs_settle(vol);
    return 0;
}

/* --- Areas --- */

static uint32_t ixfs_area_start(const struct ixfs_volume *vol, uint32_t seq)
{
    return ixfs_journal_area(&vol->sb, seq);
}

/* Write `n` blocks from `block` on, in turns a driver takes. Of the superblock's block, the sectors it
 * fills, as they are read: a bad one behind them stops no commit and no replay. */
int ixfs_run_write(struct ixfs_volume *vol, uint32_t block, uint32_t n, const uint8_t *buf)
{
    const uint32_t spb = IXFS_DEV_SECTORS_PER_BLK(vol->dev);

    if (spb == 0 || vol->read_only)
        return -1;
    while (n != 0) {
        const uint32_t k = block == 0 ? 1u : n < IXFS_IO_BLOCKS ? n : IXFS_IO_BLOCKS;
        const uint32_t sectors = block == 0 ? (IXFS_HEAD_SIZE * spb + IXFS_BLOCK_SIZE - 1u) / IXFS_BLOCK_SIZE : k * spb;

        if (blkdev_write(vol->dev, (uint64_t)block * spb, sectors, buf) != 0)
            return -1;
        block += k;
        n -= k;
        buf += (uint64_t)k * IXFS_BLOCK_SIZE;
    }
    return 0;
}

static uint32_t ixfs_record_crc(const struct ixfs_journal_record *r)
{
    return ixfs_crc32c(r, __builtin_offsetof(struct ixfs_journal_record, jr_crc));
}

/* --- Commit --- */

/* Where the transaction's block `n` stands in the stage. */
static uint8_t *ixfs_stage_block(struct ixfs_volume *vol, uint32_t n)
{
    return vol->j.stage + (uint64_t)(n + 1u) * IXFS_BLOCK_SIZE;
}

static void ixfs_stage_done(struct ixfs_volume *vol, uint32_t *n, uint32_t target)
{
    struct ixfs_journal_desc *d = (struct ixfs_journal_desc *)vol->j.stage;

    d->jd_target[*n].jt_block = target;
    d->jd_target[*n].jt_crc = ixfs_crc32c(ixfs_stage_block(vol, *n), IXFS_BLOCK_SIZE);
    (*n)++;
}

/* The blocks ixfs_stage() will lay out. */
static uint32_t ixfs_count_owed(const struct ixfs_volume *vol)
{
    uint32_t i, maps = 0;

    for (i = 0; i < vol->sb.s_bitmap_blocks; i++)
        maps += (vol->bitmap_dirty[i / 32u] >> (i % 32u)) & 1u;
    /* A bitmap block's own checksum lies in the table's first block. */
    return vol->j.nused + vol->checksum_ndirty + maps + (maps != 0 && !(vol->checksum_dirty[0] & 1u)) + 1u;
}

/* Lay the transaction out in the stage as an area holds it, the superblock
 * last: the bitmap blocks' checksums go into the table before the table's
 * blocks are made, and theirs into the superblock before it is. Blocks. */
static uint32_t ixfs_stage(struct ixfs_volume *vol, uint32_t seq, struct ixfs_superblock *sb)
{
    struct ixfs_journal_desc *d = (struct ixfs_journal_desc *)vol->j.stage;
    uint32_t i, left, n = 0;
    uint8_t *b;

    __builtin_memset(d, 0, sizeof(*d));
    for (i = 0; i < vol->j.more; i++) {
        if (vol->j.slot[i].state != IXFS_JSLOT_TXN)
            continue;
        __builtin_memcpy(ixfs_stage_block(vol, n), ixfs_slot_data(vol, i), IXFS_BLOCK_SIZE);
        ixfs_stage_done(vol, &n, vol->j.slot[i].block);
    }
    for (i = 0; i < vol->sb.s_bitmap_blocks; i++) {
        if (!((vol->bitmap_dirty[i / 32u] >> (i % 32u)) & 1u))
            continue;
        b = ixfs_stage_block(vol, n);
        ixfs_bitmap_image(vol, i, b);
        ixfs_checksum_update(vol, vol->sb.s_bitmap_start + i, b);
        ixfs_stage_done(vol, &n, vol->sb.s_bitmap_start + i);
    }
    for (i = 0, left = vol->checksum_ndirty; left != 0 && i < vol->sb.s_checksum_blocks; i++) {
        if (!((vol->checksum_dirty[i / 8u] >> (i % 8u)) & 1u))
            continue;
        left--;
        ixfs_checksum_image(vol, i, ixfs_stage_block(vol, n));
        ixfs_stage_done(vol, &n, vol->sb.s_checksum_start + i);
    }
    *sb = vol->sb;
    sb->s_journal_seq = seq;
    sb->s_table_crc = ixfs_checksum_table_crc(vol);
    sb->s_checksum = ixfs_superblock_crc(sb);
    b = ixfs_stage_block(vol, n);
    __builtin_memset(b, 0, IXFS_BLOCK_SIZE);
    __builtin_memcpy(b, sb, sizeof(*sb));
    ixfs_stage_done(vol, &n, 0);
    d->jd_magic = IXFS_JOURNAL_DESC_MAGIC;
    d->jd_serial = vol->sb.s_serial;
    d->jd_seq = seq;
    d->jd_count = n;
    return n;
}

/* The commit record, alone in the first sector of its area. */
static int ixfs_write_record(struct ixfs_volume *vol, uint32_t seq, uint32_t n)
{
    struct ixfs_journal_record *r = (struct ixfs_journal_record *)vol->blk_buf;

    __builtin_memset(vol->blk_buf, 0, IXFS_BLOCK_SIZE);
    r->jr_magic = IXFS_JOURNAL_REC_MAGIC;
    r->jr_serial = vol->sb.s_serial;
    r->jr_seq = seq;
    r->jr_count = n;
    r->jr_desc_crc = ixfs_crc32c(vol->j.stage, IXFS_BLOCK_SIZE);
    r->jr_crc = ixfs_record_crc(r);
    return blkdev_write(vol->dev, (uint64_t)ixfs_area_start(vol, seq) * IXFS_DEV_SECTORS_PER_BLK(vol->dev), 1u,
                        vol->blk_buf);
}

/* The `n` blocks of the transaction in `mem` to their places, neighbours together. The superblock, the last of
 * them, goes only when the device has the others for good: its number then says that they are in their places,
 * also after a power cut and with a journal that no longer reads (ixfs_record_waits). */
static int ixfs_write_places(struct ixfs_volume *vol, uint32_t n, const uint8_t *mem)
{
    const struct ixfs_journal_desc *d = (const struct ixfs_journal_desc *)mem;
    uint32_t i, k;

    for (i = 0; i < n; i += k) {
        for (k = 1; i + k < n && d->jd_target[i + k].jt_block == d->jd_target[i].jt_block + k; k++)
            ;
        if (d->jd_target[i].jt_block == 0 && blkdev_sync(vol->dev) != 0)
            return -1;
        if (ixfs_run_write(vol, d->jd_target[i].jt_block, k, mem + (uint64_t)(i + 1u) * IXFS_BLOCK_SIZE) != 0)
            return -1;
    }
    return 0;
}

/* Everything written is on the medium when this returns 0. A device that fails
 * a flush may have dropped any write before it, one already counted as written
 * too, and a later flush that works says nothing about those. So the volume
 * stops here: the disk's last commit is whole in the journal, and the next
 * mount puts it in its places. */
int ixfs_sync(struct ixfs_volume *vol)
{
    if (blkdev_sync(vol->dev) == 0)
        return 0;
    if (!vol->read_only) {
        ixfs_enter_read_only(vol);
        klog(LOG_ERROR, "ixfs", "the device failed a flush; the volume is now read-only");
    }
    return -1;
}

int ixfs_commit(struct ixfs_volume *vol)
{
    struct ixfs_journal *j = &vol->j;
    struct ixfs_superblock sb;
    const uint32_t seq = j->seq + 1u;
    uint32_t i, n;

    if (vol->read_only || !j->on || j->op_active)
        return -1;
    if (!ixfs_owes_writes(vol))
        return 0;
    if (ixfs_count_owed(vol) > j->cap || seq == 0) {
        /* ixfs_op_begin keeps every transaction inside an area. */
        klog(LOG_ERROR, "ixfs", "a transaction does not fit the journal; the volume is now read-only");
        ixfs_enter_read_only(vol);
        return -1;
    }
    /* New data first, in place: nothing on the disk names it yet. Then the
     * transaction, whole. A write that fails up to here leaves everything owed. */
    if (ixfs_cache_flush(vol) != 0)
        return -1;
    n = ixfs_stage(vol, seq, &sb);
    if (ixfs_run_write(vol, ixfs_area_start(vol, seq) + 1u, n + 1u, j->stage) != 0 || ixfs_sync(vol) != 0)
        return -1;
    if (ixfs_write_record(vol, seq, n) != 0 || blkdev_sync(vol->dev) != 0) {
        /* The record may be on the medium or not: which of the two volumes the
         * next mount finds is not known, so nothing is written after it. */
        ixfs_enter_read_only(vol);
        klog(LOG_ERROR, "ixfs", "a commit could not be recorded; the volume is now read-only");
        return -1;
    }

    /* Committed. */
    j->seq = seq;
    vol->sb = sb;
    vol->sb_written = sb;
    for (i = 0; i < vol->sb.s_bitmap_blocks; i++)
        if ((vol->bitmap_dirty[i / 32u] >> (i % 32u)) & 1u)
            ixfs_bitmap_image(vol, i, j->committed + (uint64_t)i * IXFS_BLOCK_SIZE);
    __builtin_memset(vol->bitmap_dirty, 0, sizeof(vol->bitmap_dirty));
    __builtin_memset(vol->checksum_dirty, 0, (vol->sb.s_checksum_blocks + 7u) / 8u);
    vol->checksum_ndirty = 0;
    ixfs_groups_settle(vol);

    if (ixfs_write_places(vol, n, vol->j.stage) != 0) {
        /* Nothing is lost: the journal holds it, memory still reads it, and
         * the next mount writes it. Until then the tables in memory are newer
         * than the disk's, and no scan can hold one to the other. */
        vol->read_only = 1;
        vol->tables_incomplete = 1;
        klog(LOG_ERROR, "ixfs", "a committed block could not be written; the volume is now read-only");
        return 0;
    }
    for (i = 0; i < j->more; i++) {
        struct ixfs_cache_entry *ce;

        if (j->slot[i].state != IXFS_JSLOT_TXN)
            continue;
        ce = ixfs_cache_lru(vol);           /* every cached block is clean now */
        ce->block = j->slot[i].block;
        ce->dirty = 0;
        ce->lru_tick = ++vol->cache_tick;
        __builtin_memcpy(ce->data, ixfs_slot_data(vol, i), IXFS_BLOCK_SIZE);
        ixfs_slot_free(vol, (int)i);
    }
    return 0;
}

void ixfs_settle(struct ixfs_volume *vol)
{
    if (!vol->j.damaged || vol->read_only || vol->j.op_active)
        return;
    /* What was accepted before is still owed when a write fails: no operation
     * starts from here on, and the next commit tries again. */
    if (vol->j.on && ixfs_commit(vol) != 0 && !vol->read_only)
        return;
    vol->read_only = 1;
    klog(LOG_ERROR, "ixfs", "a block failed its checksum; the volume is now read-only");
}

/* --- Recovery --- */

static int ixfs_proof_transaction(struct ixfs_volume *vol, uint32_t block, void *buf, void *arg)
{
    (void)block;
    return ixfs_transaction_sound(&vol->sb, (const struct ixfs_journal_record *)arg, (const uint8_t *)buf, ixfs_crc32c);
}

/* Read the transaction `r` records into MEM until PROOF takes it, while there are TRIES left. */
static int ixfs_load_transaction(struct ixfs_volume *vol, struct ixfs_journal_record *r, uint8_t *mem,
                                 ixfs_proof_fn proof, void *arg, uint32_t *tries)
{
    while (*tries != 0) {
        --*tries;
        if (ixfs_read_proved(vol, ixfs_journal_area(&vol->sb, r->jr_seq) + 1u,
                             (uint64_t)(r->jr_count + 1u) * IXFS_BLOCK_SIZE, mem, proof, arg, 1u) == 0)
            return 0;
    }
    return -1;
}

struct ixfs_same {
    const uint8_t *want;
    int            seen;
};

static int ixfs_proof_same(struct ixfs_volume *vol, uint32_t block, void *buf, void *arg)
{
    struct ixfs_same *s = (struct ixfs_same *)arg;

    (void)vol;
    if (__builtin_memcmp(buf, s->want, block == 0 ? IXFS_HEAD_SIZE : IXFS_BLOCK_SIZE) == 0)
        return ++s->seen == 2;
    s->seen = 0;
    return 0;
}

/* Block `t` on the disk is `b`; of the superblock's block, what it holds. Two reads in a row have to say
 * so: one wrong read that did would lose the block. Asked again when it does not look so: a finished
 * transaction would pass for an owed one, and be written again. */
static int ixfs_in_place(struct ixfs_volume *vol, uint32_t t, uint8_t *b, uint8_t *buf)
{
    struct ixfs_same s = { b, 0 };

    return ixfs_read_proved(vol, t, t == 0 ? IXFS_HEAD_SIZE : IXFS_BLOCK_SIZE, buf, ixfs_proof_same, &s,
                            IXFS_READS_MAX) == 0;
}

/* The read before gave the same transaction, every byte. */
struct ixfs_agree {
    struct ixfs_journal_record *r;
    uint8_t                    *held;
    int                         changed;    /* a read gave another one than was held at first */
};

static int ixfs_proof_agree(struct ixfs_volume *vol, uint32_t block, void *buf, void *arg)
{
    struct ixfs_agree *a = (struct ixfs_agree *)arg;
    const uint64_t len = (uint64_t)(a->r->jr_count + 1u) * IXFS_BLOCK_SIZE;

    if (!ixfs_proof_transaction(vol, block, buf, a->r))
        return 0;
    if (__builtin_memcmp(a->held, buf, len) == 0)
        return 1;
    __builtin_memcpy(a->held, buf, len);
    a->changed = 1;
    return 0;
}

/* Before the transaction in MEM is written over anything: two reads of it in a row agree, and MEM holds what they
 * gave. The sums alone do not do: any two blocks that end in their own CRC32C have the same one, so a read that
 * gives what the journal held before can meet them. 1 when MEM is another one now, 0 when not, -1 when no two
 * reads agree. */
static int ixfs_load_again(struct ixfs_volume *vol, struct ixfs_journal_record *r, uint8_t *mem, uint32_t *tries)
{
    struct ixfs_agree a = { r, mem, 0 };
    uint8_t *buf = (uint8_t *)pmm_alloc_run(r->jr_count + 1u);
    int rc;

    if (!buf)
        return -1;
    rc = ixfs_load_transaction(vol, r, buf, ixfs_proof_agree, &a, tries);
    pmm_free_run(buf, r->jr_count + 1u);
    return rc == 0 ? a.changed : -1;
}

/* Whether a block of the transaction in MEM is not in its place. A superblock with a lower number says so at once. */
static int ixfs_owed(struct ixfs_volume *vol, uint32_t n, uint8_t *mem, uint8_t *buf)
{
    const struct ixfs_journal_desc *d = (const struct ixfs_journal_desc *)mem;
    uint32_t i;

    if (d->jd_seq != vol->sb.s_journal_seq)
        return 1;
    for (i = 0; i < n; i++)
        if (!ixfs_in_place(vol, d->jd_target[i].jt_block, mem + (uint64_t)(i + 1u) * IXFS_BLOCK_SIZE, buf))
            return 1;
    return 0;
}

/* Finish the loaded transaction. One block that is not in its place shows that it is owed, and then all of
 * them are written: no read of a place decides about that place. The comparison before it cannot go: a
 * device that reported a flush it did not do may have kept the superblock and not the others, and a mount
 * that always wrote them would write to a volume that owes nothing, and lose it over a sector that still
 * reads but takes no write. */
static int ixfs_replay(struct ixfs_volume *vol, struct ixfs_journal_record *r, uint8_t *mem, uint8_t *buf,
                       int replay, uint32_t *tries)
{
    const struct ixfs_journal_desc *d = (const struct ixfs_journal_desc *)mem;
    const uint32_t n = r->jr_count;
    int again;

    if (!ixfs_owed(vol, n, mem, buf))
        return IXFS_JR_CLEAN;
    if (!replay)
        return IXFS_JR_PENDING;
    again = ixfs_load_again(vol, r, mem, tries);
    if (again < 0)
        return IXFS_JR_REFUSED;
    if (again && !ixfs_owed(vol, n, mem, buf))      /* only the first read of the journal differed */
        return IXFS_JR_CLEAN;
    if (ixfs_write_places(vol, n, mem) != 0 || blkdev_sync(vol->dev) != 0)
        return IXFS_JR_PENDING;
    klog(LOG_INFO, "ixfs", "journal: transaction %u replayed, %u blocks", (uint64_t)d->jd_seq, (uint64_t)n);
    return IXFS_JR_REPLAYED;
}

/* Whether a commit may be in the damaged journal alone. REC is the record of the waiting area, or null; BUF
 * and AGAIN take a block each: a read fills whole sectors of the device. */
static int ixfs_journal_waits(struct ixfs_volume *vol, const struct ixfs_journal_record *rec, uint8_t *buf,
                              uint8_t *again)
{
    const uint32_t at = ixfs_journal_area(&vol->sb, ixfs_waiting_area(&vol->sb)) + 1u;
    const int waits = ixfs_record_waits(&vol->sb, rec, ixfs_crc32c);

    if (waits >= 0)
        return waits;
    return ixfs_desc_waits(&vol->sb, ixfs_disk_read_twice(vol, at, buf, again) == 0 ?
                                         (const struct ixfs_journal_desc *)buf : 0);
}

/* Find the last commit and finish it (with `replay`; without, only say whether
 * it is finished). vol->sb is the superblock on the disk, its CRC checked. The
 * area the last commit is not in is the only one a later commit wrote over, so
 * the higher number is the last; what the numbers cannot be after any cut is
 * damage, and then nothing is replayed, an older transaction least of all. */
int ixfs_journal_recover(struct ixfs_volume *vol, int replay, struct ixfs_superblock *sb)
{
    struct ixfs_journal_record rec[2];
    const struct ixfs_journal_record *last;
    uint8_t *buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE), *again = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE), *mem;
    const uint32_t first = ixfs_waiting_area(&vol->sb);
    uint32_t i, area, got = 0, tries = IXFS_READS_MAX;
    int rc = IXFS_JR_WAITS;

    if (!buf || !again)
        goto out;
    rc = IXFS_JR_REFUSED;
    /* The area a commit may wait in first: after a failure its record decides, and is not asked for again. */
    for (i = 0; i < 2u; i++) {
        area = first ^ i;
        /* A record read once as it was two commits ago would hide the last commit. */
        if (ixfs_disk_read_twice(vol, ixfs_journal_area(&vol->sb, area), buf, again) != 0)
            goto out;
        __builtin_memcpy(&rec[area], buf, sizeof(rec[area]));
        got++;
    }
    if (ixfs_journal_last(&vol->sb, rec, ixfs_crc32c, &last) != 0)
        goto out;
    if (!last) {
        rc = IXFS_JR_CLEAN;
        goto out;
    }
    mem = (uint8_t *)pmm_alloc_run(last->jr_count + 1u);
    if (!mem)
        goto out;
    if (ixfs_load_transaction(vol, &rec[last - rec], mem, ixfs_proof_transaction, &rec[last - rec], &tries) == 0)
        rc = ixfs_replay(vol, &rec[last - rec], mem, buf, replay, &tries);
    if (sb && (rc == IXFS_JR_CLEAN || rc == IXFS_JR_REPLAYED))
        __builtin_memcpy(sb, mem + (uint64_t)last->jr_count * IXFS_BLOCK_SIZE, sizeof(*sb));
    pmm_free_run(mem, last->jr_count + 1u);
out:
    if (rc == IXFS_JR_REFUSED && ixfs_journal_waits(vol, got ? &rec[first] : 0, buf, again))
        rc = IXFS_JR_WAITS;
    if (again)
        kfree(again);
    if (buf)
        kfree(buf);
    return rc;
}

/* --- Attach and detach --- */

/* Write through the journal from here on. The bitmap in memory is the disk's.
 * -1 when there is no memory for it or no checksum table to keep. */
int ixfs_journal_attach(struct ixfs_volume *vol)
{
    struct ixfs_journal *j = &vol->j;
    const uint64_t map = (vol->bitmap_bytes + IXFS_BLOCK_SIZE - 1u) / IXFS_BLOCK_SIZE;

    if (!vol->checksum_table || !vol->checksum_dirty || !vol->checksum_crc)
        return -1;
    __builtin_memset(j, 0, sizeof(*j));
    j->cap = (uint32_t)ixfs_journal_cap(vol->sb.s_total_blocks);
    j->more = vol->sb.s_total_blocks < IXFS_JOURNAL_SMALL ? IXFS_JOURNAL_MORE_SMALL : IXFS_JOURNAL_MORE;
    j->mem_frames = j->more + j->cap + 1u + map;
    j->mem = (uint8_t *)pmm_alloc_run(j->mem_frames);
    if (!j->mem)
        return -1;
    j->stage = j->mem + (uint64_t)j->more * IXFS_BLOCK_SIZE;
    j->committed = j->stage + (uint64_t)(j->cap + 1u) * IXFS_BLOCK_SIZE;
    __builtin_memcpy(j->committed, vol->block_bitmap, vol->bitmap_bytes);
    j->seq = vol->sb.s_journal_seq;
    j->on = 1;
    return 0;
}

/* Give the journal's memory back; what is owed is dropped. */
void ixfs_journal_detach(struct ixfs_volume *vol)
{
    if (vol->j.mem)
        pmm_free_run(vol->j.mem, vol->j.mem_frames);
    __builtin_memset(&vol->j, 0, sizeof(vol->j));
}

/* --- Commits nobody asked for --- */

#define IXFS_COMMIT_PERIOD_MS 5000u
#define IXFS_COMMITTER_STACK  16384u

/* Set at shutdown: the last commit was made. */
static event_t s_sealed = EVENT_INIT("ixfs_sealed", EVENT_MANUAL_RESET, 0);

/* What a program wrote and did not flush is on the disk a few seconds later.
 * A volume a commit fails on keeps what it owes and is tried again. */
static void ixfs_committer(void *arg)
{
    uint32_t vi;

    (void)arg;
    (void)sched_set_thread_priority(task_current()->pid, thread_current()->id, SCHED_PRIO_USER);
    while (!event_wait_timeout(&s_sealed, IXFS_COMMIT_PERIOD_MS)) {
        for (vi = 0; volumes && vi < IXFS_MAX_VOLUMES; vi++) {
            struct ixfs_volume *vol = &volumes[vi];

            if (!ixfs_in_use(vol) || ixfs_vol_lock(vol) != 0)
                continue;
            if (!vol->read_only)
                (void)ixfs_commit(vol);
            ixfs_settle(vol);
            ixfs_vol_unlock(vol);
        }
    }
}

void ixfs_start_committer(void)
{
    if (kthread_create(ixfs_committer, (void *)0, IXFS_COMMITTER_STACK) < 0)
        klog(LOG_ERROR, "ixfs", "no thread to commit changes: a flush, a full journal or a shutdown does");
}

int ixfs_seal_volume(struct ixfs_volume *vol)
{
    int rc = 0;

    if (ixfs_vol_lock(vol) != 0)
        return -1;
    if (!vol->read_only) {
        if ((ixfs_commit(vol) != 0 && ixfs_commit(vol) != 0) || ixfs_sync(vol) != 0) {
            rc = -1;                        /* a disk that fails once may work again */
            if (!vol->read_only)
                ixfs_enter_read_only(vol);
        }
        vol->read_only = 1;                 /* under the same hold: nothing is accepted after it */
    } else if (vol->writes_lost)
        rc = -1;
    ixfs_vol_unlock(vol);
    return rc;
}

int ixfs_seal_mounted(void)
{
    uint32_t vi;
    int failed = 0;

    for (vi = 0; volumes && vi < IXFS_MAX_VOLUMES; vi++)
        failed += ixfs_in_use(&volumes[vi]) && ixfs_seal_volume(&volumes[vi]) != 0;
    event_set(&s_sealed);
    return failed;
}
