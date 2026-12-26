/* ============================================================================
 * ixfs-core.h -- Shared IXFS parser API for host tools
 *
 * No kernel dependencies. Uses <stdint.h>, <stdio.h>, <string.h>.
 * ============================================================================ */

#ifndef IXFS_CORE_H
#define IXFS_CORE_H

#include "ixfs-structs.h"
#include <stdio.h>

/* Disk context -- abstracts raw sector I/O from a file or device */
typedef struct ixfs_disk_ctx {
    FILE *fp;                           /* file handle */
    int direct_fd;                      /* the same for reads past the cache, -1 for none */
    uint64_t part_offset;               /* byte offset to partition start */
    uint64_t part_size;                 /* partition size in bytes */
} ixfs_disk_ctx_t;

/* Volume context -- holds parsed superblock, bitmap, and disk context */
typedef struct ixfs_vol {
    ixfs_disk_ctx_t *disk;
    struct ixfs_superblock sb;
    uint8_t *txn;               /* the last transaction: its descriptor, then its blocks; NULL if none */
    uint32_t txn_count;         /* blocks it holds */
    uint32_t *sums;             /* version 3: every block's checksum; NULL if not loaded */
} ixfs_vol_t;

/* Directory entry callback -- return 0 to continue, non-zero to stop */
typedef int (*ixfs_readdir_cb)(const struct ixfs_dir_entry *de,
                               const struct ixfs_inode *inode, void *ctx);

/* --- Volume operations --- */

/* Open and validate an IXFS volume. Returns NULL on failure. Version 3 opens
 * read-only, as its last commit left it: while the last transaction is
 * not in its places, its blocks are read from the journal. The root folder reads. */
ixfs_vol_t *ixfs_open(ixfs_disk_ctx_t *disk);

/* Close a volume (frees the vol struct, does NOT close the disk ctx) */
void ixfs_close(ixfs_vol_t *vol);

/* Read a block of the volume, from the last transaction when it holds it. -1
 * too when, in version 3, it is not what its checksum says. */
int ixfs_read_block(const ixfs_vol_t *vol, uint32_t block, void *buf);

/* --- Inode operations --- */

/* Read an inode by number */
int ixfs_read_inode(ixfs_vol_t *vol, uint32_t ino, struct ixfs_inode *inode);

/* Resolve a file block index to a disk block number via extent lookup */
uint32_t ixfs_extent_lookup(const struct ixfs_inode *inode, uint64_t file_block);

/* --- Directory operations --- */

/* Enumerate directory entries (skips deleted, . and ..). -1 when part of the
 * folder could not be read; what could be was passed on. */
int ixfs_readdir(ixfs_vol_t *vol, const struct ixfs_inode *dir_inode,
                 ixfs_readdir_cb callback, void *ctx);

/* Look up a name in a directory. Returns the inode number, 0 when it is not
 * there, IXFS_LOOKUP_ERROR when the folder could not be read. */
#define IXFS_LOOKUP_ERROR 0xFFFFFFFFu
uint32_t ixfs_lookup(ixfs_vol_t *vol, const struct ixfs_inode *dir_inode,
                     const char *name);

/* The inode a path such as "/Impossible/Fonts" names, of any length, with the results of ixfs_lookup. */
uint32_t ixfs_resolve(ixfs_vol_t *vol, const char *path);

/* --- File data --- */

/* Read file data at offset into buf. Returns the bytes read, fewer than len only at the end of the file, or -1 when
 * any of them does not read: FUSE fills what a short read leaves with zeros. */
int64_t ixfs_read_data(ixfs_vol_t *vol, const struct ixfs_inode *inode,
                       uint64_t offset, void *buf, uint64_t len);

#endif /* IXFS_CORE_H */
