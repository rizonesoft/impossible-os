/* ============================================================================
 * ixfs-structs.h -- IXFS on-disk structures for host tools
 *
 * The kernel's own (include/kernel/fs/ixfs_disk.h), with the rules that say
 * whether a volume is sound; only what these tools add stands here.
 * ============================================================================ */

#ifndef IXFS_STRUCTS_H
#define IXFS_STRUCTS_H

#include <stddef.h>
#include <stdint.h>

#include "kernel/fs/ixfs_disk.h"

#define IXFS_VERSION_WRITE   2            /* the newest version these tools write */

#endif /* IXFS_STRUCTS_H */
