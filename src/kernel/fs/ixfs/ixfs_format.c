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

/* Give back what a mount or a format took; nothing owed is written. */
void ixfs_volume_drop(struct ixfs_volume *vol)
{
    ixfs_journal_detach(vol);
    ixfs_checksum_free(vol);
    if (vol->block_bitmap)
        kfree(vol->block_bitmap);
    if (vol->refcount_table)
        kfree(vol->refcount_table);
    vol->block_bitmap = (uint8_t *)0;
    vol->refcount_table = (uint8_t *)0;
    vol->refcount_bytes = 0;
}

/* What an earlier mount left in a slot that is used again. */
static void ixfs_volume_reset(struct ixfs_volume *vol, const struct blkdev *dev)
{
    ixfs_volume_drop(vol);
    vol->dev = dev;
    vol->read_only = 0;
    vol->sb_damaged = 0;
    vol->journal_refused = 0;
    vol->tables_incomplete = 0;
    vol->writes_lost = 0;
    vol->nwithheld = 0;
    vol->vnode_count = 0;
    __builtin_memset(vol->ino_full, 0, sizeof(vol->ino_full));
    __builtin_memset(vol->bitmap_dirty, 0, sizeof(vol->bitmap_dirty));
    ixfs_cache_init(vol);
}

/* The layout of a volume of `total` blocks: superblock, bitmap, checksum
 * table, inodes, journal, reference counts, snapshot table, data. 0 when it
 * leaves no data block past the root folder's. */
static int ixfs_layout(struct ixfs_superblock *sb, uint64_t total)
{
    uint64_t at = 1;

    sb->s_version = IXFS_VERSION;
    sb->s_total_blocks = total;
    sb->s_total_inodes = IXFS_DEFAULT_INODES;
    sb->s_bitmap_start = (uint32_t)at;
    sb->s_bitmap_blocks = (uint32_t)((total + IXFS_BLOCKS_PER_GROUP - 1u) / IXFS_BLOCKS_PER_GROUP);
    at += sb->s_bitmap_blocks;
    sb->s_checksum_start = (uint32_t)at;
    sb->s_checksum_blocks = (uint32_t)ixfs_csum_blocks(sb);
    at += sb->s_checksum_blocks;
    sb->s_inode_start = (uint32_t)at;
    sb->s_inode_blocks = (uint32_t)((IXFS_DEFAULT_INODES * sizeof(struct ixfs_inode) + IXFS_BLOCK_SIZE - 1u) /
                                    IXFS_BLOCK_SIZE);
    at += sb->s_inode_blocks;
    sb->s_journal_start = (uint32_t)at;
    sb->s_journal_blocks = (uint32_t)ixfs_journal_size(total);
    at += sb->s_journal_blocks;
    sb->s_refcount_start = (uint32_t)at;
    sb->s_refcount_blocks = IXFS_REFCOUNT_BLOCKS;
    at += IXFS_REFCOUNT_BLOCKS;
    sb->s_snapshot_start = (uint32_t)at;
    at += IXFS_SNAPSHOT_BLOCKS;
    sb->s_data_start = (uint32_t)at;
    if (at + 1u >= total)
        return 0;
    sb->s_free_blocks = total - at - 1u;                /* the root folder has one */
    return 1;
}

/* Everything but the superblock, through the cache: a crash before the last
 * step leaves a device no mount takes for a volume. */
static int ixfs_format_blocks(struct ixfs_volume *vol)
{
    const struct ixfs_superblock *sb = &vol->sb;
    struct ixfs_inode root;
    struct ixfs_dir_entry *de;
    uint32_t i;

    __builtin_memset(vol->blk_buf, 0, IXFS_BLOCK_SIZE);
    if (ixfs_disk_write(vol, 0, vol->blk_buf) != 0 ||
        ixfs_disk_write(vol, sb->s_journal_start, vol->blk_buf) != 0 ||
        ixfs_disk_write(vol, sb->s_journal_start + sb->s_journal_blocks / 2u, vol->blk_buf) != 0 ||
        blkdev_sync(vol->dev) != 0)
        return -1;
    for (i = 0; i < sb->s_inode_blocks; i++)
        if (ixfs_zero_block(vol, sb->s_inode_start + i) != 0)
            return -1;
    for (i = 0; i <= sb->s_data_start; i++)             /* the metadata and the root folder's block */
        bitmap_set(vol->block_bitmap, i);
    ixfs_init_groups(vol);
    for (i = 0; i < sb->s_bitmap_blocks; i++) {
        ixfs_bitmap_image(vol, i, vol->blk_buf);
        if (ixfs_write_block(vol, sb->s_bitmap_start + i, vol->blk_buf) != 0)
            return -1;
    }
    __builtin_memset(vol->snapshots, 0, sizeof(vol->snapshots));
    if (ixfs_refcount_init(vol) != 0 || ixfs_refcount_flush(vol) != 0 || ixfs_snapshot_flush(vol) != 0)
        return -1;

    __builtin_memset(&root, 0, sizeof(root));
    root.i_mode = IXFS_S_DIR | IXFS_PERM_DIR;
    root.i_links = 1;
    root.i_size = 2 * sizeof(struct ixfs_dir_entry);    /* . and .. */
    root.i_blocks = 1;
    root.i_extents[0].e_start = sb->s_data_start;
    root.i_extents[0].e_count = 1;
    root.i_extent_count = 1;
    if (ixfs_write_inode(vol, IXFS_ROOT_INODE, &root) != 0)
        return -1;
    __builtin_memset(vol->blk_buf, 0, IXFS_BLOCK_SIZE);
    de = (struct ixfs_dir_entry *)vol->blk_buf;
    de[0].d_inode = IXFS_ROOT_INODE;
    ixfs_strcpy(de[0].d_name, ".", IXFS_MAX_NAME);
    de[1].d_inode = IXFS_ROOT_INODE;
    ixfs_strcpy(de[1].d_name, "..", IXFS_MAX_NAME);
    if (ixfs_write_block(vol, sb->s_data_start, vol->blk_buf) != 0)
        return -1;

    for (i = 0; i < sb->s_checksum_blocks; i++) {
        ixfs_checksum_image(vol, i, vol->blk_buf);
        if (ixfs_disk_write(vol, sb->s_checksum_start + i, vol->blk_buf) != 0)
            return -1;
    }
    return ixfs_cache_flush(vol) == 0 && blkdev_sync(vol->dev) == 0 ? 0 : -1;
}

/* Format `dev` as IXFS, building the volume in `vol`, which is not
 * published: the tests format a RAM disk into a volume of their own. */
int ixfs_format_volume(struct ixfs_volume *vol, const struct blkdev *dev, const char *volume_name)
{
    struct ixfs_superblock *sb = &vol->sb;
    uint64_t total;

    if (!blkdev_writable(dev)) {
        klog(LOG_ERROR, "ixfs", "IXFS: %s is read-only, not formatted", dev->name);
        return -1;
    }
    ixfs_volume_reset(vol, dev);
    if (IXFS_DEV_SECTORS_PER_BLK(dev) == 0)
        return -1;
    total = dev->sector_count / IXFS_DEV_SECTORS_PER_BLK(dev);
    if (total > (uint64_t)IXFS_MAX_BLOCK_GROUPS * IXFS_BLOCKS_PER_GROUP) {
        total = (uint64_t)IXFS_MAX_BLOCK_GROUPS * IXFS_BLOCKS_PER_GROUP;
        klog(LOG_WARN, "ixfs", "IXFS format: %s is larger than a volume can be, its first %u blocks are used",
             dev->name, total);
    }

    __builtin_memset(sb, 0, sizeof(*sb));
    if (!ixfs_layout(sb, total)) {
        klog(LOG_ERROR, "ixfs", "IXFS format: %s is too small (%u blocks)", dev->name, total);
        return -1;
    }
    /* The volume's serial, never 0 (0 reads as none), and its format time
     * when the clock has a real source. */
    do {
        csprng_fill(&sb->s_serial, sizeof(sb->s_serial));
    } while (sb->s_serial == 0);
    sb->s_create_time = wall_clock_time_sourced() ? filetime_to_unix_seconds(KeQuerySystemTime()) : 0;
    sb->s_magic = IXFS_MAGIC;
    sb->s_block_size = IXFS_BLOCK_SIZE;
    sb->s_free_inodes = IXFS_DEFAULT_INODES - 2;        /* inode 0 reserved, inode 1 root */
    sb->s_root_inode = IXFS_ROOT_INODE;
    ixfs_strcpy((char *)sb->s_volume_name, volume_name ? volume_name : "IXFS", 32);

    vol->bitmap_bytes = (uint32_t)((total + 7u) / 8u);
    vol->block_bitmap = (uint8_t *)kmalloc(vol->bitmap_bytes);
    if (!vol->block_bitmap || ixfs_checksum_alloc(vol) != 0)
        goto fail;
    __builtin_memset(vol->block_bitmap, 0, vol->bitmap_bytes);
    if (ixfs_format_blocks(vol) != 0)
        goto fail;
    sb->s_table_crc = ixfs_checksum_table_crc(vol);
    sb->s_checksum = ixfs_superblock_crc(sb);
    __builtin_memset(vol->blk_buf, 0, IXFS_BLOCK_SIZE);
    __builtin_memcpy(vol->blk_buf, sb, sizeof(*sb));
    if (ixfs_disk_write(vol, 0, vol->blk_buf) != 0 || blkdev_sync(dev) != 0)
        goto fail;

    /* Memory is the disk's copy: from here every change goes through the journal. */
    __builtin_memset(vol->checksum_dirty, 0, (sb->s_checksum_blocks + 7u) / 8u);
    vol->checksum_ndirty = 0;
    vol->sb_written = *sb;
    if (ixfs_journal_attach(vol) != 0)
        goto fail;
    klog(LOG_DEBUG, "ixfs", "IXFS formatted: %u blocks, %u inodes, \"%s\"", total, (uint64_t)IXFS_DEFAULT_INODES,
         sb->s_volume_name);
    return 0;
fail:
    klog(LOG_ERROR, "ixfs", "IXFS format: %s could not be written", dev->name);
    ixfs_volume_drop(vol);
    return -1;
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
    /* A version 3 journal holds whole transactions of the size this volume
     * can need, and its descriptor names no more. */
    if (sb->s_version >= 3u && (total > (uint64_t)IXFS_MAX_BLOCK_GROUPS * IXFS_BLOCKS_PER_GROUP ||
                                sb->s_journal_blocks != ixfs_journal_size(total)))
        return 0;
    /* It leaves room for one checksum block over the bitmap, the table's
     * first (ixfs_count_owed), so every bitmap block has its entry there. */
    if (sb->s_version >= 3u && bm_end > IXFS_CSUMS_PER_BLOCK)
        return 0;
    if (sb->s_bitmap_blocks != need || sb->s_bitmap_start < 1u)
        return 0;
    if (bm_end > sb->s_data_start || sb->s_data_start > total)
        return 0;
    /* The journal is mandatory, and lies in the metadata area. */
    if (sb->s_journal_start < 1u || sb->s_journal_blocks < 2u ||
        (uint64_t)sb->s_journal_start + sb->s_journal_blocks > sb->s_data_start)
        return 0;
    /* The refcount table is read and written as IXFS_REFCOUNT_BLOCKS blocks
     * whatever the superblock says, so that is the length checked. */
    if (sb->s_refcount_start != 0 && sb->s_refcount_blocks != IXFS_REFCOUNT_BLOCKS)
        return 0;
    /* A checksum table covers every block: a shorter one would leave the
     * blocks past its end with no checksum, read as never checked. */
    if (sb->s_checksum_start != 0 && sb->s_checksum_blocks != ixfs_csum_blocks(sb))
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

/* A superblock whose stored checksum is wrong is not trusted: the volume is
 * only read, so no commit writes a fresh checksum over the damage, its journal
 * is left alone, and it gives no sizes. Every formatter and commit writes the
 * checksum, so a zero is one that was lost. */
void ixfs_mount_superblock(struct ixfs_volume *vol)
{
    const uint32_t computed = ixfs_superblock_crc(&vol->sb);

    if (computed == vol->sb.s_checksum)
        return;
    klog(LOG_WARN, "ixfs", "superblock checksum mismatch (stored=0x%x, computed=0x%x), mounted read-only",
         (uint64_t)vol->sb.s_checksum, (uint64_t)computed);
    vol->sb_damaged = 1;
    vol->read_only = 1;
}

/* A checksum table that is missing, cannot be read whole or fails its own
 * check proves nothing about the blocks it covers, so the volume is only read. With the last
 * transaction not looked at either, the table's whole blocks may be of two transactions, as the
 * blocks they vouch for may, and nothing tells which: then none of the table is used. */
void ixfs_mount_checksums(struct ixfs_volume *vol)
{
    if (vol->sb.s_checksum_start != 0 && vol->sb.s_checksum_blocks != 0 && ixfs_checksum_load(vol) == 0)
        return;
    if (vol->sb.s_version >= 3u && (vol->journal_refused || vol->sb_damaged))
        ixfs_checksum_free(vol);
    vol->tables_incomplete = 1;
    if (!vol->read_only) {
        klog(LOG_WARN, "ixfs", "IXFS: checksum table missing or unreadable, volume mounted read-only");
        vol->read_only = 1;
    }
}

/* Load the refcount and snapshot tables at mount and decide whether the
 * volume may be written: one carrying a snapshot, or whose declared snapshot
 * table cannot be read, is mounted read-only (Q94). */
void ixfs_mount_tables(struct ixfs_volume *vol)
{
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
}

int ixfs_init(const struct blkdev *dev)
{
    struct ixfs_volume *vol = ixfs_free_slot();

    if (!vol || ixfs_mount_volume(vol, dev) != 0)
        return -1;
    ixfs_publish(vol);
    return 0;
}

static int ixfs_read_superblock(struct ixfs_volume *vol)
{
    if (ixfs_disk_read(vol, 0, vol->blk_buf) != 0)
        return -1;
    __builtin_memcpy(&vol->sb, vol->blk_buf, sizeof(vol->sb));
    return 0;
}

/* The version decides what may be done with the volume. -1: nothing. */
static int ixfs_mount_version(struct ixfs_volume *vol)
{
    if (vol->sb.s_magic != IXFS_MAGIC) {
        klog(LOG_ERROR, "ixfs", "IXFS: bad magic (0x%x, expected 0x%x)", (uint64_t)vol->sb.s_magic,
             (uint64_t)IXFS_MAGIC);
        return -1;
    }
    if (vol->sb.s_version == 0 || vol->sb.s_version > IXFS_VERSION) {
        klog(LOG_ERROR, "ixfs", "IXFS: unsupported version %u", (uint64_t)vol->sb.s_version);
        return -1;
    }
    if (vol->sb.s_version < IXFS_VERSION) {
        vol->read_only = 1;
        klog(LOG_WARN, "ixfs", "v%u volume mounted read-only: only version %u is written",
             (uint64_t)vol->sb.s_version, (uint64_t)IXFS_VERSION);
    }
    return 0;
}

/* Read the superblock and take nothing from the volume before its version and
 * its layout hold. */
static int ixfs_mount_identity(struct ixfs_volume *vol)
{
    if (ixfs_read_superblock(vol) != 0) {
        klog(LOG_ERROR, "ixfs", "IXFS: cannot read superblock");
        return -1;
    }
    if (ixfs_mount_version(vol) != 0)
        return -1;
    if (!ixfs_bitmap_geometry_ok(&vol->sb, vol->dev)) {
        klog(LOG_ERROR, "ixfs", "IXFS: bitmap geometry invalid (%u blocks, bitmap %u+%u)",
             (uint64_t)vol->sb.s_total_blocks, (uint64_t)vol->sb.s_bitmap_start,
             (uint64_t)vol->sb.s_bitmap_blocks);
        return -1;
    }
    ixfs_mount_superblock(vol);
    return 0;
}

/* Finish or refuse the last transaction before anything else is read, since
 * its blocks may be any of the volume's. 0, or -1 when the device must not be
 * mounted: it has blocks to replay and takes no write. */
static int ixfs_mount_journal(struct ixfs_volume *vol)
{
    /* The superblock goes on from the transaction, which its checksums prove, never from another
     * read of block 0: an older one, whole but one commit behind, would have the next commit
     * write over the journal area the last one is in. */
    switch (ixfs_journal_recover(vol, blkdev_writable(vol->dev), &vol->sb)) {
    case IXFS_JR_CLEAN:
    case IXFS_JR_REPLAYED:
        return 0;
    case IXFS_JR_REFUSED:
        klog(LOG_WARN, "ixfs", "IXFS: journal damaged or unreadable, volume mounted read-only");
        vol->read_only = 1;
        vol->journal_refused = 1;
        return 0;
    default:
        klog(LOG_ERROR, "ixfs", "IXFS: %s holds changes that cannot be written to their places, not mounted",
             vol->dev->name);
        return -1;
    }
}

/* The block bitmap. One block of it that fails its checksum is taken as all
 * used, and the volume is only read. */
static int ixfs_mount_bitmap(struct ixfs_volume *vol)
{
    uint32_t i;

    vol->bitmap_bytes = (uint32_t)((vol->sb.s_total_blocks + 7u) / 8u);
    vol->block_bitmap = (uint8_t *)kmalloc(vol->bitmap_bytes);
    if (!vol->block_bitmap) {
        klog(LOG_ERROR, "ixfs", "IXFS: cannot allocate bitmap (%u bytes)", (uint64_t)vol->bitmap_bytes);
        return -1;
    }
    for (i = 0; i < vol->sb.s_bitmap_blocks; i++) {
        const uint64_t at = (uint64_t)i * IXFS_BLOCK_SIZE;
        const uint64_t left = vol->bitmap_bytes - at;

        if (ixfs_read_block(vol, vol->sb.s_bitmap_start + i, vol->blk_buf) != 0) {
            if (!vol->j.damaged)
                return -1;
            __builtin_memset(vol->blk_buf, 0xFF, IXFS_BLOCK_SIZE);
            vol->tables_incomplete = 1;
        }
        __builtin_memcpy(vol->block_bitmap + at, vol->blk_buf, left < IXFS_BLOCK_SIZE ? left : IXFS_BLOCK_SIZE);
    }
    vol->sb_written = vol->sb;
    ixfs_init_groups(vol);
    return 0;
}

static int ixfs_mount_steps(struct ixfs_volume *vol)
{
    struct ixfs_vnode *root;

    if (ixfs_mount_identity(vol) != 0)
        return -1;
    if (vol->sb.s_version >= 3u && !vol->sb_damaged && ixfs_mount_journal(vol) != 0)
        return -1;
    /* A device without a write path mounts read-only whatever the format. */
    if (!blkdev_writable(vol->dev)) {
        vol->read_only = 1;
        klog(LOG_WARN, "ixfs", "%s has no write path: mounted read-only", vol->dev->name);
    }
    ixfs_mount_checksums(vol);
    if (ixfs_mount_bitmap(vol) != 0)
        return -1;
    ixfs_mount_tables(vol);
    if (!vol->read_only && !vol->j.damaged && ixfs_journal_attach(vol) != 0) {
        klog(LOG_WARN, "ixfs", "IXFS: no memory for the journal, volume mounted read-only");
        vol->read_only = 1;
    }
    ixfs_settle(vol);

    /* A writable volume is checked once, before anything can use it, and what
     * the check marks used is committed first: until then the allocator could
     * hand out a block the last commit calls free and a file owns. */
    if (!vol->read_only) {
        (void)ixfs_mount_check(vol, (struct ixfs_fsck_report *)0);
        ixfs_settle(vol);
        if (!vol->read_only && ixfs_commit(vol) != 0 && !vol->read_only)
            ixfs_enter_read_only(vol);
    }

    root = ixfs_get_vnode(vol, IXFS_ROOT_INODE);
    if (!root) {
        klog(LOG_ERROR, "ixfs", "IXFS: cannot read root inode");
        return -1;
    }
    ixfs_strcpy(root->node.name, "C:\\", VFS_MAX_NAME);
    root->node.type = VFS_DIRECTORY | VFS_MOUNTPOINT;
    return 0;
}

/* Mount `dev` into `vol`, which is not published: the tests mount a RAM disk
 * into a volume of their own through the same path C: takes. */
int ixfs_mount_volume(struct ixfs_volume *vol, const struct blkdev *dev)
{
    ixfs_volume_reset(vol, dev);
    if (ixfs_mount_steps(vol) != 0) {
        ixfs_volume_drop(vol);
        return -1;
    }
    klog(LOG_DEBUG, "ixfs", "IXFS: \"%s\" v%u, %u MiB, %u/%u blocks free, %u inodes", vol->sb.s_volume_name,
         (uint64_t)vol->sb.s_version, vol->sb.s_total_blocks * IXFS_BLOCK_SIZE / (1024 * 1024),
         (uint64_t)vol->sb.s_free_blocks, (uint64_t)vol->sb.s_total_blocks, (uint64_t)vol->sb.s_total_inodes);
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
 * moves a block or its checksum during the scan, and what is owed is committed
 * first, so the disk and the table describe the same blocks. */
int ixfs_scrub_live(struct ixfs_volume *vol, uint32_t *unproven)
{
    int rc;

    if (ixfs_vol_lock(vol) != 0)
        return -1;
    /* What a read-only volume still owes is newer than the disk: the two
     * differ with no damage. */
    if (vol->read_only ? vol->j.nused != 0 : ixfs_commit(vol) != 0)
        rc = -1;
    else
        rc = ixfs_scrub_volume(vol, unproven);
    ixfs_vol_unlock(vol);
    return rc;
}

/* The checksum table's own blocks: each must be whole and the one in memory.
 * One the next commit rewrites is left out. */
static void ixfs_scrub_table(struct ixfs_volume *vol, uint32_t *buf, struct ixfs_scrub_result *res)
{
    uint32_t bi, stored;

    for (bi = 0; vol->sb.s_version >= 3u && bi < vol->sb.s_checksum_blocks; bi++) {
        if (vol->checksum_dirty[bi / 8u] & (1u << (bi % 8u)))
            continue;
        if (ixfs_disk_read(vol, vol->sb.s_checksum_start + bi, buf) != 0) {
            res->unreadable++;
            continue;
        }
        res->checked++;
        stored = buf[IXFS_CSUMS_PER_BLOCK];
        if (ixfs_checksum_block_crc(buf, bi) == stored && stored == vol->checksum_crc[bi])
            continue;
        klog(LOG_WARN, "ixfs", "scrub: checksum table block %u corrupted", (uint64_t)vol->sb.s_checksum_start + bi);
        res->corrupted++;
    }
}

/* Read every block of `vol` in use that has a checksum and hold it to it: the
 * metadata too, but for what carries its own (ixfs_checksum_covers).
 * In use is what the bitmap marks and, when `in_use` is given, what the check
 * found some file or folder owns, marked or not. Every such block is read, one with no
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

    ixfs_scrub_table(vol, (uint32_t *)buf, res);
    for (i = 1; i < vol->sb.s_total_blocks; i++) {
        int owned = in_use && (in_use[i / 8u] & (1u << (i % 8u)));
        uint32_t stored, computed;

        if (!ixfs_checksum_covers(vol, i))
            continue;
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
