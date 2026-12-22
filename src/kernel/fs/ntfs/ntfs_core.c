/* ============================================================================
 * ntfs_core.c -- NTFS Boot Sector / BPB Parsing
 *
 * Reads the first sector (LBA 0) of an NTFS partition, validates the
 * OEM ID ("NTFS    "), extracts all critical BPB fields, and locates
 * the $MFT.  This is the foundation for all subsequent NTFS operations.
 *
 * Reference: NTFS Documentation (unofficial), Microsoft NTFS.sys behavior.
 * ============================================================================ */

#include "kernel/fs/ntfs.h"
#include "kernel/fs/ntfs_internal.h"
#include "kernel/drivers/blkdev.h"
#include "kernel/mm/heap.h"
#include "kernel/mm/pmm.h"
#include "kernel/klog.h"

/* ---- Probe: check if sector 0 has NTFS OEM ID ---- */

/* Expected OEM ID at offset 0x03: "NTFS    " (4 letters + 4 spaces) */
static const uint8_t ntfs_oem_id[8] = { 'N','T','F','S',' ',' ',' ',' ' };

int ntfs_probe(const uint8_t *sector)
{
    /* Check OEM ID at offset 0x03 */
    if (ntfs_memcmp(sector + 0x03, ntfs_oem_id, 8) != 0)
        return 0;

    /* Validate boot signature 0x55AA at offset 0x1FE */
    if (sector[0x1FE] != 0x55 || sector[0x1FF] != 0xAA)
        return 0;

    return 1;
}

/* ---- Decode the Clusters-Per-FRS / Clusters-Per-Index quirk ----
 * If the 1-byte signed value at offset 0x40 (or 0x44) is positive,
 * the record size = value × cluster_size.
 * If negative, the record size = 2^|value| (e.g., 0xF6 = −10 → 1024). */

static uint32_t decode_record_size(int8_t raw, uint32_t cluster_size)
{
    if (raw > 0) {
        return (uint32_t)raw * cluster_size;
    }
    /* Negative: 2^|raw| */
    int shift = -raw;
    if (shift > 31)
        shift = 31; /* Sanity cap */
    return (uint32_t)1 << shift;
}

/* ---- Public API ---- */

struct ntfs_volume *ntfs_init(const struct blkdev *dev)
{
    uint8_t sector[512];
    struct ntfs_volume *vol;
    uint16_t bps;
    uint8_t  spc;
    int8_t   clusters_per_frs_raw;
    int8_t   clusters_per_index_raw;

    if (!dev) {
        klog(LOG_DEBUG, "ntfs", "ntfs_init: NULL device");
        return NULL;
    }
    /* The boot sector is read into 512 bytes and a device read returns one
     * whole logical sector, so other sizes are refused before the first read. */
    if (dev->sector_size != 512u) {
        klog(LOG_WARN, "ntfs", "NTFS: %u-byte logical sectors not supported yet",
             (uint64_t)dev->sector_size);
        return NULL;
    }

    /* Read sector 0 (boot sector) */
    if (blkdev_read(dev, 0, 1, sector) != 0) {
        klog(LOG_DEBUG, "ntfs", "Failed to read boot sector");
        return NULL;
    }

    /* Validate OEM ID at offset 0x03 */
    if (ntfs_memcmp(sector + 0x03, ntfs_oem_id, 8) != 0) {
        klog(LOG_DEBUG, "ntfs", "OEM ID mismatch (not NTFS)");
        return NULL;
    }

    /* Validate boot signature */
    if (sector[0x1FE] != 0x55 || sector[0x1FF] != 0xAA) {
        klog(LOG_DEBUG, "ntfs", "Invalid boot signature");
        return NULL;
    }

    /* Extract BPB fields */
    bps = ntfs_le16(sector + 0x0B);
    spc = sector[0x0D];

    /* Sanity checks */
    /* The BPB sector must be the device sector: every record read is sized
     * in device sectors, so a BPB claiming smaller sectors would overrun the
     * record buffers. */
    if (bps != dev->sector_size) {
        klog(LOG_DEBUG, "ntfs", "bytes_per_sector %u differs from the device's %u",
             (uint64_t)bps, (uint64_t)dev->sector_size);
        return NULL;
    }
    if (spc == 0 || (spc & (spc - 1)) != 0) {
        klog(LOG_DEBUG, "ntfs", "Invalid sectors_per_cluster: %u", (uint64_t)spc);
        return NULL;
    }

    /* Allocate volume context -- kmalloc does NOT zero memory, so we must
     * memset to ensure spinlocks (bitmap_lock, mft_alloc_lock) start
     * unlocked (0) and all pointers/flags start NULL/false. */
    vol = (struct ntfs_volume *)kmalloc(sizeof(struct ntfs_volume));
    if (!vol) {
        klog(LOG_DEBUG, "ntfs", "Failed to allocate ntfs_volume");
        return NULL;
    }
    ntfs_memset(vol, 0, sizeof(struct ntfs_volume));

    vol->dev = dev;
    vol->bytes_per_sector = bps;
    vol->sectors_per_cluster = spc;
    vol->cluster_size = (uint32_t)bps * (uint32_t)spc;

    /* Total sectors (64-bit at offset 0x28) */
    vol->total_sectors = ntfs_le64(sector + 0x28);

    /* MFT location */
    vol->mft_lcn     = ntfs_le64(sector + 0x30);
    vol->mftmirr_lcn = ntfs_le64(sector + 0x38);

    /* File Record Segment size (offset 0x40, signed 1-byte) */
    clusters_per_frs_raw = (int8_t)sector[0x40];
    vol->frs_size = decode_record_size(clusters_per_frs_raw, vol->cluster_size);

    /* Index record size (offset 0x44, same signed encoding) */
    clusters_per_index_raw = (int8_t)sector[0x44];
    vol->index_size = decode_record_size(clusters_per_index_raw, vol->cluster_size);

    /* Record sizes are powers of two of at least one sector (the decode
     * yields powers of two). File records are read into kmalloc buffers, so
     * at most 4 KiB; index records at most 64 KiB (NTFS limit). */
    if (vol->frs_size < bps || vol->frs_size > NTFS_MAX_FRS_SIZE ||
        vol->index_size < bps || vol->index_size > NTFS_MAX_INDEX_SIZE) {
        klog(LOG_DEBUG, "ntfs", "Invalid record sizes: FRS %u, INDX %u",
             (uint64_t)vol->frs_size, (uint64_t)vol->index_size);
        kfree(vol);
        return NULL;
    }

    /* Volume serial number (offset 0x48, 8 bytes LE) */
    vol->volume_serial = ntfs_le64(sector + 0x48);

    /* MFT byte offset = LCN × cluster_size */
    vol->mft_byte_offset = vol->mft_lcn * (uint64_t)vol->cluster_size;

    /* Log volume information */
    klog(LOG_INFO, "ntfs",
         "Volume: %u sectors, cluster=%u bytes, MFT at LCN %u (byte 0x%x)",
         vol->total_sectors, (uint64_t)vol->cluster_size,
         vol->mft_lcn, vol->mft_byte_offset);

    klog(LOG_INFO, "ntfs",
         "FRS size=%u bytes, INDX size=%u bytes, serial=0x%x",
         (uint64_t)vol->frs_size, (uint64_t)vol->index_size,
         vol->volume_serial);

    return vol;
}

void ntfs_volume_free(struct ntfs_volume *vol)
{
    if (!vol)
        return;
    ntfs_cache_free(vol);
    if (vol->bitmap_data)
        pmm_free_contiguous((uintptr_t)mm_hhdm_to_phys(vol->bitmap_data), vol->bitmap_data_pages);
    if (vol->upcase_table)
        pmm_free_contiguous((uintptr_t)mm_hhdm_to_phys(vol->upcase_table), (NTFS_UPCASE_TABLE_SIZE + 4095u) / 4096u);
    if (vol->bitmap_runs)
        kfree(vol->bitmap_runs);
    if (vol->mft_data_runs)
        kfree(vol->mft_data_runs);
    if (vol->mft_bitmap_runs)
        kfree(vol->mft_bitmap_runs);
    if (vol->log_runs)
        kfree(vol->log_runs);
    kfree(vol);
}
