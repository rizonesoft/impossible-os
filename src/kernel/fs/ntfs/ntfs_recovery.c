/* ============================================================================
 * ntfs_recovery.c -- $LogFile Recovery Replay (§13.2)
 *
 * When an NTFS volume is mounted with the dirty flag set in $Volume (inode 3),
 * this module replays the $LogFile to restore consistency. The ARIES-style
 * recovery protocol has three phases:
 *
 *   1. Analysis pass -- scan forward from checkpoint LSN, build transaction
 *      table (active vs committed) and dirty page table.
 *   2. Redo pass -- replay committed operations that may not have been
 *      flushed to disk (idempotent -- safe to reapply).
 *   3. Undo pass -- roll back incomplete (uncommitted) transactions by
 *      applying their undo operations in reverse LSN order.
 *
 * After successful recovery, the dirty flag is cleared in $Volume and
 * the $LogFile restart area is reset for fresh writes.
 *
 * Reference: Windows NTFS.sys ARIES-based recovery, $LogFile documentation.
 * ============================================================================ */

#include "kernel/fs/ntfs.h"
#include "kernel/fs/ntfs_internal.h"
#include "kernel/drivers/blkdev.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/klog.h"

/* ============================================================================
 * Constants (shared with ntfs_journal.c)
 * ============================================================================ */

/* Page magic signatures */
#define RCRD_MAGIC  0x44524352   /* "RCRD" */
#define BAAD_MAGIC  0x44414142   /* "BAAD": a page found torn before */

#define LOG_DEFAULT_PAGE_SIZE  4096

/* Log record header offsets */
#define LOG_REC_THIS_LSN_OFF        0x00
#define LOG_REC_PREV_LSN_OFF        0x08
#define LOG_REC_UNDO_NEXT_OFF       0x10
#define LOG_REC_DATA_LEN_OFF        0x18
#define LOG_REC_RECORD_TYPE_OFF     0x1E
#define LOG_REC_TXN_ID_OFF          0x20
#define LOG_REC_REDO_OP_OFF         0x28
#define LOG_REC_UNDO_OP_OFF         0x2A
#define LOG_REC_REDO_OFF_OFF        0x2C
#define LOG_REC_REDO_LEN_OFF        0x2E
#define LOG_REC_UNDO_OFF_OFF        0x30
#define LOG_REC_UNDO_LEN_OFF        0x32
#define LOG_REC_RECORD_OFF          0x38
#define LOG_REC_TARGET_LCN_OFF      0x48
#define LOG_REC_HEADER_SIZE         0x50  /* 80 bytes fixed header */

/* Record types */
#define LOG_RECORD_TYPE_NORMAL      0x01
#define LOG_RECORD_TYPE_CHECKPOINT  0x02

/* $VOLUME_INFORMATION attribute type + offsets */
#define NTFS_ATTR_VOLUME_INFO       0x70
#define VOLUME_INFO_FLAGS_OFF       10    /* bytes 10-11 in the content */
#define NTFS_VOLUME_FLAG_DIRTY      0x0001

/* Maximum transactions we track during recovery */
#define RECOVERY_MAX_TXNS  256

/* Maximum log records we scan (safety limit to prevent infinite loops) */
#define RECOVERY_MAX_RECORDS  65536

/* ============================================================================
 * Transaction table entry -- built during the analysis pass
 * ============================================================================ */

#define TXN_STATE_ACTIVE     0   /* Started but no commit/abort record seen */
#define TXN_STATE_COMMITTED  1   /* Commit record found */
#define TXN_STATE_ABORTED    2   /* Abort/CLR record found */

struct recovery_txn {
    uint32_t txn_id;
    uint8_t  state;           /* TXN_STATE_* */
    uint64_t first_lsn;      /* LSN of first record in this txn */
    uint64_t last_lsn;       /* LSN of last record in this txn */
    uint16_t redo_count;     /* Number of redo-able records */
    uint16_t undo_count;     /* Number of undo-able records */
};

/* ============================================================================
 * Log record entry -- cached for redo/undo passes
 * ============================================================================ */

struct log_record {
    uint64_t lsn;
    uint64_t prev_lsn;
    uint64_t undo_next_lsn;
    uint32_t txn_id;
    uint16_t record_type;
    uint16_t redo_op;
    uint16_t undo_op;
    uint16_t redo_off;
    uint16_t redo_len;
    uint16_t undo_off;
    uint16_t undo_len;
    uint16_t record_off;     /* Target attribute offset */
    uint64_t target_lcn;     /* Target MFT inode / LCN */
    uint32_t data_len;       /* Total data length */
    uint64_t file_offset;    /* Offset within $LogFile where record starts */
};

/* ============================================================================
 * Internal helpers
 * ============================================================================ */

/* Read bytes from $LogFile */
static int recovery_log_read(struct ntfs_volume *vol, uint64_t offset,
                              uint32_t length, void *buffer)
{
    return (int)ntfs_read_data(vol, vol->log_runs, vol->log_run_count,
                                vol->log_size, offset, length, buffer);
}

/* Compute circular offset in the log data area */
static uint64_t recovery_circular_offset(struct ntfs_volume *vol, uint64_t pos)
{
    uint64_t data_area_size = vol->log_size - vol->log_data_start;
    if (data_area_size == 0) return vol->log_data_start;
    return vol->log_data_start + (pos % data_area_size);
}

/* Find or create a transaction table entry */
static struct recovery_txn *find_or_create_txn(struct recovery_txn *table,
                                                int *count, int max,
                                                uint32_t txn_id)
{
    int i;

    /* Search existing */
    for (i = 0; i < *count; i++) {
        if (table[i].txn_id == txn_id)
            return &table[i];
    }

    /* Create new entry */
    if (*count >= max)
        return NULL;

    i = (*count)++;
    ntfs_memset(&table[i], 0, sizeof(struct recovery_txn));
    table[i].txn_id = txn_id;
    table[i].state = TXN_STATE_ACTIVE;
    return &table[i];
}

/* ============================================================================
 * Phase 1: Analysis Pass
 *
 * Scan the $LogFile forward from the checkpoint LSN (obtained from the
 * restart area). For each valid log record:
 *   - Track transaction IDs and their states (active / committed / aborted)
 *   - Record first/last LSN per transaction
 *   - Count redo/undo operations
 *
 * Returns the number of log records found, or negative on error.
 * ============================================================================ */

static int analysis_pass(struct ntfs_volume *vol,
                          uint64_t checkpoint_lsn,
                          struct recovery_txn *txn_table,
                          int *txn_count,
                          struct log_record *records,
                          int *record_count,
                          int max_records)
{
    uint64_t scan_pos;
    uint64_t data_area_size;
    uint64_t scanned_bytes;
    uint8_t page_buf[LOG_DEFAULT_PAGE_SIZE];
    int total_records = 0;

    *txn_count = 0;
    *record_count = 0;

    if (vol->log_page_size != LOG_DEFAULT_PAGE_SIZE || vol->log_size <= vol->log_data_start) {
        klog(LOG_ERROR, "ntfs", "recovery: the log has no room for records");
        return NTFS_ERR_BAD_MAGIC;
    }
    data_area_size = vol->log_size - vol->log_data_start;

    /* Start scanning from the data area start.
     * Walk forward page by page looking for valid RCRD pages. */
    scan_pos = 0;
    scanned_bytes = 0;

    klog(LOG_DEBUG, "ntfs",
         "recovery: analysis pass from checkpoint LSN %llu",
         checkpoint_lsn);

    while (scanned_bytes < data_area_size &&
           total_records < max_records) {
        uint64_t page_offset;
        uint32_t magic;
        uint32_t page_pos;

        page_offset = recovery_circular_offset(vol, scan_pos);

        /* Read one log page */
        if (recovery_log_read(vol, page_offset,
                               (uint32_t)vol->log_page_size,
                               page_buf) != (int)vol->log_page_size)
            return NTFS_ERR_IO;

        magic = ntfs_le32(page_buf + 0x00);
        if (magic == BAAD_MAGIC ||
            (magic == RCRD_MAGIC && ntfs_apply_fixup(page_buf, (uint32_t)vol->log_page_size,
                                                     vol->bytes_per_sector) != NTFS_OK)) {
            /* What a torn page held is not known, so nothing may be forgotten. */
            klog(LOG_ERROR, "ntfs", "recovery: the log page at %llu is torn", page_offset);
            return NTFS_ERR_FIXUP;
        }
        if (magic != RCRD_MAGIC) {
            /* Not a record page -- skip */
            scan_pos += vol->log_page_size;
            scanned_bytes += vol->log_page_size;
            continue;
        }

        /* Scan records within this page.
         * Records start after the page header (typically offset 0x40). */
        page_pos = 0x40;  /* Standard RCRD header size */

        while (page_pos + LOG_REC_HEADER_SIZE <= vol->log_page_size &&
               total_records < max_records) {
            uint64_t rec_lsn;
            uint32_t rec_data_len;
            uint32_t rec_total_size;
            uint32_t rec_txn_id;
            uint16_t rec_type;
            uint16_t rec_redo_op;
            uint16_t rec_undo_op;
            struct recovery_txn *txn;
            struct log_record *lr;

            rec_lsn = ntfs_le64(page_buf + page_pos + LOG_REC_THIS_LSN_OFF);
            if (rec_lsn == 0)
                break;  /* No more records in this page */

            /* Skip records before checkpoint */
            rec_data_len = ntfs_le32(page_buf + page_pos +
                                      LOG_REC_DATA_LEN_OFF);
            rec_txn_id = ntfs_le32(page_buf + page_pos +
                                    LOG_REC_TXN_ID_OFF);
            rec_type = ntfs_le16(page_buf + page_pos +
                                  LOG_REC_RECORD_TYPE_OFF);
            rec_redo_op = ntfs_le16(page_buf + page_pos +
                                     LOG_REC_REDO_OP_OFF);
            rec_undo_op = ntfs_le16(page_buf + page_pos +
                                     LOG_REC_UNDO_OP_OFF);

            /* Compute total record size (header + redo data + undo data) */
            rec_total_size = LOG_REC_HEADER_SIZE + rec_data_len;
            rec_total_size = (rec_total_size + 7) & ~7u;  /* Align to 8 */

            if (rec_total_size == 0 || rec_total_size > vol->log_page_size)
                break;  /* Invalid record */

            /* Only process records at or after checkpoint LSN */
            if (rec_lsn >= checkpoint_lsn) {
                /* Update transaction table */
                txn = find_or_create_txn(txn_table, txn_count,
                                          RECOVERY_MAX_TXNS, rec_txn_id);
                if (txn) {
                    if (txn->first_lsn == 0 || rec_lsn < txn->first_lsn)
                        txn->first_lsn = rec_lsn;
                    if (rec_lsn > txn->last_lsn)
                        txn->last_lsn = rec_lsn;

                    /* Detect commit/abort:
                     * A commit record has redo=Noop, undo=Noop, type=Normal
                     * An abort record has redo=CompensationLogRecord */
                    if (rec_redo_op == NTFS_LOG_OP_NOOP &&
                        rec_undo_op == NTFS_LOG_OP_NOOP &&
                        rec_type == LOG_RECORD_TYPE_NORMAL) {
                        txn->state = TXN_STATE_COMMITTED;
                    } else if (rec_redo_op == NTFS_LOG_OP_COMPENSATION) {
                        txn->state = TXN_STATE_ABORTED;
                    } else {
                        if (rec_redo_op != NTFS_LOG_OP_NOOP)
                            txn->redo_count++;
                        if (rec_undo_op != NTFS_LOG_OP_NOOP)
                            txn->undo_count++;
                    }
                }

                /* Cache the log record for redo/undo passes */
                if (*record_count < max_records) {
                    lr = &records[*record_count];
                    lr->lsn = rec_lsn;
                    lr->prev_lsn = ntfs_le64(page_buf + page_pos +
                                              LOG_REC_PREV_LSN_OFF);
                    lr->undo_next_lsn = ntfs_le64(page_buf + page_pos +
                                                    LOG_REC_UNDO_NEXT_OFF);
                    lr->txn_id = rec_txn_id;
                    lr->record_type = rec_type;
                    lr->redo_op = rec_redo_op;
                    lr->undo_op = rec_undo_op;
                    lr->redo_off = ntfs_le16(page_buf + page_pos +
                                              LOG_REC_REDO_OFF_OFF);
                    lr->redo_len = ntfs_le16(page_buf + page_pos +
                                              LOG_REC_REDO_LEN_OFF);
                    lr->undo_off = ntfs_le16(page_buf + page_pos +
                                              LOG_REC_UNDO_OFF_OFF);
                    lr->undo_len = ntfs_le16(page_buf + page_pos +
                                              LOG_REC_UNDO_LEN_OFF);
                    lr->record_off = ntfs_le16(page_buf + page_pos +
                                                LOG_REC_RECORD_OFF);
                    lr->target_lcn = ntfs_le64(page_buf + page_pos +
                                                LOG_REC_TARGET_LCN_OFF);
                    lr->data_len = rec_data_len;
                    lr->file_offset = page_offset + page_pos;
                    (*record_count)++;
                }
            }

            total_records++;
            page_pos += rec_total_size;
        }

        scan_pos += vol->log_page_size;
        scanned_bytes += vol->log_page_size;
    }
    if (total_records >= max_records) {
        klog(LOG_ERROR, "ntfs", "recovery: more than %d records", (uint64_t)max_records);
        return NTFS_ERR_FULL;
    }

    klog(LOG_INFO, "ntfs",
         "recovery: analysis complete -- %d records, %d transactions",
         (uint64_t)total_records, (uint64_t)*txn_count);

    return total_records;
}

/* ============================================================================
 * Phases 2 and 3: Redo and Undo
 *
 * Redo walks forward and applies what committed transactions changed. Undo
 * walks backward and puts back what the unfinished ones had changed. Both write
 * the exact bytes the log holds, so either may run again.
 *
 * A change that cannot be applied is an error. The log is then kept and the
 * volume stays dirty: a change that was skipped would be lost with the log.
 * ============================================================================ */

/* Put `len` bytes, `off` into a log record, where the record says they go: in a
 * whole file record, or in one from record_off on. */
static int apply_logged_bytes(struct ntfs_volume *vol, const struct log_record *lr, uint16_t op,
                              uint16_t off, uint16_t len)
{
    int whole = op == NTFS_LOG_OP_INIT_FRS || op == NTFS_LOG_OP_DEALLOC_FRS;
    uint32_t page_size = (uint32_t)vol->log_page_size;
    uint32_t from = (uint32_t)(lr->file_offset % page_size) + off;
    uint32_t to = whole ? 0u : lr->record_off;
    struct ntfs_mft_header hdr;
    uint8_t *page, *rec;
    int rc = NTFS_OK;

    if ((!whole && op != NTFS_LOG_OP_UPDATE_RESIDENT) || len == 0 ||
        from + len > page_size || to + len > vol->frs_size) {
        klog(LOG_ERROR, "ntfs", "recovery: operation 0x%x at LSN %llu cannot be applied", (uint64_t)op, lr->lsn);
        return NTFS_ERR_BAD_RECORD;
    }

    page = (uint8_t *)kmalloc(page_size);
    rec = (uint8_t *)kmalloc(vol->frs_size);
    /* The page is read whole: the ends of its sectors are kept in its header. */
    if (!page || !rec ||
        recovery_log_read(vol, lr->file_offset - lr->file_offset % page_size, page_size, page) != (int)page_size)
        rc = NTFS_ERR_IO;
    else if (ntfs_apply_fixup(page, page_size, vol->bytes_per_sector) != NTFS_OK)
        rc = NTFS_ERR_FIXUP;
    else if (whole)
        ntfs_memset(rec, 0, vol->frs_size);
    else
        rc = ntfs_read_mft_record(vol, lr->target_lcn, rec, &hdr);

    if (rc == NTFS_OK) {
        ntfs_memcpy(rec + to, page + from, len);
        rc = ntfs_write_mft_record(vol, lr->target_lcn, rec);
    }
    if (page)
        kfree(page);
    if (rec)
        kfree(rec);
    return rc;
}

/* Apply every record of the transactions in `state`, forward to redo them or
 * backward to undo them. Returns how many, or the first error. */
static int replay_pass(struct ntfs_volume *vol, const struct recovery_txn *txn_table, int txn_count,
                       const struct log_record *records, int record_count, uint32_t state)
{
    int undo = state == TXN_STATE_ACTIVE;
    int applied = 0;
    int i, j, rc;

    for (i = 0; i < record_count; i++) {
        const struct log_record *lr = &records[undo ? record_count - 1 - i : i];
        uint16_t op = undo ? lr->undo_op : lr->redo_op;

        for (j = 0; j < txn_count && txn_table[j].txn_id != lr->txn_id; j++)
            ;
        if (j == txn_count) {
            klog(LOG_ERROR, "ntfs", "recovery: transaction %u was not tracked", (uint64_t)lr->txn_id);
            return NTFS_ERR_FULL;
        }
        if (txn_table[j].state != state || op == NTFS_LOG_OP_NOOP || op == NTFS_LOG_OP_COMPENSATION)
            continue;
        rc = undo ? apply_logged_bytes(vol, lr, op, lr->undo_off, lr->undo_len)
                  : apply_logged_bytes(vol, lr, op, lr->redo_off, lr->redo_len);
        if (rc != NTFS_OK)
            return rc;
        applied++;
    }
    klog(LOG_INFO, "ntfs", undo ? "recovery: %d changes undone" : "recovery: %d changes redone", (uint64_t)applied);
    return applied;
}

/* ============================================================================
 * Clear the dirty flag in $Volume (inode 3)
 *
 * Read $Volume's MFT record, find $VOLUME_INFORMATION (type 0x70),
 * clear bit 0 of the flags word, write back.
 * ============================================================================ */

static int clear_dirty_flag(struct ntfs_volume *vol)
{
    uint8_t *rec;
    struct ntfs_mft_header hdr;
    struct ntfs_attr_header ah;
    const uint8_t *attr;
    int rc;

    rec = (uint8_t *)kmalloc(vol->frs_size);
    if (!rec)
        return NTFS_ERR_IO;

    rc = ntfs_read_mft_record(vol, NTFS_INODE_VOLUME, rec, &hdr);
    if (rc != NTFS_OK) {
        kfree(rec);
        return rc;
    }

    /* Find $VOLUME_INFORMATION */
    attr = ntfs_attr_find(rec, &hdr, NTFS_ATTR_VOLUME_INFO, &ah);
    if (!attr || ah.non_resident || ah.content_length < 12) {
        klog(LOG_WARN, "ntfs",
             "recovery: cannot find $VOLUME_INFORMATION to clear dirty flag");
        kfree(rec);
        return NTFS_ERR_BAD_MAGIC;
    }

    /* Clear the dirty flag (bit 0 of the flags word at offset 10) */
    {
        uint8_t *vi_data = (uint8_t *)(attr + ah.content_offset);
        uint16_t flags = ntfs_le16(vi_data + VOLUME_INFO_FLAGS_OFF);

        if (flags & NTFS_VOLUME_FLAG_DIRTY) {
            flags &= (uint16_t)~NTFS_VOLUME_FLAG_DIRTY;
            ntfs_le16_write(vi_data + VOLUME_INFO_FLAGS_OFF, flags);

            rc = ntfs_write_mft_record(vol, NTFS_INODE_VOLUME, rec);
            if (rc != NTFS_OK) {
                klog(LOG_ERROR, "ntfs",
                     "recovery: failed to write $Volume (rc=%d)",
                     (uint64_t)rc);
                kfree(rec);
                return rc;
            }

            klog(LOG_INFO, "ntfs", "Volume dirty flag cleared");
        }
        vol->volume_dirty = 0;
    }

    kfree(rec);
    return NTFS_OK;
}

/* ============================================================================
 * Reset $LogFile restart area for fresh writes
 *
 * After recovery, update the restart area to point to the current
 * write position and clear old log records.
 * ============================================================================ */

static int reset_logfile(struct ntfs_volume *vol)
{
    int rc = ntfs_log_set_restart(vol, vol->log_current_lsn, 1);

    if (rc != NTFS_OK)
        return rc;
    vol->log_write_pos = 0;
    klog(LOG_INFO, "ntfs", "$LogFile restart area reset for fresh writes");
    return NTFS_OK;
}

/* ============================================================================
 * ntfs_recovery_replay -- Main entry point
 *
 * Called during mount when vol->volume_dirty is set.
 * Orchestrates the three-phase ARIES recovery:
 *   1. Analysis -- build transaction and dirty page tables
 *   2. Redo -- replay committed ops
 *   3. Undo -- roll back uncommitted ops
 *
 * After recovery, clears the dirty flag and resets $LogFile.
 * ============================================================================ */

int ntfs_recovery_replay(struct ntfs_volume *vol)
{
    struct recovery_txn *txn_table;
    struct log_record *records;
    int txn_count = 0;
    int record_count = 0;
    int committed_count = 0;
    int active_count = 0;
    uint64_t checkpoint_lsn = 0;
    int total_scanned;
    int redo_count;
    int undo_count;
    int i;
    int rc;

    if (!vol)
        return NTFS_ERR_IO;

    if (!vol->volume_dirty) {
        klog(LOG_DEBUG, "ntfs",
             "recovery: volume is clean -- no recovery needed");
        return NTFS_OK;
    }

    if (!vol->journal_loaded) {
        klog(LOG_ERROR, "ntfs",
             "recovery: journal not loaded -- cannot replay");
        return NTFS_ERR_IO;
    }

    klog(LOG_WARN, "ntfs",
         "=== NTFS Recovery: volume dirty flag set -- starting replay ===");

    /* Get checkpoint LSN from restart area */
    checkpoint_lsn = 0; /* Start from beginning if no checkpoint */
    /* TODO: Read client's oldest_lsn from restart area for proper checkpoint.
     * For now, scanning from LSN 0 catches all records. */

    /* Allocate tables -- use kmalloc since these are transient */
    txn_table = (struct recovery_txn *)kmalloc(
        RECOVERY_MAX_TXNS * sizeof(struct recovery_txn));
    records = (struct log_record *)kmalloc(
        RECOVERY_MAX_RECORDS * sizeof(struct log_record));

    if (!txn_table || !records) {
        klog(LOG_ERROR, "ntfs",
             "recovery: failed to allocate recovery tables");
        if (txn_table) kfree(txn_table);
        if (records) kfree(records);
        return NTFS_ERR_IO;
    }

    ntfs_memset(txn_table, 0,
                RECOVERY_MAX_TXNS * sizeof(struct recovery_txn));
    ntfs_memset(records, 0,
                RECOVERY_MAX_RECORDS * sizeof(struct log_record));

    /* ---- Phase 1: Analysis ---- */
    total_scanned = analysis_pass(vol, checkpoint_lsn,
                                   txn_table, &txn_count,
                                   records, &record_count,
                                   RECOVERY_MAX_RECORDS);
    if (total_scanned < 0) {
        /* Nothing is replayed from part of a log, and the volume stays dirty. */
        klog(LOG_ERROR, "ntfs", "recovery: the log cannot be read (rc=%d)", (uint64_t)total_scanned);
        kfree(txn_table);
        kfree(records);
        return total_scanned;
    }

    /* Count committed vs active transactions */
    for (i = 0; i < txn_count; i++) {
        if (txn_table[i].state == TXN_STATE_COMMITTED)
            committed_count++;
        else if (txn_table[i].state == TXN_STATE_ACTIVE)
            active_count++;
    }

    klog(LOG_INFO, "ntfs",
         "recovery: %d records scanned, %d committed txns, %d active txns",
         (uint64_t)total_scanned, (uint64_t)committed_count,
         (uint64_t)active_count);

    /* ---- Phase 2: Redo ---- */
    redo_count = replay_pass(vol, txn_table, txn_count, records, record_count, TXN_STATE_COMMITTED);

    /* ---- Phase 3: Undo ---- */
    undo_count = redo_count < 0 ? redo_count :
                 replay_pass(vol, txn_table, txn_count, records, record_count, TXN_STATE_ACTIVE);

    /* Free recovery tables */
    kfree(txn_table);
    kfree(records);

    /* ---- What was replayed, then the log, then the dirty flag ----
     * Each is on the disk before the next, so a cut or an error at any point
     * leaves a volume that is recovered again. */
    rc = undo_count < 0 ? undo_count : NTFS_OK;
    if (rc == NTFS_OK)
        rc = blkdev_sync(vol->dev) == 0 ? reset_logfile(vol) : NTFS_ERR_IO;
    if (rc == NTFS_OK)
        rc = clear_dirty_flag(vol);

    if (rc != NTFS_OK) {
        klog(LOG_ERROR, "ntfs", "recovery: not finished, the volume stays dirty (rc=%d)", (uint64_t)rc);
        return rc;
    }

    klog(LOG_INFO, "ntfs",
         "[NTFS] Recovery complete: %u transactions replayed, "
         "%u rolled back",
         (uint64_t)redo_count, (uint64_t)undo_count);

    return NTFS_OK;
}
