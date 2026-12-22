/* ============================================================================
 * ntfs_runlist.c -- Data Run Decoder (§4.1)
 *
 * Decodes the variable-length run-list encoding used by non-resident
 * NTFS attributes. Each run maps a range of Virtual Cluster Numbers (VCNs)
 * to a starting Logical Cluster Number (LCN) and a length.
 * ============================================================================ */

#include "kernel/fs/ntfs.h"
#include "kernel/klog.h"
#include "kernel/fs/ntfs_internal.h"

/* Read N bytes as an unsigned integer (little-endian, N ≤ 8) */
static uint64_t read_unsigned(const uint8_t *p, int n)
{
    uint64_t val = 0;
    int i;
    for (i = 0; i < n && i < 8; i++)
        val |= (uint64_t)p[i] << (i * 8);
    return val;
}

/* Read N bytes as a signed integer (little-endian, sign-extended, N ≤ 8) */
static int64_t read_signed(const uint8_t *p, int n)
{
    uint64_t val = 0;
    int i;
    for (i = 0; i < n && i < 8; i++)
        val |= (uint64_t)p[i] << (i * 8);

    /* Sign-extend: if the high bit of the last byte is set, fill upper bits */
    if (n > 0 && n < 8 && (p[n - 1] & 0x80)) {
        uint64_t mask = ~((1ULL << (n * 8)) - 1);
        val |= mask;
    }
    return (int64_t)val;
}

int ntfs_decode_data_runs(const uint8_t *attr, struct ntfs_data_run *runs,
                          int max_runs, struct ntfs_nonres_header *nrhdr)
{
    const uint8_t *p, *end;
    uint16_t run_off;
    uint64_t vcn;
    int64_t  prev_lcn = 0;
    int      count = 0;
    uint8_t  header;

    if (!attr || !runs || max_runs <= 0)
        return -1;

    /* Verify this is a non-resident attribute */
    if (attr[0x08] != 1)
        return -1;

    /* Parse non-resident header fields */
    run_off = ntfs_le16(attr + 0x20);

    if (nrhdr) {
        nrhdr->start_vcn    = ntfs_le64(attr + 0x10);
        nrhdr->last_vcn     = ntfs_le64(attr + 0x18);
        nrhdr->data_run_off = run_off;
        nrhdr->compression_unit = ntfs_le16(attr + 0x22);
        nrhdr->alloc_size   = ntfs_le64(attr + 0x28);
        nrhdr->real_size    = ntfs_le64(attr + 0x30);
        nrhdr->init_size    = ntfs_le64(attr + 0x38);
    }

    /* Starting VCN for run tracking */
    vcn = ntfs_le64(attr + 0x10);

    /* Point to the start of the run-list data */
    if (vcn > NTFS_MAX_CLUSTERS || run_off < NTFS_NONRES_HEADER_SIZE || run_off >= ntfs_le32(attr + 0x04))
        return -1;
    p = attr + run_off;
    end = attr + ntfs_le32(attr + 0x04);

    /* Walk the run-list to its end mark. One that has none, or more runs than
     * the caller has room for, is refused: a short list would read as a short file. */
    for (;;) {
        int len_size;
        int off_size;
        uint64_t run_length;
        int64_t  run_offset;

        if (p >= end)
            return -1;
        header = *p;
        if (header == 0x00)
            break;  /* End of run-list */
        if (count >= max_runs) {
            klog(LOG_WARN, "ntfs", "run list: more than %d runs", (uint64_t)max_runs);
            return -1;
        }

        len_size = header & 0x0F;
        off_size = (header >> 4) & 0x0F;

        if (len_size == 0 || len_size > 8 || off_size > 8)
            return -1;  /* Corrupt run-list */

        p++;  /* Advance past header byte */
        if (len_size + off_size > end - p)
            return -1;

        /* Read run length (unsigned) */
        run_length = read_unsigned(p, len_size);
        p += len_size;

        /* Read run offset (signed, relative) -- or sparse if off_size == 0 */
        if (off_size > 0) {
            run_offset = read_signed(p, off_size);
            p += off_size;

            prev_lcn = (int64_t)((uint64_t)prev_lcn + (uint64_t)run_offset);
            if (prev_lcn < 0 || (uint64_t)prev_lcn > NTFS_MAX_CLUSTERS)
                return -1;
            runs[count].lcn = (uint64_t)prev_lcn;
        } else {
            /* Sparse run -- no disk location, reads as zeros */
            runs[count].lcn = NTFS_LCN_SPARSE;
        }

        /* A run of no clusters, or one past any volume, is damage: its bytes
         * would not fit 64 bits, and a reader would never get past it. */
        if (run_length == 0 || run_length > NTFS_MAX_CLUSTERS - vcn)
            return -1;
        runs[count].vcn_start = vcn;
        runs[count].length    = run_length;

        vcn += run_length;
        count++;
    }

    /* The runs cover what the attribute says they do; with none it says -1. */
    if (count != 0 && vcn != ntfs_le64(attr + 0x18) + 1u)
        return -1;
    return count;
}
