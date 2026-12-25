/* ============================================================================
 * ixfs-disk.h -- Reads a raw disk or image, with GPT parsing
 *
 * Opens a disk image or device, parses GPT to find a partition by index,
 * and provides sector-level reads within that partition.
 * ============================================================================ */

#ifndef IXFS_DISK_H
#define IXFS_DISK_H

#include "ixfs-core.h"

/* Open a disk image or device, parse GPT, locate partition by 1-based index.
 * Returns a disk context on success, NULL on failure.
 * The caller must call disk_close() when done. */
ixfs_disk_ctx_t *disk_open(const char *path, int partition_index);

/* Read sectors within the partition.
 * lba is relative to partition start. Returns 0 on success. */
int disk_read_sectors(ixfs_disk_ctx_t *disk, uint64_t lba, uint32_t count,
                      void *buf);

/* Drop what the system holds of the image, so that the next read is one of the device. */
void disk_forget(ixfs_disk_ctx_t *disk);

/* Close the disk context. */
void disk_close(ixfs_disk_ctx_t *disk);

#endif /* IXFS_DISK_H */
