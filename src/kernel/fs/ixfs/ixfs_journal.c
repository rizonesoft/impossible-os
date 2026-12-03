/* ============================================================================
 * ixfs_journal.c -- Write-Ahead Log (Journal)
 * ============================================================================ */

#include "ixfs_internal.h"

/* Simple additive checksum over journal entry data */
uint32_t ixfs_journal_checksum(const uint8_t *data, uint32_t len)
{
    uint32_t sum = 0;
    uint32_t i;
    for (i = 0; i < len; i++)
        sum += data[i];
    return sum;
}

/* Initialize journal area on disk (called from ixfs_format) */
int ixfs_journal_init(struct ixfs_volume *vol)
{
    uint8_t *buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    struct ixfs_journal_header *jh;
    uint32_t i;

    if (!buf) return -1;

    /* Zero journal header block */
    for (i = 0; i < IXFS_BLOCK_SIZE; i++)
        buf[i] = 0;

    jh = (struct ixfs_journal_header *)buf;
    jh->jh_magic = IXFS_JOURNAL_MAGIC;
    jh->jh_head = 1;   /* first entry slot (0 is header) */
    jh->jh_tail = 1;   /* empty journal: head == tail */
    jh->jh_seq = 0;

    if (ixfs_disk_write(vol, vol->sb.s_journal_start, buf) != 0) {
        kfree(buf);
        return -1;
    }

    /* Zero all journal entry blocks */
    for (i = 0; i < IXFS_BLOCK_SIZE; i++)
        buf[i] = 0;
    for (i = 1; i < vol->sb.s_journal_blocks; i++) {
        ixfs_disk_write(vol, vol->sb.s_journal_start + i, buf);
    }

    vol->j_head = 1;
    vol->txn.active = 0;
    vol->txn.count = 0;

    kfree(buf);
    return 0;
}

/* Check the journal on mount. The writer publishes only empty intervals
 * (commit writes the header with head == tail after the home blocks are
 * cached), so a volume this kernel wrote is always clean here. A header
 * naming a non-empty interval came from an interrupted foreign writer or
 * damage, and its records hold 4080 of a block's 4096 bytes, so they cannot
 * rebuild a block: replaying them would mix old and new state. Such a
 * journal is left exactly as found and mount goes read-only (the caller's
 * fallback on -1). Redo records that can rebuild a block, and a writer that
 * publishes the interval before home writes, are 05-storage TODO-06's. */
int ixfs_journal_recover(struct ixfs_volume *vol)
{
    uint8_t *hdr_buf;
    struct ixfs_journal_header *jh;
    uint32_t journal_base = vol->sb.s_journal_start;
    uint32_t journal_size = vol->sb.s_journal_blocks;

    hdr_buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!hdr_buf)
        return -1;
    if (ixfs_disk_read(vol, journal_base, hdr_buf) != 0) {
        kfree(hdr_buf);
        return -1;
    }
    jh = (struct ixfs_journal_header *)hdr_buf;

    if (jh->jh_magic != IXFS_JOURNAL_MAGIC) {
        /* No journal written yet: the first commit creates it. */
        vol->j_head = 1;
        vol->txn.active = 0;
        vol->txn.count = 0;
        kfree(hdr_buf);
        return 0;
    }
    if (journal_size < 2 || jh->jh_head == 0 || jh->jh_head >= journal_size ||
        jh->jh_tail == 0 || jh->jh_tail >= journal_size) {
        klog(LOG_ERROR, "ixfs", "IXFS journal: head %u / tail %u outside %u slots",
             (uint64_t)jh->jh_head, (uint64_t)jh->jh_tail, (uint64_t)journal_size);
        kfree(hdr_buf);
        return -1;
    }
    if (jh->jh_tail != jh->jh_head) {
        klog(LOG_ERROR, "ixfs", "IXFS journal: unreplayed interval %u..%u kept, mounting read-only",
             (uint64_t)jh->jh_tail, (uint64_t)jh->jh_head);
        kfree(hdr_buf);
        return -1;
    }
    vol->j_head = jh->jh_head;
    vol->txn.active = 0;
    vol->txn.count = 0;
    kfree(hdr_buf);
    return 0;
}

/* Begin a new transaction */
void ixfs_txn_begin(struct ixfs_volume *vol)
{
    vol->sb.s_journal_seq++;
    vol->txn.active = 1;
    vol->txn.txn_id = vol->sb.s_journal_seq;
    vol->txn.count = 0;
}

/* Record a metadata block write in the current transaction.
 * Writes the data to the journal area immediately. */
int ixfs_txn_write(struct ixfs_volume *vol, uint32_t target_block,
                           const void *data)
{
    uint8_t *buf;
    struct ixfs_journal_entry *je;
    uint32_t journal_base = vol->sb.s_journal_start;
    uint32_t journal_size = vol->sb.s_journal_blocks;
    uint32_t abs_block;
    uint32_t i;

    if (!vol->txn.active || vol->txn.count >= IXFS_TXN_MAX_ENTRIES)
        return -1;

    buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!buf) return -1;

    for (i = 0; i < IXFS_BLOCK_SIZE; i++)
        buf[i] = 0;

    je = (struct ixfs_journal_entry *)buf;
    je->je_txn_id = vol->txn.txn_id;
    je->je_type = IXFS_JE_DATA;
    je->je_target = target_block;

    /* Copy first 4080 bytes of target data */
    {
        const uint8_t *src = (const uint8_t *)data;
        for (i = 0; i < 4080 && i < IXFS_BLOCK_SIZE; i++)
            je->je_data[i] = src[i];
    }
    je->je_checksum = ixfs_journal_checksum(je->je_data, 4080);

    /* Write to journal slot */
    abs_block = journal_base + vol->j_head;
    if (ixfs_disk_write(vol, abs_block, buf) != 0) {
        kfree(buf);
        return -1;
    }

    /* Record in transaction */
    vol->txn.blocks[vol->txn.count] = target_block;
    vol->txn.j_slots[vol->txn.count] = vol->j_head;
    vol->txn.count++;

    /* Advance head (circular) */
    vol->j_head++;
    if (vol->j_head >= journal_size)
        vol->j_head = 1;

    kfree(buf);
    return 0;
}

/* Commit the current transaction: write COMMIT record, then flush to final */
int ixfs_txn_commit(struct ixfs_volume *vol)
{
    uint8_t *buf;
    struct ixfs_journal_entry *je;
    struct ixfs_journal_header *jh;
    uint32_t journal_base = vol->sb.s_journal_start;
    uint32_t journal_size = vol->sb.s_journal_blocks;
    uint32_t abs_block;
    uint32_t i;
    int rc;

    if (!vol->txn.active)
        return -1;

    buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!buf) return -1;

    /* Write COMMIT record to journal */
    for (i = 0; i < IXFS_BLOCK_SIZE; i++)
        buf[i] = 0;
    je = (struct ixfs_journal_entry *)buf;
    je->je_txn_id = vol->txn.txn_id;
    je->je_type = IXFS_JE_COMMIT;
    je->je_target = 0;
    je->je_checksum = 0;

    abs_block = journal_base + vol->j_head;
    rc = ixfs_disk_write(vol, abs_block, buf);

    vol->j_head++;
    if (vol->j_head >= journal_size)
        vol->j_head = 1;

    /* The recorded blocks already sit in the block cache (each caller wrote
     * them with ixfs_write_block before journaling), so commit does not
     * rewrite them from the journal: an entry holds only 4080 bytes, and a
     * rewrite would zero each block's last 16 (05-storage TODO-06 owns the
     * full-block record). */

    /* Update journal header on disk */
    for (i = 0; i < IXFS_BLOCK_SIZE; i++)
        buf[i] = 0;
    jh = (struct ixfs_journal_header *)buf;
    jh->jh_magic = IXFS_JOURNAL_MAGIC;
    jh->jh_head = vol->j_head;
    jh->jh_tail = vol->j_head;  /* all committed, empty now */
    jh->jh_seq = vol->sb.s_journal_seq;
    if (ixfs_disk_write(vol, journal_base, buf) != 0)
        rc = -1;

    vol->txn.active = 0;
    vol->txn.count = 0;

    kfree(buf);
    return rc == 0 ? 0 : -1;   /* a lost COMMIT or header write is reported */
}
