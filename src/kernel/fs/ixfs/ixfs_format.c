/* ============================================================================
 * ixfs_format.c -- Format, init, public API, FS driver descriptor
 * ============================================================================ */

#include "ixfs_internal.h"
#include "kernel/mm/pmm.h"
#include "libc/string.h"
#include "kernel/csprng.h"
#include "kernel/nt/filetime.h"
#include "kernel/time/wall_clock.h"

/* Global volume table. Large (IXFS_MAX_VOLUMES * sizeof(struct ixfs_volume),
 * ~1.4 MB) so it is PMM-backed rather than kernel BSS: a static array this big
 * pushes the kernel image into the user-mode base at 0x800000 and fails the
 * build.sh BSS guard. See TODO-33 for the permanent higher-half fix. Allocated
 * once on the first format/mount; never freed; read-only after publication. */
struct ixfs_volume *volumes = NULL;

/* Allocate + zero the volume table on first use. IXFS format/mount is
 * serialized at boot (the volume-slot scans below are likewise unlocked), so
 * no lock is taken; the table is published only AFTER it is zeroed, so any
 * concurrent query reader sees either NULL or a fully in_use=0 table. */
static int ixfs_volumes_ensure(void)
{
    struct ixfs_volume *p;
    uint64_t bytes, frames;

    if (volumes)
        return 0;
    bytes  = (uint64_t)IXFS_MAX_VOLUMES * sizeof(struct ixfs_volume);
    frames = (bytes + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
    p = (struct ixfs_volume *)pmm_alloc_run(frames);
    if (!p) {
        klog(LOG_ERROR, "ixfs", "IXFS: volume table allocation failed");
        return -1;
    }
    memset(p, 0, bytes);
    volumes = p;            /* publish only after the table is zeroed */
    return 0;
}

/* --- FS driver descriptor --- */
static struct vfs_fs_driver ixfs_driver = {
    .name      = "IXFS",
    .ops       = &ixfs_dir_ops,
    .priv_data = (void *)0,
};

/* A free slot of the volume table, or NULL. */
static struct ixfs_volume *ixfs_free_slot(void)
{
    uint32_t vi;

    if (ixfs_volumes_ensure() != 0)
        return (struct ixfs_volume *)0;
    for (vi = 0; vi < IXFS_MAX_VOLUMES; vi++)
        if (!volumes[vi].in_use)
            return &volumes[vi];
    klog(LOG_ERROR, "ixfs", "IXFS: no free volume slot");
    return (struct ixfs_volume *)0;
}

/* Publish a formatted or mounted volume: from here the VFS may use it. */
static void ixfs_publish(struct ixfs_volume *vol)
{
    vol->in_use = 1;
    __atomic_store_n(&vol->lock_word, 0u, __ATOMIC_RELEASE);
}

int ixfs_format(const struct blkdev *dev, const char *volume_name)
{
    struct ixfs_volume *vol = ixfs_free_slot();

    if (!vol || ixfs_format_volume(vol, dev, volume_name) != 0)
        return -1;
    ixfs_publish(vol);
    return 0;
}

/* Format `dev` as IXFS, building the volume in `vol`, which is not
 * published: the tests format a RAM disk into a volume of their own. */
int ixfs_format_volume(struct ixfs_volume *vol, const struct blkdev *dev, const char *volume_name)
{
    uint32_t total_blocks;
    uint32_t bitmap_blocks_needed;
    uint32_t inode_blocks;
    uint32_t checksum_blocks;
    uint32_t used_blocks;
    uint32_t i;
    struct ixfs_inode root_inode;
    struct ixfs_dir_entry root_dirs[2];
    uint32_t root_data_block;
    uint8_t *p;

    if (!blkdev_writable(dev)) {
        klog(LOG_ERROR, "ixfs", "IXFS: %s is read-only, not formatted", dev->name);
        return -1;
    }
    vol->dev = dev;
    vol->read_only = 0;   /* a reused slot may hold a read-only mount's flag */
    vol->nwithheld = 0;
    __builtin_memset(vol->ino_full, 0, sizeof(vol->ino_full));
    vol->tables_incomplete = 0;
    vol->writes_lost = 0;
    ixfs_cache_init(vol);
    if (IXFS_DEV_SECTORS_PER_BLK(dev) == 0)
        return -1;
    total_blocks = (uint32_t)(dev->sector_count / IXFS_DEV_SECTORS_PER_BLK(dev));

    /* Calculate layout */
    bitmap_blocks_needed = (total_blocks + (IXFS_BLOCK_SIZE * 8) - 1)
                         / (IXFS_BLOCK_SIZE * 8);
    inode_blocks = (IXFS_DEFAULT_INODES * sizeof(struct ixfs_inode)
                   + IXFS_BLOCK_SIZE - 1) / IXFS_BLOCK_SIZE;
    /* Checksum table: 1 uint32_t per block, 1024 entries per 4K block */
    checksum_blocks = (total_blocks * sizeof(uint32_t) + IXFS_BLOCK_SIZE - 1)
                    / IXFS_BLOCK_SIZE;

    used_blocks = 1                    /* superblock */
                + bitmap_blocks_needed /* bitmap */
                + checksum_blocks      /* checksum table */
                + inode_blocks         /* inodes */
                + IXFS_JOURNAL_BLOCKS  /* journal */
                + IXFS_REFCOUNT_BLOCKS /* refcount table */
                + IXFS_SNAPSHOT_BLOCKS /* snapshot table */
                + 1;                   /* root directory data block */

    /* Build superblock */
    p = (uint8_t *)&vol->sb;
    for (i = 0; i < sizeof(struct ixfs_superblock); i++)
        p[i] = 0;

    /* The volume's serial, never 0 (0 reads as none), and its format time
     * when the clock has a real source. Both lie outside the CRC range. */
    do {
        csprng_fill(&vol->sb.s_serial, sizeof(vol->sb.s_serial));
    } while (vol->sb.s_serial == 0);
    vol->sb.s_create_time   = wall_clock_time_sourced() ?
                              filetime_to_unix_seconds(KeQuerySystemTime()) : 0;
    vol->sb.s_magic         = IXFS_MAGIC;
    vol->sb.s_version       = IXFS_VERSION;
    vol->sb.s_block_size    = IXFS_BLOCK_SIZE;
    vol->sb.s_total_blocks  = total_blocks;
    vol->sb.s_free_blocks   = total_blocks - used_blocks;
    vol->sb.s_total_inodes  = IXFS_DEFAULT_INODES;
    vol->sb.s_free_inodes   = IXFS_DEFAULT_INODES - 2; /* inode 0 reserved, inode 1 root */
    vol->sb.s_bitmap_start  = 1;
    vol->sb.s_bitmap_blocks = bitmap_blocks_needed;
    vol->sb.s_checksum_start = 1 + bitmap_blocks_needed;
    vol->sb.s_checksum_blocks = checksum_blocks;
    vol->sb.s_inode_start   = 1 + bitmap_blocks_needed + checksum_blocks;
    vol->sb.s_inode_blocks  = inode_blocks;
    vol->sb.s_data_start    = 1 + bitmap_blocks_needed + checksum_blocks
                             + inode_blocks
                             + IXFS_JOURNAL_BLOCKS
                             + IXFS_REFCOUNT_BLOCKS
                             + IXFS_SNAPSHOT_BLOCKS;
    vol->sb.s_root_inode    = IXFS_ROOT_INODE;
    vol->sb.s_journal_start = 1 + bitmap_blocks_needed + checksum_blocks
                             + inode_blocks;
    vol->sb.s_journal_blocks = IXFS_JOURNAL_BLOCKS;
    vol->sb.s_journal_seq   = 0;
    vol->sb.s_refcount_start = vol->sb.s_journal_start + IXFS_JOURNAL_BLOCKS;
    vol->sb.s_refcount_blocks = IXFS_REFCOUNT_BLOCKS;
    vol->sb.s_snapshot_start = vol->sb.s_refcount_start + IXFS_REFCOUNT_BLOCKS;
    vol->sb.s_snapshot_count = 0;

    if (volume_name)
        ixfs_strcpy((char *)vol->sb.s_volume_name, volume_name, 32);
    else
        ixfs_strcpy((char *)vol->sb.s_volume_name, "IXFS", 32);

    /* Compute superblock self-checksum (CRC32C of bytes 0..111) */
    vol->sb.s_checksum = 0;  /* zero the field before computing */
    vol->sb.s_checksum = ixfs_crc32c(&vol->sb, 112);

    /* Write superblock */
    if (ixfs_flush_superblock(vol) != 0) {
        klog(LOG_ERROR, "ixfs", "IXFS format: cannot write superblock");
        return -1;
    }

    /* Zero the bitmap blocks */
    for (i = 0; i < bitmap_blocks_needed; i++) {
        if (ixfs_zero_block(vol, vol->sb.s_bitmap_start + i) != 0)
            return -1;
    }

    /* Zero the inode table blocks */
    for (i = 0; i < inode_blocks; i++) {
        if (ixfs_zero_block(vol, vol->sb.s_inode_start + i) != 0)
            return -1;
    }

    /* Set up in-memory bitmap */
    vol->bitmap_bytes = (total_blocks + 7) / 8;
    vol->block_bitmap = (uint8_t *)kmalloc(vol->bitmap_bytes);
    if (!vol->block_bitmap) return -1;

    for (i = 0; i < vol->bitmap_bytes; i++)
        vol->block_bitmap[i] = 0;

    /* Mark metadata blocks as used in bitmap */
    for (i = 0; i < used_blocks; i++)
        bitmap_set(vol->block_bitmap, i);

    /* Flush bitmap to disk */
    ixfs_bitmap_touch_all(vol);
    if (ixfs_flush_bitmap(vol) != 0)
        return -1;

    /* Initialize block group descriptors */
    ixfs_init_groups(vol);

    /* Initialize write-ahead log */
    if (ixfs_journal_init(vol) != 0)
        return -1;

    /* Initialize refcount table (all metadata blocks at refcount 1) */
    if (ixfs_refcount_init(vol) != 0 || ixfs_refcount_flush(vol) != 0)
        return -1;

    /* Zero and initialize checksum table */
    for (i = 0; i < checksum_blocks; i++) {
        if (ixfs_zero_block(vol, vol->sb.s_checksum_start + i) != 0)
            return -1;
    }
    vol->checksum_count = total_blocks;
    vol->checksum_table = (uint32_t *)kmalloc(total_blocks * sizeof(uint32_t));
    if (vol->checksum_table) {
        for (i = 0; i < total_blocks; i++)
            vol->checksum_table[i] = 0;
        ixfs_checksum_dirty_init(vol);
    }

    /* Initialize snapshot table (empty) */
    {
        uint8_t *p2 = (uint8_t *)vol->snapshots;
        for (i = 0; i < sizeof(vol->snapshots); i++)
            p2[i] = 0;
    }
    if (ixfs_snapshot_flush(vol) != 0)
        return -1;

    /* Create root directory inode (inode 1) */
    p = (uint8_t *)&root_inode;
    for (i = 0; i < sizeof(struct ixfs_inode); i++)
        p[i] = 0;

    root_data_block = vol->sb.s_data_start; /* first data block */
    root_inode.i_mode      = IXFS_S_DIR | IXFS_PERM_DIR;
    root_inode.i_links     = 1;
    root_inode.i_size      = 2 * sizeof(struct ixfs_dir_entry); /* . and .. */
    root_inode.i_blocks    = 1;
    root_inode.i_extents[0].e_start = (uint64_t)root_data_block;
    root_inode.i_extents[0].e_count = 1;
    root_inode.i_extent_count = 1;

    if (ixfs_write_inode(vol, IXFS_ROOT_INODE, &root_inode) != 0)
        return -1;

    /* Write root directory data block with . and .. */
    for (i = 0; i < IXFS_BLOCK_SIZE; i++)
        vol->blk_buf[i] = 0;

    p = (uint8_t *)&root_dirs[0];
    for (i = 0; i < sizeof(root_dirs); i++)
        p[i] = 0;

    root_dirs[0].d_inode = IXFS_ROOT_INODE;
    ixfs_strcpy(root_dirs[0].d_name, ".", IXFS_MAX_NAME);
    root_dirs[1].d_inode = IXFS_ROOT_INODE;
    ixfs_strcpy(root_dirs[1].d_name, "..", IXFS_MAX_NAME);

    p = (uint8_t *)root_dirs;
    for (i = 0; i < sizeof(root_dirs); i++)
        vol->blk_buf[i] = p[i];

    if (ixfs_write_block(vol, root_data_block, vol->blk_buf) != 0)
        return -1;

    klog(LOG_DEBUG, "ixfs", "IXFS formatted: %u blocks, %u inodes, \"%s\"",
           (uint64_t)total_blocks,
           (uint64_t)IXFS_DEFAULT_INODES,
           vol->sb.s_volume_name);
    return 0;
}

/* Bitmap geometry is checked before anything is sized from it. The volume
 * fits the device and the 32-bit block addresses (so the bitmap, at most
 * 512 MiB, is sized exactly in bitmap_bytes); the bitmap declares exactly
 * the blocks its block count needs; and it lies in the metadata area after
 * the superblock, before the first data block and clear of every other
 * metadata extent (inodes, journal, refcounts, snapshots, checksums), and
 * no two metadata extents share a block, so no metadata write touches the
 * superblock, another structure or file data. */
int ixfs_bitmap_geometry_ok(const struct ixfs_superblock *sb, const struct blkdev *dev)
{
    uint32_t spb = IXFS_DEV_SECTORS_PER_BLK(dev);
    uint64_t dev_blocks = spb ? dev->sector_count / spb : 0;
    uint64_t total = sb->s_total_blocks;
    uint64_t need = (total + IXFS_BLOCK_SIZE * 8u - 1u) / (IXFS_BLOCK_SIZE * 8u);
    uint64_t bm_end = (uint64_t)sb->s_bitmap_start + sb->s_bitmap_blocks;

    if (total == 0 || total > dev_blocks || total > 0xFFFFFFFFull)
        return 0;
    if (sb->s_bitmap_blocks != need || sb->s_bitmap_start < 1u)
        return 0;
    if (bm_end > sb->s_data_start || sb->s_data_start > total)
        return 0;
    /* The journal is mandatory: commit writes its header at the journal
     * start, so a zero or truncated journal would land on the superblock or
     * past the metadata area. */
    if (sb->s_journal_start < 1u || sb->s_journal_blocks < 2u ||
        (uint64_t)sb->s_journal_start + sb->s_journal_blocks > sb->s_data_start)
        return 0;
    /* The refcount table is read and written as IXFS_REFCOUNT_BLOCKS blocks
     * whatever the superblock says, so that is the length checked. */
    if (sb->s_refcount_start != 0 && sb->s_refcount_blocks != IXFS_REFCOUNT_BLOCKS)
        return 0;
    /* A checksum table covers every block: a shorter one would leave the
     * blocks past its end with no checksum, read as never checked. */
    if (sb->s_checksum_start != 0 &&
        sb->s_checksum_blocks != (total * sizeof(uint32_t) + IXFS_BLOCK_SIZE - 1u) / IXFS_BLOCK_SIZE)
        return 0;
    {
        /* The superblock, the bitmap and every other metadata extent, at the
         * length its users access (a zero start is absent): each lies in the
         * metadata area and no two share a block, so no metadata write lands
         * on another structure. */
        const uint64_t ext[7][2] = {
            { 0u,                   1u },
            { sb->s_bitmap_start,   sb->s_bitmap_blocks },
            { sb->s_inode_start,    sb->s_inode_blocks },
            { sb->s_journal_start,  sb->s_journal_blocks },
            { sb->s_refcount_start, sb->s_refcount_start ? IXFS_REFCOUNT_BLOCKS : 0u },
            { sb->s_snapshot_start, sb->s_snapshot_start ? IXFS_SNAPSHOT_BLOCKS : 0u },
            { sb->s_checksum_start, sb->s_checksum_start ? sb->s_checksum_blocks : 0u },
        };
        uint32_t k, m;

        for (k = 0; k < 7u; k++) {
            if (ext[k][1] == 0)
                continue;
            if (ext[k][0] + ext[k][1] > sb->s_data_start)
                return 0;
            for (m = k + 1u; m < 7u; m++) {
                if (ext[m][1] == 0)
                    continue;
                if (ext[k][0] < ext[m][0] + ext[m][1] && ext[m][0] < ext[k][0] + ext[k][1])
                    return 0;
            }
        }
    }
    return 1;
}

/* Load the refcount and snapshot tables at mount and decide whether the
 * volume may be written: one carrying a snapshot, or whose declared snapshot
 * table cannot be read, is mounted read-only (Q94). */
void ixfs_mount_tables(struct ixfs_volume *vol)
{
    /* A superblock whose stored checksum is wrong is not trusted: the volume
     * is only read, so no flush writes a fresh checksum over the damage, and
     * it gives no sizes. Every formatter and flush writes the checksum, so a
     * zero is one that was lost. */
    {
        uint32_t saved = vol->sb.s_checksum;
        uint32_t computed;

        vol->sb.s_checksum = 0;
        computed = ixfs_crc32c(&vol->sb, 112);
        vol->sb.s_checksum = saved;
        if (computed != saved) {
            klog(LOG_WARN, "ixfs", "superblock checksum mismatch (stored=0x%x, computed=0x%x), mounted read-only",
                 (uint64_t)saved, (uint64_t)computed);
            vol->sb_damaged = 1;
            vol->read_only = 1;
        }
    }
    /* A declared refcount table that cannot be read would steer copy-on-
     * write from a partial table; the volume is then only read. */
    if (vol->sb.s_refcount_start != 0) {
        if (ixfs_refcount_load(vol) != 0) {
            vol->tables_incomplete = 1;
            if (!vol->read_only) {
                klog(LOG_WARN, "ixfs", "IXFS: refcount table unreadable, volume mounted read-only");
                vol->read_only = 1;
            }
        }
    } else
        ixfs_refcount_init(vol);
    /* A declared snapshot table that cannot be read may hold a snapshot the
     * superblock count missed; the volume is then only read. */
    if (vol->sb.s_snapshot_start != 0 && ixfs_snapshot_load(vol) != 0) {
        vol->tables_incomplete = 1;
        if (!vol->read_only) {
            klog(LOG_WARN, "ixfs", "IXFS: snapshot table unreadable, volume mounted read-only");
            vol->read_only = 1;
        }
    }
    /* A snapshot shares blocks with the live tree, and nothing here yet
     * keeps a truncate or unlink from freeing a block a snapshot still owns,
     * so a volume carrying one is only read (Q94; the ownership model is
     * owned by the IXFS CoW and snapshot verification work). */
    if (!vol->read_only && ixfs_has_snapshots(vol)) {
        klog(LOG_WARN, "ixfs", "IXFS: volume carries snapshots, mounted read-only");
        vol->read_only = 1;
    }
    /* A checksum table that cannot be read whole keeps the volume read-only:
     * its unread entries would be flushed back as zeros over the stored
     * checksums of every block they cover. */
    /* Every formatter writes one, so a volume declaring none has lost it
     * (its position lies outside the superblock CRC): nothing it holds can be
     * verified, and it mounts read-only too. */
    if (vol->sb.s_checksum_start == 0 || vol->sb.s_checksum_blocks == 0 || ixfs_checksum_load(vol) != 0) {
        vol->tables_incomplete = 1;
        if (!vol->read_only) {
            klog(LOG_WARN, "ixfs", "IXFS: checksum table missing or unreadable, volume mounted read-only");
            vol->read_only = 1;
        }
    }
}

int ixfs_init(const struct blkdev *dev)
{
    struct ixfs_volume *vol = ixfs_free_slot();

    if (!vol || ixfs_mount_volume(vol, dev) != 0)
        return -1;
    ixfs_publish(vol);
    return 0;
}

/* Mount `dev` into `vol`, which is not published: the tests mount a RAM disk
 * into a volume of their own through the same path C: takes. */
int ixfs_mount_volume(struct ixfs_volume *vol, const struct blkdev *dev)
{
    uint32_t i;
    uint8_t *p;

    vol->dev = dev;
    ixfs_cache_init(vol);
    vol->vnode_count = 0;

    /* Read block 0 (superblock) */
    if (ixfs_read_block(vol, 0, vol->blk_buf) != 0) {
        klog(LOG_ERROR, "ixfs", "IXFS: cannot read superblock");
        return -1;
    }

    /* Copy superblock from buffer */
    p = (uint8_t *)&vol->sb;
    for (i = 0; i < sizeof(struct ixfs_superblock); i++)
        p[i] = vol->blk_buf[i];

    /* Verify magic */
    if (vol->sb.s_magic != IXFS_MAGIC) {
        klog(LOG_ERROR, "ixfs", "IXFS: bad magic (0x%x, expected 0x%x)",
               (uint64_t)vol->sb.s_magic, (uint64_t)IXFS_MAGIC);
        return -1;
    }

    vol->tables_incomplete = 0;   /* a reused slot may hold an earlier mount's */
    vol->writes_lost = 0;
    vol->nwithheld = 0;
    __builtin_memset(vol->ino_full, 0, sizeof(vol->ino_full));
    if (vol->sb.s_version == 1) {
        /* v1 volume: mount read-only for backward compatibility */
        vol->read_only = 1;
        klog(LOG_WARN, "ixfs", "v1 volume mounted read-only");
    } else if (vol->sb.s_version != IXFS_VERSION) {
        klog(LOG_ERROR, "ixfs", "IXFS: unsupported version %u",
               (uint64_t)vol->sb.s_version);
        return -1;
    } else {
        vol->read_only = 0;
    }
    /* A device without a write path mounts read-only whatever the format. */
    if (!blkdev_writable(dev)) {
        vol->read_only = 1;
        klog(LOG_WARN, "ixfs", "%s has no write path: mounted read-only", dev->name);
    }

    if (!ixfs_bitmap_geometry_ok(&vol->sb, dev)) {
        klog(LOG_ERROR, "ixfs", "IXFS: bitmap geometry invalid (%u blocks, bitmap %u+%u)",
             (uint64_t)vol->sb.s_total_blocks, (uint64_t)vol->sb.s_bitmap_start,
             (uint64_t)vol->sb.s_bitmap_blocks);
        return -1;
    }

    /* Load block bitmap into memory */
    vol->bitmap_bytes = (vol->sb.s_total_blocks + 7) / 8;
    vol->block_bitmap = (uint8_t *)kmalloc(vol->bitmap_bytes);
    if (!vol->block_bitmap) {
        klog(LOG_ERROR, "ixfs", "IXFS: cannot allocate bitmap (%u bytes)",
               (uint64_t)vol->bitmap_bytes);
        return -1;
    }

    for (i = 0; i < vol->bitmap_bytes; i++)
        vol->block_bitmap[i] = 0;

    for (i = 0; i < vol->sb.s_bitmap_blocks; i++) {
        uint32_t offset = i * IXFS_BLOCK_SIZE;
        uint32_t remaining = vol->bitmap_bytes - offset;
        uint32_t j;

        if (remaining > IXFS_BLOCK_SIZE)
            remaining = IXFS_BLOCK_SIZE;

        if (ixfs_read_block(vol, vol->sb.s_bitmap_start + i, vol->blk_buf) != 0) {
            kfree(vol->block_bitmap);
            return -1;
        }

        for (j = 0; j < remaining; j++)
            vol->block_bitmap[offset + j] = vol->blk_buf[j];
    }

    __builtin_memset(vol->bitmap_dirty, 0, sizeof(vol->bitmap_dirty));   /* memory is the disk's copy */
    vol->sb_written = vol->sb;

    /* Initialize block group descriptors from bitmap */
    ixfs_init_groups(vol);

    /* Check the journal (never replayed: Q93); a read-only mount leaves it
     * for a writable one. */
    if (!vol->read_only && ixfs_journal_recover(vol) != 0) {
        /* An unusable journal is not replayed and not written over: the
         * volume stays readable, read-only, for repair. */
        klog(LOG_WARN, "ixfs", "IXFS: journal unusable, volume mounted read-only");
        vol->read_only = 1;
    }

    ixfs_mount_tables(vol);

    /* A writable volume is checked once, before anything can use it: what a
     * crash leaves is put right, anything else makes it read-only. */
    if (!vol->read_only)
        (void)ixfs_mount_check(vol, (struct ixfs_fsck_report *)0);

    /* Create root vnode */
    {
        struct ixfs_vnode *root = ixfs_get_vnode(vol, IXFS_ROOT_INODE);
        if (!root) {
            klog(LOG_ERROR, "ixfs", "IXFS: cannot read root inode");
            kfree(vol->block_bitmap);
            return -1;
        }
        ixfs_strcpy(root->node.name, "C:\\", VFS_MAX_NAME);
        root->node.type = VFS_DIRECTORY | VFS_MOUNTPOINT;
    }

    {
        uint64_t vol_mb = (uint64_t)vol->sb.s_total_blocks * IXFS_BLOCK_SIZE
                        / (1024 * 1024);
        klog(LOG_DEBUG, "ixfs", "IXFS: \"%s\" v%u, %u MiB, %u/%u blocks free, %u inodes",
               vol->sb.s_volume_name,
               (uint64_t)vol->sb.s_version,
               vol_mb,
               (uint64_t)vol->sb.s_free_blocks,
               (uint64_t)vol->sb.s_total_blocks,
               (uint64_t)vol->sb.s_total_inodes);
    }
    return 0;
}

struct vfs_fs_driver *ixfs_get_driver(void)
{
    return &ixfs_driver;
}

struct vfs_node *ixfs_get_root(void)
{
    uint32_t vi;
    struct ixfs_volume *vol = (struct ixfs_volume *)0;
    for (vi = 0; volumes && vi < IXFS_MAX_VOLUMES; vi++) {
        if (volumes[vi].in_use) {
            vol = &volumes[vi];
            break;
        }
    }
    if (!vol) return (struct vfs_node *)0;

    if (vol->vnode_count == 0)
        return (struct vfs_node *)0;
    return &vol->vnodes[0].node;  /* root is always vnode[0] */
}

int ixfs_check_perm(const struct ixfs_inode *inode, uint16_t uid,
                    uint16_t gid, int want_write)
{
    uint16_t perm;

    /* Root (uid 0) bypasses all permission checks */
    if (uid == 0) return 0;

    /* Determine which permission bits to check */
    if (uid == inode->i_uid) {
        /* Owner */
        perm = (inode->i_mode >> 6) & 0x7;
    } else if (gid == inode->i_gid) {
        /* Group */
        perm = (inode->i_mode >> 3) & 0x7;
    } else {
        /* Other */
        perm = inode->i_mode & 0x7;
    }

    /* Check: read requires bit 2 (r), write requires bit 1 (w) */
    if (want_write) {
        return (perm & 0x2) ? 0 : -1;
    } else {
        return (perm & 0x4) ? 0 : -1;
    }
}

/* Full-volume integrity scan of the active volume. Returns the number of
 * corrupted blocks found (0 = clean), or -1 when the scan could not run, a
 * block could not be read, or one in use has no checksum to hold it to. */
int ixfs_scrub(void)
{
    struct ixfs_volume *vol = ixfs_get_active_volume();
    uint32_t unproven = 0;
    int rc;

    if (!vol)
        return -1;
    rc = ixfs_scrub_live(vol, &unproven);
    return (rc >= 0 && unproven != 0) ? -1 : rc;
}

/* Scrub a mounted volume that may be in use. Under the volume lock no write
 * moves a block or its checksum during the scan, and what is cached is put
 * on disk first, so the disk and the table describe the same blocks. A
 * failed flush latches the volume and the scan refuses. */
int ixfs_scrub_live(struct ixfs_volume *vol, uint32_t *unproven)
{
    int rc;

    ixfs_vol_lock(vol);
    if (!vol->read_only && (ixfs_cache_flush(vol) != 0 || ixfs_checksum_flush(vol) != 0))
        ixfs_enter_read_only(vol);
    rc = ixfs_scrub_volume(vol, unproven);
    ixfs_vol_unlock(vol);
    return rc;
}

/* Read every data block of `vol` in use and hold it to its stored CRC32C.
 * In use is what the bitmap marks and, when `in_use` is given, what the check
 * found some file or folder owns: a repair is about to mark those, and never
 * marks a block no one could read. Every such block is read, one with no
 * stored checksum too: it counts as unverified when something owns it, and as
 * unreadable when it cannot be read. -1 when the scan cannot run; with no
 * checksum table nothing can be verified. Callers hold the volume quiet (the
 * repair tool, ixfs_scrub_live). */
int ixfs_scrub_blocks(struct ixfs_volume *vol, const uint8_t *in_use, struct ixfs_scrub_result *res)
{
    uint64_t i;
    uint8_t *buf;

    __builtin_memset(res, 0, sizeof(*res));
    if (vol && vol->tables_incomplete) {
        klog(LOG_WARN, "ixfs", "scrub: the volume's tables are not the disk's (a load or a write failed)");
        return -1;
    }
    if (!vol || !vol->checksum_table) {
        klog(LOG_INFO, "ixfs", "scrub: no checksum table");
        return -1;
    }

    buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!buf) return -1;

    /* The metadata below s_data_start is managed by subsystems that use
     * direct I/O and keep no checksum here. */
    for (i = vol->sb.s_data_start; i < vol->sb.s_total_blocks; i++) {
        int owned = in_use && (in_use[i / 8u] & (1u << (i % 8u)));
        uint32_t stored, computed;

        if (!owned && !bitmap_test(vol->block_bitmap, (uint32_t)i))
            continue;

        /* Read directly from disk (bypass cache for integrity) */
        if (ixfs_disk_read(vol, (uint32_t)i, buf) != 0) {
            res->unreadable++;
            continue;
        }
        stored = vol->checksum_table[i];
        if (stored == 0) {
            if (owned || !in_use)
                res->unverified++;
            continue;
        }
        computed = ixfs_block_checksum(buf);
        if (computed != stored) {
            klog(LOG_WARN, "ixfs", "scrub: block %u corrupted (stored=0x%x, computed=0x%x)",
                   i, (uint64_t)stored, (uint64_t)computed);
            res->corrupted++;
        }
        res->checked++;
    }

    kfree(buf);
    klog(LOG_INFO, "ixfs", "scrub: %u blocks checked, %u corrupted, %u unreadable, %u with no checksum",
           (uint64_t)res->checked, (uint64_t)res->corrupted, (uint64_t)res->unreadable, (uint64_t)res->unverified);
    return 0;
}

/* The number of blocks unlike their checksum, or -1 when the scan cannot run;
 * a block that cannot be read, or has no stored checksum, is counted in
 * *unproven: nobody can call it clean. */
int ixfs_scrub_volume(struct ixfs_volume *vol, uint32_t *unproven)
{
    struct ixfs_scrub_result res;
    int rc = ixfs_scrub_blocks(vol, (const uint8_t *)0, &res);

    *unproven = res.unreadable + res.unverified;
    return rc != 0 ? rc : (int)res.corrupted;
}
