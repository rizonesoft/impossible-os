/* blk_api.c -- Public API: read, write, flush, capacity, serial, lifetime */

#include "kernel/drivers/virtio/blk_internal.h"

/* ---- Public API ---- */

/* VirtIO request sectors and the capacity field are 512-byte units (VirtIO
 * 1.2 section 5.2.6) whatever blk_size is, while the public API counts in the
 * device's logical blocks (blk_size bytes, the blkdev sector). 512-byte
 * sectors per logical block: 1 unless blk_size is a larger power of two. */
int virtio_blk_is_read_only(void)
{
    return is_read_only ? 1 : 0;
}

uint32_t virtio_blk_sectors_per_block(void)
{
    uint32_t bs = topo.blk_size;

    if (bs > 512u && (bs & (bs - 1u)) == 0 && bs <= 65536u)
        return bs / 512u;
    return 1u;
}

/* Capacity in logical blocks, the unit every public call takes. */
uint64_t virtio_blk_block_count(void)
{
    return disk_capacity / virtio_blk_sectors_per_block();
}

static int virtio_blk_read_held(uint64_t lba, uint32_t count, void *buffer)
{
    int ret;
    int retry;
    uint32_t spb = virtio_blk_sectors_per_block();

    /* An offline device refuses every read, a prefetched range included. */
    if (!blk_initialized)
        return -1;

    /* The prefetch and merge layers keep 512-byte sector numbers; on larger
     * logical blocks each read goes straight to the device. */
    if (spb == 1u && prefetch_try_read(lba, count, buffer))
        return 0;

    /* Check for merge opportunity with previous read */
    if (spb == 1u) {
        uint64_t merged_sector;
        uint32_t merged_count;
        int merge_dir = merge_try_coalesce(VIRTIO_BLK_T_IN, lba, count,
                                           buffer, &merged_sector,
                                           &merged_count);
        if (merge_dir > 0) {
            ret = merge_execute_read(merge_dir, lba, count, buffer,
                                     merged_sector, merged_count);
            if (ret == VIRTIO_IO_OK) {
                prefetch_after_read(lba, count);
                return 0;
            }
            /* Merge read failed -- fall through to normal path */
        }
    }

    for (retry = 0; retry <= VIRTIO_BLK_MAX_RETRIES; retry++) {
        ret = virtio_blk_do_io(VIRTIO_BLK_T_IN, lba * spb, count * topo.blk_size, buffer);
        if (ret == VIRTIO_IO_OK) {
            /* Record history and potentially trigger prefetch */
            if (spb == 1u)
                prefetch_after_read(lba, count);
            return 0;
        }
        if (ret == VIRTIO_IO_UNSUPP) {
            klog(LOG_DEBUG, "virtio", "Read: unsupported (lba=%u)",
                   (uint64_t)lba);
            return -1;
        }
        if (ret == VIRTIO_IO_TIMEOUT) {
            klog(LOG_DEBUG, "virtio", "Read: timeout (the device was reset under the gate)");
            return -1;
        }
        /* IOERR -- retry */
        if (retry < VIRTIO_BLK_MAX_RETRIES) {
            klog(LOG_DEBUG, "virtio", "Read: I/O error, retry %u/%u (lba=%u)",
                   ((uint64_t)retry + 1), (uint64_t)VIRTIO_BLK_MAX_RETRIES,
                   (uint64_t)lba);
        }
    }
    klog(LOG_DEBUG, "virtio", "Read: failed after %u retries (lba=%u)",
           (uint64_t)VIRTIO_BLK_MAX_RETRIES, (uint64_t)lba);
    return -1;
}

/* The blocks one request may carry, of `count` left: a device can name the
 * most bytes it takes in one (size_max, 0 for no limit), and no caller knows
 * that number. */
uint32_t virtio_blk_piece(uint32_t size_max, uint32_t blk_size, uint32_t count)
{
    const uint32_t most = blk_size != 0 ? size_max / blk_size : 0;

    return most != 0 && count > most ? most : count;
}

/* Held across the prefetch and merge state as well as the request: the
 * device gate serialises a cache hit, a refill and a write's invalidation,
 * so a read never returns bytes a completed write replaced. */
int virtio_blk_read(uint64_t lba, uint32_t count, void *buffer)
{
    uint16_t qi;
    int rc;

    if (virtio_blk_queue_enter(&qi) != 0)
        return -1;
    do {
        const uint32_t n = virtio_blk_piece(topo.size_max, topo.blk_size, count);

        rc = virtio_blk_read_held(lba, n, buffer);
        lba += n;
        count -= n;
        buffer = (void *)((uintptr_t)buffer + (uint64_t)n * topo.blk_size);
    } while (rc == 0 && count != 0);
    virtio_blk_queue_exit(qi);
    return rc;
}

static int virtio_blk_write_held(uint64_t lba, uint32_t count, const void *buffer)
{
    int ret;
    int retry;

    uint32_t spb = virtio_blk_sectors_per_block();

    if (is_read_only)
        return -1;  /* Device is read-only */

    /* Invalidate prefetch buffer if write overlaps it (512-byte media only;
     * nothing is prefetched on larger logical blocks) */
    if (spb == 1u)
        prefetch_invalidate(lba, count);

    for (retry = 0; retry <= VIRTIO_BLK_MAX_RETRIES; retry++) {
        ret = virtio_blk_do_io(VIRTIO_BLK_T_OUT, lba * spb, count * topo.blk_size,
                               (void *)buffer);
        if (ret == VIRTIO_IO_OK)
            return 0;
        if (ret == VIRTIO_IO_UNSUPP) {
            klog(LOG_DEBUG, "virtio", "Write: unsupported (lba=%u)",
                   (uint64_t)lba);
            return -1;
        }
        if (ret == VIRTIO_IO_TIMEOUT) {
            klog(LOG_DEBUG, "virtio", "Write: timeout (the device was reset under the gate)");
            return -1;
        }
        if (retry < VIRTIO_BLK_MAX_RETRIES) {
            klog(LOG_DEBUG, "virtio", "Write: I/O error, retry %u/%u (lba=%u)",
                   ((uint64_t)retry + 1), (uint64_t)VIRTIO_BLK_MAX_RETRIES,
                   (uint64_t)lba);
        }
    }
    klog(LOG_DEBUG, "virtio", "Write: failed after %u retries (lba=%u)",
           (uint64_t)VIRTIO_BLK_MAX_RETRIES, (uint64_t)lba);
    return -1;
}

/* Held across the prefetch and merge state as well as the request: the
 * device gate serialises a cache hit, a refill and a write's invalidation,
 * so a read never returns bytes a completed write replaced. */
int virtio_blk_write(uint64_t lba, uint32_t count, const void *buffer)
{
    uint16_t qi;
    int rc;

    if (virtio_blk_queue_enter(&qi) != 0)
        return -1;
    do {
        const uint32_t n = virtio_blk_piece(topo.size_max, topo.blk_size, count);

        rc = virtio_blk_write_held(lba, n, buffer);
        lba += n;
        count -= n;
        buffer = (const void *)((uintptr_t)buffer + (uint64_t)n * topo.blk_size);
    } while (rc == 0 && count != 0);
    virtio_blk_queue_exit(qi);
    return rc;
}

/* ---- Force Unit Access (FUA) Write ---- */
static int virtio_blk_write_fua_held(uint64_t lba, uint32_t count, const void *buffer)
{
    int ret;

    if (is_read_only)
        return -1;

    if (!fua_enabled) {
        /* FUA disabled -- normal write, no flush */
        return virtio_blk_write(lba, count, buffer);
    }

    /* Invalidate prefetch buffer */
    if (virtio_blk_sectors_per_block() == 1u)
        prefetch_invalidate(lba, count);

    if (has_fua) {
        /* Device supports per-request FUA -- set FUA flag in type field */
        ret = virtio_blk_do_io(VIRTIO_BLK_T_OUT | VIRTIO_BLK_T_FUA_FLAG,
                               lba * virtio_blk_sectors_per_block(),
                               count * topo.blk_size, (void *)buffer);
        if (ret == VIRTIO_IO_OK) {
            fua_writes++;
            return 0;
        }
        /* If FUA fails, try normal write + flush as fallback */
    }

    /* Fallback: normal write + full flush for equivalent durability */
    ret = virtio_blk_write(lba, count, buffer);
    if (ret != 0)
        return ret;

    if (has_flush) {
        ret = virtio_blk_flush();
        if (ret != 0)
            return ret;
    }

    fua_fallback_writes++;
    return 0;
}

/* Held across the prefetch and merge state as well as the request: the
 * device gate serialises a cache hit, a refill and a write's invalidation,
 * so a read never returns bytes a completed write replaced. */
int virtio_blk_write_fua(uint64_t lba, uint32_t count, const void *buffer)
{
    uint16_t qi;
    int rc;

    if (virtio_blk_queue_enter(&qi) != 0)
        return -1;
    rc = virtio_blk_write_fua_held(lba, count, buffer);
    virtio_blk_queue_exit(qi);
    return rc;
}

int virtio_blk_set_write_cache(int enable)
{
    if (!blk_initialized || !has_config_wce)
        return -1;

    if (!blk_dev.device_cfg)
        return -1;

    /* Write the writeback field at device config offset 0x20 */
    volatile uint8_t *wb = (volatile uint8_t *)
        (blk_dev.device_cfg + VIRTIO_BLK_CFG_WRITEBACK);
    mmio_write8(wb, enable ? 1 : 0);

    klog(LOG_DEBUG, "virtio", "Write cache mode: %s",
           enable ? "writeback" : "writethrough");

    return 0;
}

uint64_t virtio_blk_capacity(void)
{
    return disk_capacity;
}

int virtio_blk_present(void)
{
    return blk_initialized;
}

uint16_t virtio_blk_num_queues(void)
{
    return num_queues;
}

uint32_t virtio_blk_block_size(void)
{
    return topo.blk_size;
}

const struct virtio_blk_topology *virtio_blk_topology(void)
{
    return &topo;
}

int virtio_blk_get_id(char *buf, uint32_t len)
{
    char tmp[VIRTIO_BLK_ID_BYTES];
    uint32_t i;
    int ret;

    if (!blk_initialized || !buf || len == 0)
        return -1;

    /* Zero the temp buffer -- device may not write all 20 bytes */
    for (i = 0; i < VIRTIO_BLK_ID_BYTES; i++)
        tmp[i] = 0;

    /* GET_ID: 3-descriptor chain -- header (type=8, sector=0) +
     * 20-byte device-writable buffer + status byte.
     * do_io sets F_WRITE on data descriptor for all non-OUT types. */
    ret = virtio_blk_do_io(VIRTIO_BLK_T_GET_ID, 0, VIRTIO_BLK_ID_BYTES, tmp);
    if (ret != 0)
        return -1;

    /* Copy and null-terminate */
    for (i = 0; i < len - 1 && i < VIRTIO_BLK_ID_BYTES; i++)
        buf[i] = tmp[i];
    buf[i] = '\0';

    return 0;
}

int virtio_blk_get_lifetime(struct virtio_blk_lifetime *out)
{
    uint8_t tmp[6];
    uint32_t i;
    int ret;

    if (!blk_initialized || !out)
        return -1;

    if (!has_lifetime)
        return 1;  /* Not supported */

    /* Zero the temp buffer */
    for (i = 0; i < sizeof(tmp); i++)
        tmp[i] = 0;

    /* GET_LIFETIME: 3-descriptor chain -- header (type=10, sector=0) +
     * 6-byte device-writable buffer + status byte.
     * do_io sets F_WRITE on data descriptor for all non-OUT types. */
    ret = virtio_blk_do_io(VIRTIO_BLK_T_GET_LIFETIME, 0, sizeof(tmp), tmp);
    if (ret != 0)
        return -1;

    /* Parse little-endian fields */
    out->pre_eol_info = (uint16_t)tmp[0] | ((uint16_t)tmp[1] << 8);
    out->device_lifetime_est_typ_a = (uint16_t)tmp[2] | ((uint16_t)tmp[3] << 8);
    out->device_lifetime_est_typ_b = (uint16_t)tmp[4] | ((uint16_t)tmp[5] << 8);

    return 0;
}

const char *virtio_blk_serial(void)
{
    return device_serial;
}


