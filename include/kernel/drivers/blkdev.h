/* ============================================================================
 * blkdev.h -- Block Device Abstraction Layer
 *
 * Provides a unified interface for all block devices (ATA, VirtIO-blk, AHCI).
 * Each driver registers its device(s) at init time. Filesystem code uses
 * blkdev_read/write() without knowing which hardware driver backs the device.
 *
 * Device naming: "ata0", "virtio0", "sata0", "sata1", etc.
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* Maximum registered block devices */
#define BLKDEV_MAX  1024   /* entries; chunked, allocated on demand (blkdev.c) */

/* Block device read/write/flush function pointer types */
typedef int (*blkdev_read_fn)(uint64_t lba, uint32_t count, void *buf,
                               void *driver_data);
typedef int (*blkdev_write_fn)(uint64_t lba, uint32_t count, const void *buf,
                                void *driver_data);
typedef int (*blkdev_flush_fn)(void *driver_data);
typedef int (*blkdev_discard_fn)(uint64_t sector, uint32_t num_sectors,
                                 void *driver_data);
/* Controller-level clean shutdown (e.g. NVMe CC.SHN). NULL = nothing to do. */
typedef int (*blkdev_shutdown_fn)(void *driver_data);

/* Block device descriptor */
struct blkdev {
    char         name[16];       /* Human-readable name ("sata0", "virtio0") */
    uint32_t     sector_size;    /* Bytes per sector (typically 512) */
    uint64_t     sector_count;   /* Total sectors */
    blkdev_read_fn  read;        /* Driver read function */
    blkdev_write_fn write;       /* Driver write function */
    blkdev_flush_fn flush;       /* Driver flush function (NULL = no cache) */
    blkdev_discard_fn discard;   /* Driver discard/TRIM function (NULL = none) */
    blkdev_shutdown_fn shutdown; /* Controller clean shutdown (NULL = none) */
    void        *driver_data;    /* Opaque pointer passed to callbacks */
    uint8_t      active;         /* 1 if registered and valid */
};

/* ---- API ---- */

/* 1 when the device's logical sector size is one a caller can buffer: a
 * power of two from 512 to 4096 bytes. A one-sector read always transfers a
 * whole logical sector, so every caller sizes its buffer from this value. */
static inline int blkdev_sector_size_ok(const struct blkdev *dev)
{
    uint32_t ss = dev ? dev->sector_size : 0;
    return ss >= 512u && ss <= 4096u && (ss & (ss - 1u)) == 0;
}

/* 1 when the device accepts writes. A device registered without a write
 * callback is read-only (a partition published from a GPT copy that may be
 * stale), and a filesystem mounts it read-only. */
static inline int blkdev_writable(const struct blkdev *dev)
{
    return dev && dev->write;
}

/* Register a block device. Returns 0 on success, -1 if full. */
int blkdev_register(const struct blkdev *dev);

/* Unregister a block device by name. Marks it inactive.
 * Returns 0 on success, -1 if not found. */
int blkdev_unregister(const char *name);

/* Look up a block device by name. Returns pointer or NULL if not found. */
const struct blkdev *blkdev_get(const char *name);

/* Look up a block device by index (0-based). Returns pointer or NULL. */
const struct blkdev *blkdev_get_by_index(int index);

/* Read 'count' sectors starting at LBA into 'buf'.
 * Returns 0 on success, -1 on error. */
int blkdev_read(const struct blkdev *dev, uint64_t lba, uint32_t count,
                void *buf);

/* Write 'count' sectors starting at LBA from 'buf'.
 * Returns 0 on success, -1 on error. */
int blkdev_write(const struct blkdev *dev, uint64_t lba, uint32_t count,
                 const void *buf);

/* Flush volatile write cache to persistent storage.
 * Calls the driver's flush callback if available.
 * Returns 0 on success (or if no flush needed), -1 on error. */
int blkdev_sync(const struct blkdev *dev);

/* Discard (TRIM) 'count' sectors starting at LBA.
 * Calls the driver's discard callback if available.
 * Returns 0 on success (or if no discard), -1 on error. */
int blkdev_discard(const struct blkdev *dev, uint64_t lba, uint32_t count);

/* Get total number of registered block devices. */
int blkdev_count(void);

/* Update the sector count of a registered block device (hot-resize).
 * Finds the device by name and updates its sector_count in place.
 * Returns 0 on success, -1 if device not found. */
int blkdev_update_capacity(const char *name, uint64_t new_sector_count);

/* Print all registered block devices to serial/console. */
void blkdev_list(void);

/* Clean-shutdown the storage layer on poweroff/reboot: flush every device's
 * write cache, then issue each controller's shutdown handshake. MUST be called
 * with interrupts enabled (driver shutdown paths poll/sleep). Returns the count
 * of flush/shutdown failures (0 = every device quiesced cleanly) so the caller
 * can surface a non-clean shutdown. Does NOT quiesce in-flight writers -- that
 * is the clean-shutdown orchestrator's job (04-drivers-hardware/TODO-03). */
int blkdev_shutdown_all(void);
