/* ============================================================================
 * ixfs-disk.h -- Reads a raw disk or image, with GPT parsing
 *
 * Opens a disk image or device, parses GPT to find a partition by index,
 * and reads within that partition.
 * ============================================================================ */

#ifndef IXFS_DISK_H
#define IXFS_DISK_H

#include "ixfs-core.h"

/* Open a disk image or device, parse GPT, locate partition by 1-based index.
 * Returns a disk context on success, NULL on failure.
 * The caller must call disk_close() when done. */
ixfs_disk_ctx_t *disk_open(const char *path, int partition_index);

/* Read `len` bytes at `offset` of the partition; the caller has checked the range. Returns 0 on success. */
int disk_read(ixfs_disk_ctx_t *disk, uint64_t offset, uint64_t len, void *buf);

/* The same, past the system's cache, so that each call is a read of the device. Where the file system of the image
 * has no direct reads it is an ordinary one, and the cache may answer it; a direct read that fails is a failure.
 * A longer `len` than DISK_READ_DEVICE_MAX is an ordinary read too. */
#define DISK_READ_DEVICE_MAX 65536u
int disk_read_device(ixfs_disk_ctx_t *disk, uint64_t offset, uint64_t len, void *buf);

/* Close the disk context. */
void disk_close(ixfs_disk_ctx_t *disk);

#endif /* IXFS_DISK_H */
