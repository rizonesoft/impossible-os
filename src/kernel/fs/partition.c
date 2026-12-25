/* ============================================================================
 * partition.c -- Partition Scanner & Sub-Block-Device Layer
 *
 * Scans all block devices for GPT (preferred) or MBR partition tables.
 * For each discovered partition, a sub-block-device is registered that
 * transparently offsets all LBA reads/writes by the partition start.
 *
 * After creating sub-devices, each partition's first sector is probed
 * for known filesystem signatures:
 *   - FAT32: BPB boot signature 0x55AA + "FAT32   " at offset 82
 *   - IXFS:  Superblock magic 0x49584653 at offset 0
 *   - NTFS:  OEM ID "NTFS    " at offset 0x03 + boot signature 0x55AA
 *   - ext2:  Magic 0xEF53 at superblock offset 56 (1024 bytes into partition)
 * ============================================================================ */

#include "kernel/fs/partition.h"
#include "kernel/fs/mbr.h"
#include "kernel/fs/gpt.h"
#include "kernel/fs/fat32.h"
#include "kernel/fs/ixfs.h"
#include "kernel/fs/ntfs.h"
#include "kernel/fs/vfs.h"
#include "kernel/drivers/blkdev.h"
#include "kernel/drivers/serial.h"
#include "kernel/klog.h"
#include "kernel/mm/heap.h"
#include "kernel/grow_table.h"
#include "kernel/boot_info.h"   /* g_boot_info.boot_partition_guid -- A/B boot-disk binding */
#include "kernel/printk.h"
#include "boot/ab_boot_metadata.h"  /* A/B metadata write logic + validators (TODO-21 sec5/7) */

/* ---- Partition storage ----
 * Records live in a grow_table, backed as the scan reaches them and bounded
 * by memory rather than a fixed count, so no number of earlier disks can
 * leave a later disk (and its boot root) unrecorded. The boot-time scan is
 * the only writer; part_count is published with a release store after a
 * record is complete, and readers load it with acquire. */
static struct grow_table parts = GROW_TABLE_INIT(struct partition_info);
static int part_count;
/* The first record of the disk being scanned: a disk's partitions are
 * registered together, so an extent is checked against its own disk's
 * records only, not every disk's. Written by the single-threaded scan. */
static int s_disk_first;

static struct partition_info *part_at(int i)
{
    return (struct partition_info *)grow_table_at(&parts, (uint32_t)i);
}

/* ---- String helper ---- */
static void part_strcpy(char *dst, const char *src, int n)
{
    int i;
    for (i = 0; i < n - 1 && src[i]; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

static int part_strlen(const char *s)
{
    int n = 0;
    while (s[n]) n++;
    return n;
}

/* Case-insensitive string compare */
static int part_streqi(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return 0;
        a++; b++;
    }
    return *a == *b;
}

int partition_blackbox_usable(int named, int fs_type, int all_scanned)
{
    return named == 1 && fs_type == PART_FS_FAT32 && all_scanned;
}

int partition_is_boot_blackbox(const struct partition_info *pi, int boot_disk)
{
    return boot_disk >= 0 && pi->disk_index == boot_disk && part_streqi(pi->gpt_name, "BlackBox");
}

/* Simple itoa for small positive numbers */
static void part_itoa(int val, char *buf)
{
    char tmp[8];
    int i = 0, j;
    if (val == 0) { buf[0] = '0'; buf[1] = '\0'; return; }
    while (val > 0 && i < 7) {
        tmp[i++] = '0' + (val % 10);
        val /= 10;
    }
    for (j = 0; j < i; j++)
        buf[j] = tmp[i - 1 - j];
    buf[i] = '\0';
}

/* ---- Sub-blkdev read/write callbacks ---- */

static int part_read(uint64_t lba, uint32_t count, void *buf, void *drv_data)
{
    struct partition_info *pi = (struct partition_info *)drv_data;
    /* Bounds check */
    if (lba + count > pi->sector_count)
        return -1;
    return blkdev_read(pi->parent, pi->start_lba + lba, count, buf);
}

static int part_write(uint64_t lba, uint32_t count, const void *buf,
                      void *drv_data)
{
    struct partition_info *pi = (struct partition_info *)drv_data;
    if (pi->read_only || lba + count > pi->sector_count)
        return -1;
    return blkdev_write(pi->parent, pi->start_lba + lba, count, buf);
}

static int part_flush(void *drv_data)
{
    /* Device write caches are per-disk, not per-partition: forward the
     * sync to the parent so vfs_flush durability holds on partitions. */
    struct partition_info *pi = (struct partition_info *)drv_data;
    return blkdev_sync(pi->parent);
}

/* ---- Filesystem probing ---- */

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

/* Check for FAT32: boot signature 0x55AA at offset 510,
 * "FAT32   " at offset 82, and valid bytes_per_sector. */
static int probe_fat32(const uint8_t *sect)
{
    uint16_t sig = read_le16(sect + 510);
    if (sig != 0xAA55)
        return 0;

    /* Check for FAT32 filesystem type string at BPB offset 82 */
    if (sect[82] == 'F' && sect[83] == 'A' &&
        sect[84] == 'T' && sect[85] == '3' && sect[86] == '2')
        return 1;

    /* Also accept if sectors_per_fat_16 == 0 (FAT32 indicator) and
     * bytes_per_sector is valid */
    {
        uint16_t bps = read_le16(sect + 11);
        uint16_t spf16 = read_le16(sect + 22);
        if (bps == 512 && spf16 == 0 && sect[13] != 0)
            return 1;
    }

    return 0;
}

/* Check for IXFS: magic 0x49584653 at offset 0 of superblock (sector 0) */
static int probe_ixfs(const uint8_t *sect)
{
    uint32_t magic = read_le32(sect);
    return (magic == 0x49584653) ? 1 : 0;
}

/* Check for ext2: magic 0xEF53 at offset 56 within the superblock.
 * The ext2 superblock starts at byte 1024 (sector 2 for 512-byte sectors).
 * We receive sector 2 data in 'sect'. */
static int probe_ext2_sector2(const uint8_t *sect)
{
    /* ext2 superblock magic at offset 56 relative to the superblock start.
     * Since superblock is at byte 1024 and sector 2 starts at byte 1024,
     * the magic is at offset 56 in this sector. */
    uint16_t magic = read_le16(sect + 56);
    return (magic == 0xEF53) ? 1 : 0;
}

static int probe_filesystem_in(const struct blkdev *sub_dev, uint8_t *sect);

/* Every read lands in a buffer of the device's own sector size (a 4 KiB
 * logical-sector disk returns 4096 bytes for one sector). */
static int probe_filesystem(const struct blkdev *sub_dev)
{
    uint8_t *sect;
    int fs;

    if (!blkdev_sector_size_ok(sub_dev))
        return PART_FS_UNKNOWN;
    sect = (uint8_t *)kmalloc(sub_dev->sector_size);
    if (!sect)
        return PART_FS_UNKNOWN;
    fs = probe_filesystem_in(sub_dev, sect);
    kfree(sect);
    return fs;
}

static int probe_filesystem_in(const struct blkdev *sub_dev, uint8_t *sect)
{
    uint32_t ss = sub_dev->sector_size;

    /* Read sector 0 of the partition */
    if (blkdev_read(sub_dev, 0, 1, sect) != 0)
        return PART_FS_UNKNOWN;

    if (probe_ixfs(sect))
        return PART_FS_IXFS;

    /* NTFS must be probed before FAT32: the FAT32 fallback heuristic
     * (0x55AA + bps=512 + sectors_per_fat_16=0 + spc!=0) also matches
     * NTFS boot sectors.  The NTFS OEM ID check is more specific. */
    if (ntfs_probe(sect))
        return PART_FS_NTFS;

    if (probe_fat32(sect))
        return PART_FS_FAT32;

    /* ext2: the superblock starts at byte 1024 (sector 2 on 512-byte
     * media, inside sector 0 on 4 KiB media). */
    if (blkdev_read(sub_dev, 1024u / ss, 1, sect) == 0) {
        if (probe_ext2_sector2(sect + (1024u % ss)))
            return PART_FS_EXT2;
    }

    return PART_FS_UNKNOWN;
}

const char *partition_fs_name(int fs_type)
{
    switch (fs_type) {
    case PART_FS_FAT32: return "FAT32";
    case PART_FS_IXFS:  return "IXFS";
    case PART_FS_EXT2:  return "ext2";
    case PART_FS_NTFS:  return "NTFS";
    default:            return "Unknown";
    }
}

/* ---- Register a partition as a sub-blkdev ---- */

int partition_child_read_only(const struct blkdev *parent, int stale_map)
{
    return (stale_map || !parent || !blkdev_writable(parent)) ? 1 : 0;
}

int partition_extent_inside(uint64_t disk_sectors, uint64_t start_lba, uint64_t sector_count)
{
    return sector_count != 0 && start_lba < disk_sectors && sector_count <= disk_sectors - start_lba;
}

int partition_extents_overlap(uint64_t a_start, uint64_t a_count, uint64_t b_start, uint64_t b_count)
{
    /* Both inside one disk, so neither end wraps. */
    return a_start < b_start + b_count && b_start < a_start + a_count;
}

/* An extent a partition may take: inside its disk and over no partition
 * already registered there. The scan is the only writer of the table. */
static int partition_extent_admissible(const struct blkdev *parent, uint64_t start_lba, uint64_t sector_count)
{
    int i;

    if (!parent || !partition_extent_inside(parent->sector_count, start_lba, sector_count))
        return 0;
    for (i = s_disk_first; i < part_count; i++) {
        const struct partition_info *o = part_at(i);

        if (o->parent == parent &&
            partition_extents_overlap(start_lba, sector_count, o->start_lba, o->sector_count))
            return 0;
    }
    return 1;
}

static void register_partition(const struct blkdev *parent,
                                int disk_idx, int part_num,
                                uint64_t start_lba, uint64_t sector_count,
                                const char *type_name,
                                const char *part_name,
                                int ixfs_slot,
                                int is_recovery,
                                const struct gpt_guid *unique_guid,
                                int read_only)
{
    struct partition_info *pi;
    struct blkdev sub = {0};   /* zero optional callbacks (flush/discard/shutdown) */
    char name[16];
    char num_buf[8];   /* part_itoa writes up to 7 digits and a NUL */
    int pos;

    if (!partition_extent_admissible(parent, start_lba, sector_count)) {
        klog(LOG_WARN, "blk", "disk %u partition %u: LBA %llu + %llu runs past the disk or over another; not used",
             (uint64_t)disk_idx, (uint64_t)part_num, start_lba, sector_count);
        return;
    }
    {
        /* The scan is the only writer, so storage is backed in place. */
        struct grow_table_prep prep;

        if (grow_table_prepare(&parts, (uint32_t)part_count, &prep) != 0 ||
            grow_table_install(&parts, (uint32_t)part_count, &prep) != 0) {
            grow_table_release(&prep);
            klog(LOG_ERROR, "blk", "No memory for disk %u partition %u",
                 (uint64_t)disk_idx, (uint64_t)part_num);
            return;
        }
        grow_table_release(&prep);
    }

    /* Build name like "disk0p1" */
    part_strcpy(name, "disk", sizeof(name));
    part_itoa(disk_idx, num_buf);
    pos = part_strlen(name);
    part_strcpy(name + pos, num_buf, (int)sizeof(name) - pos);
    pos = part_strlen(name);
    name[pos] = 'p'; name[pos + 1] = '\0';
    pos = part_strlen(name);
    part_itoa(part_num, num_buf);
    part_strcpy(name + pos, num_buf, (int)sizeof(name) - pos);

    /* Fill partition info */
    pi = part_at(part_count);
    pi->parent       = parent;
    pi->start_lba    = start_lba;
    pi->sector_count = sector_count;
    pi->disk_index   = disk_idx;
    pi->part_index   = part_num;
    pi->fs_type      = PART_FS_UNKNOWN;  /* Probed after registration */
    pi->is_efi       = (type_name && type_name[0] == 'E' && type_name[1] == 'F'
                        && type_name[2] == 'I') ? 1 : 0;
    pi->ixfs_slot    = ixfs_slot;   /* A/B slot identity (-1 if not IXFS-family) */
    pi->is_recovery  = is_recovery; /* read-only recovery partition (never mounted) */
    pi->is_ab_meta   = 0;           /* set by the GPT scan for the metadata type */
    /* No write path from a stale-map GPT fallback, nor over a parent that
     * has none: a child never publishes a capability its parent lacks. */
    pi->read_only    = partition_child_read_only(parent, read_only);
    if (unique_guid)
        pi->unique_guid = *unique_guid;
    else
        pi->unique_guid = (struct gpt_guid){0};  /* MBR/raw: no GPT GUID */
    /* Store GPT partition name for drive letter assignment */
    pi->gpt_name[0] = '\0';
    if (part_name) {
        int j;
        for (j = 0; part_name[j] && j < 36; j++)
            pi->gpt_name[j] = part_name[j];
        pi->gpt_name[j] = '\0';
    }

    /* Build sub-blkdev. Zero-init first: blkdev_register copies the
     * struct, and a garbage function pointer in an unset member (flush,
     * discard) is a wild indirect call later (#UD at boot, 2026-06-12
     * incident -- blkdev_sync on a partition jumped into boot_info). */
    sub = (struct blkdev){0};
    part_strcpy(sub.name, name, sizeof(sub.name));
    sub.sector_size  = parent->sector_size;
    sub.sector_count = sector_count;
    sub.read         = part_read;
    /* A read-only partition registers without a write path, before any
     * filesystem is probed, so every mount sees it (blkdev_writable). */
    sub.write        = pi->read_only ? NULL : part_write;
    sub.flush        = pi->read_only ? NULL : part_flush;
    sub.driver_data  = (void *)pi;
    sub.active       = 1;

    if (blkdev_register(&sub) != 0) {
        serial_write("[PART] Failed to register sub-blkdev\n");
        return;
    }

    /* Now probe filesystem on the newly registered sub-device */
    {
        const struct blkdev *registered = blkdev_get(name);
        if (registered)
            pi->fs_type = probe_filesystem(registered);
    }

    /* Log: "Disk 0, Partition 1: FAT32, 16 MiB" */
    {
        uint64_t mb = sector_count * parent->sector_size / (1024 * 1024);
        if (type_name && type_name[0])
            klog(LOG_DEBUG, "blk", "Disk %u, Partition %u: %s, %u MiB (%s)",
                 (uint64_t)disk_idx, (uint64_t)part_num,
                 partition_fs_name(pi->fs_type), mb, type_name);
        else
            klog(LOG_DEBUG, "blk", "Disk %u, Partition %u: %s, %u MiB",
                 (uint64_t)disk_idx, (uint64_t)part_num,
                 partition_fs_name(pi->fs_type), mb);
    }

    __atomic_store_n(&part_count, part_count + 1, __ATOMIC_RELEASE);
}

/* ---- Main scanner ---- */

/* Set when a block device could not be scanned (sector size, memory or a
 * sector 0 read). The boot disk is then not known for certain: a clone
 * carrying the boot ESP's GUID may be the only match. Written during the
 * single-threaded boot scan, read by the mount pass after it. */
static int g_scan_incomplete;

static void scan_device_in(const struct blkdev *dev, int disk_idx, uint8_t *sect);

/* Sector 0 is read into a buffer of the device's own sector size. */
static void scan_device(const struct blkdev *dev, int disk_idx)
{
    uint8_t *sect;

    if (!blkdev_sector_size_ok(dev)) {
        klog(LOG_WARN, "blk", "%s: sector size %u not scanned",
             dev ? dev->name : "?", (uint64_t)(dev ? dev->sector_size : 0));
        __atomic_store_n(&g_scan_incomplete, 1, __ATOMIC_RELEASE);
        return;
    }
    sect = (uint8_t *)kmalloc(dev->sector_size);
    if (!sect) {
        __atomic_store_n(&g_scan_incomplete, 1, __ATOMIC_RELEASE);
        return;
    }
    s_disk_first = part_count;
    scan_device_in(dev, disk_idx, sect);
    kfree(sect);
}

static void scan_device_in(const struct blkdev *dev, int disk_idx, uint8_t *sect)
{
    struct mbr_table mtbl;
    int i;

    if (blkdev_read(dev, 0, 1, sect) != 0) {
        klog(LOG_WARN, "blk", "%s: sector 0 unreadable, not scanned", dev->name);
        __atomic_store_n(&g_scan_incomplete, 1, __ATOMIC_RELEASE);
        return;
    }

    mtbl = mbr_parse(sect);
    if (!mtbl.valid) {
        /* No partition table -- try "super-floppy" mode:
         * treat the entire device as a single raw partition.
         * This handles bare FAT32/exFAT/ext2 images without MBR/GPT. */
        int fs = probe_filesystem(dev);
        if (fs != PART_FS_UNKNOWN) {
            klog(LOG_DEBUG, "blk", "%s: no partition table, raw %s volume",
                   dev->name, partition_fs_name(fs));
            register_partition(dev, disk_idx, 1,
                               0, dev->sector_count, "Raw Volume", NULL, -1, 0, NULL, 0);
        }
        return;
    }

    /* Check for GPT (protective MBR with type 0xEE) */
    if (mtbl.has_gpt) {
        struct gpt_table gtbl = gpt_parse(dev, sect);
        if (gtbl.valid && gtbl.count > 0) {
            int gi;
            klog(LOG_DEBUG, "blk", "%s: %u partition(s)",
                   dev->name, (uint64_t)gtbl.count);
            for (gi = 0; gi < gtbl.count; gi++) {
                uint64_t sectors = gtbl.parts[gi].end_lba
                                 - gtbl.parts[gi].start_lba + 1;
                int before = part_count;
                register_partition(dev, disk_idx, gi + 1,
                                  gtbl.parts[gi].start_lba, sectors,
                                  gpt_type_name(&gtbl.parts[gi].type_guid),
                                  gtbl.parts[gi].name,
                                  gpt_ixfs_slot(&gtbl.parts[gi].type_guid),
                                  gpt_is_recovery(&gtbl.parts[gi].type_guid),
                                  &gtbl.parts[gi].unique_guid,
                                  gtbl.read_only || gpt_entry_read_only(&gtbl.parts[gi]));
                if (part_count > before)
                    part_at(before)->is_ab_meta =
                        gpt_is_ab_meta(&gtbl.parts[gi].type_guid);
            }
        }
        return;  /* GPT found -- skip MBR */
    }

    /* MBR partitions */
    if (mtbl.count > 0) {
        klog(LOG_DEBUG, "blk", "%s: MBR %u partition(s), disk sig 0x%08X",
               dev->name, (uint64_t)mtbl.count,
               (uint64_t)mtbl.disk_signature);

        /* Register primary partitions (skip extended containers) */
        for (i = 0; i < mtbl.count; i++) {
            if (mtbl.parts[i].is_extended)
                continue;  /* Don't register the container itself */
            register_partition(dev, disk_idx, i + 1,
                              (uint64_t)mtbl.parts[i].start_lba,
                              (uint64_t)mtbl.parts[i].sector_count,
                              mbr_type_name(mtbl.parts[i].type), NULL, -1, 0, NULL, 0);
        }

        /* Walk EBR chain for each extended partition. Logical numbers run on
         * across containers, so a second one never reuses a first's name. */
        int logical_seen = 0;

        for (i = 0; i < mtbl.count; i++) {
            if (!mbr_extended_first(&mtbl, i))
                continue;
            {
                struct mbr_entry logical[32];
                int lcount = mbr_walk_ebr(dev,
                                          mtbl.parts[i].start_lba,
                                          dev->sector_count,
                                          logical, 32);
                if (lcount > 0) {
                    int li;
                    for (li = 0; li < lcount; li++) {
                        register_partition(dev, disk_idx, 5 + logical_seen + li,
                                          (uint64_t)logical[li].start_lba,
                                          (uint64_t)logical[li].sector_count,
                                          mbr_type_name(logical[li].type),
                                          NULL, -1, 0, NULL, 0);
                    }
                    logical_seen += lcount;
                }
            }
        }
    } else {
        /* MBR signature present (0x55AA) but no usable partition entries.
         * This happens with bare FAT32/exFAT volumes whose BPB shares
         * the same boot signature as MBR.  Try super-floppy mode. */
        int fs = probe_filesystem(dev);
        if (fs != PART_FS_UNKNOWN) {
            printk("[RAW] %s: no partition table, raw %s volume\n",
                   dev->name, partition_fs_name(fs));
            register_partition(dev, disk_idx, 1,
                               0, dev->sector_count, "Raw Volume", NULL, -1, 0, NULL, 0);
        }
    }
}

void partition_scan_all(void)
{
    int i;
    int base_count = blkdev_count();

    for (i = 0; i < base_count; i++) {
        const struct blkdev *dev = blkdev_get_by_index(i);
        if (!dev) continue;
        scan_device(dev, i);
    }
}

/* A/B dual-slot (TODO-21): the slot whose IXFS was actually mounted as C: and
 * whether it differs from the bootloader's selection. Written once, single-
 * threaded, during partition_mount_filesystems() at boot; read afterward by
 * the mark-boot-successful path. No concurrent writers, so no lock needed. */
static int g_ab_mounted_slot = -1;
static int g_ab_mounted_disk = -1;   /* disk_index of the mounted slot root */
static int g_ab_slot_mismatch = 0;

int ab_boot_mounted_slot(void) { return g_ab_mounted_slot; }
int ab_boot_slot_mismatch(void) { return g_ab_slot_mismatch; }

static void part_build_subdev_name(const struct partition_info *pi,
                                   char *name, int name_sz);

int ab_meta_partition_eligible(const struct partition_info *pi, int mounted_disk,
                               uint64_t md_lba, uint32_t md_blocks)
{
    return pi && mounted_disk >= 0 && pi->disk_index == mounted_disk &&
           pi->is_ab_meta && md_lba != 0 && md_blocks != 0 &&
           pi->start_lba == md_lba && pi->sector_count == (uint64_t)md_blocks;
}

int ab_mark_good_base(const struct ab_boot_metadata *c0, int v0,
                      const struct ab_boot_metadata *c1, int v1,
                      struct ab_boot_metadata *out)
{
    const struct ab_boot_metadata *win = (const struct ab_boot_metadata *)0;

    if (!ab_boot_meta_select_newest(v0 ? c0 : (const struct ab_boot_metadata *)0,
                                    v1 ? c1 : (const struct ab_boot_metadata *)0,
                                    &win) || !win)
        return -1;
    *out = *win;
    return 0;
}

/* Locate the A/B-metadata sub-blkdev the mark-good write may target: the one
 * partition that ab_meta_partition_eligible accepts, on the disk the selected
 * root was mounted from. The boot-disk GUID is not consulted again: when it
 * could not identify a disk, the mount inferred one, and only that binding
 * says which disk this boot runs from. *out_unbound is set when the disk
 * publishes a metadata range but no single eligible partition exists, so the
 * caller refuses instead of reporting a non-A/B disk. */
static const struct blkdev *ab_find_meta_blkdev(int *out_unbound)
{
    uint64_t md_lba = g_boot_info.ab_meta_lba;
    const struct partition_info *hit = (const struct partition_info *)0;
    int i, n = 0;

    *out_unbound = 0;
    if (md_lba == 0)
        return (const struct blkdev *)0;   /* no A/B metadata partition */
    for (i = 0; i < part_count; i++) {
        if (ab_meta_partition_eligible(part_at(i), g_ab_mounted_disk, md_lba,
                                       g_boot_info.ab_meta_block_count)) {
            hit = part_at(i);
            n++;
        }
    }
    if (n != 1) {
        *out_unbound = 1;
        return (const struct blkdev *)0;
    }
    {
        char name[16];
        part_build_subdev_name(hit, name, (int)sizeof(name));
        return blkdev_get(name);
    }
}

/* Read one ab_boot_metadata copy at byte offset `byte_off` within the MD
 * partition into *out. Returns 1 on a clean block read (record still must pass
 * ab_boot_meta_is_valid), 0 on geometry/read error. */
static int ab_read_meta_copy_k(const struct blkdev *dev, uint32_t byte_off,
                               struct ab_boot_metadata *out)
{
    uint32_t bs = dev->sector_size;
    uint8_t buf[4096];
    if (bs < AB_BOOT_META_SIZE || bs > sizeof(buf))
        return 0;
    if (byte_off % bs != 0)
        return 0;   /* copies are block-aligned by contract (0 and 4096) */
    if (blkdev_read(dev, (uint64_t)(byte_off / bs), 1, buf) != 0)
        return 0;
    {
        unsigned int i;
        unsigned char *d = (unsigned char *)out;
        for (i = 0; i < AB_BOOT_META_SIZE; i++)
            d[i] = buf[i];
    }
    return 1;
}

/* A/B mark-boot-successful (TODO-21 sec5): reset the active slot's tries to 0
 * and set successful=1, persisted to the A/B-metadata partition with a
 * power-fail-atomic single-copy write (sec7 logic: overwrite the
 * lower-generation/invalid copy with a strictly-greater generation; a crash
 * leaves the other copy valid). Called once at boot acceptance (steady state).
 * Returns 0 on success, -1 on refusal/failure (boot proceeds either way -- a
 * failed mark-good just means the next boot may count a try). NOT marked good
 * when the kernel mounted a DIFFERENT slot than the bootloader selected
 * (g_ab_slot_mismatch) -- that would bless the wrong physical root. */
int ab_boot_mark_slot_successful(int active_slot)
{
    const struct blkdev *dev;
    struct ab_boot_metadata c0, c1, rec;
    int got0, got1, v0, v1;
    unsigned int target, next_gen, off;
    uint32_t bs;
    uint8_t buf[4096];

    if (active_slot < 0 || (unsigned int)active_slot >= AB_BOOT_SLOT_COUNT)
        return -1;
    {
        int unbound = 0;
        dev = ab_find_meta_blkdev(&unbound);
        if (!dev && unbound) {
            klog(LOG_WARN, "blk", "A/B: mark-good refused -- metadata partition "
                 "not found on the mounted root's disk with the published range");
            return -1;
        }
    }
    if (!dev)
        return 0;   /* non-A/B disk / no metadata partition -- nothing to mark */
    /* This is an A/B disk (metadata partition present). Refuse UNLESS the
     * kernel actually mounted EXACTLY the selected slot's root as C:. The
     * g_ab_slot_mismatch flag alone is insufficient: a metadata-present disk
     * whose slot-root tags are missing/corrupt falls to the legacy first-IXFS
     * mount with g_ab_mounted_slot=-1 (or a wrong slot) and mismatch=0, so a
     * boot from the wrong/untracked root could otherwise bless active_slot.
     * The mounted==selected equality is the authoritative guard. */
    if (g_ab_mounted_slot != active_slot) {
        klog(LOG_WARN, "blk",
             "A/B: mark-good refused -- mounted slot %d != selected slot %d",
             (uint64_t)g_ab_mounted_slot, (uint64_t)active_slot);
        return -1;
    }
    bs = dev->sector_size;
    if (bs < AB_BOOT_META_SIZE || bs > sizeof(buf))
        return -1;

    got0 = ab_read_meta_copy_k(dev, AB_META_COPY0_BYTE_OFF, &c0);
    got1 = ab_read_meta_copy_k(dev, AB_META_COPY1_BYTE_OFF, &c1);
    if (!got0 || !got1) {
        klog(LOG_WARN, "blk",
             "A/B: mark-good -- metadata block unreadable, cannot mark good");
        return -1;
    }
    v0 = ab_boot_meta_is_valid(&c0);
    v1 = ab_boot_meta_is_valid(&c1);

    /* Base the new record on the newest valid copy. Two invalid copies at
     * acceptance are damage (the loader already charged this attempt), and
     * defaults would erase the other slot's state: refuse, write nothing. */
    if (ab_mark_good_base(&c0, v0, &c1, v1, &rec) != 0) {
        klog(LOG_WARN, "blk",
             "A/B: mark-good refused -- no valid metadata copy (damaged history)");
        return -1;
    }

    next_gen = ab_boot_meta_next_generation(v0, c0.generation, v1, c1.generation);
    if (next_gen == 0u) {
        klog(LOG_WARN, "blk",
             "A/B: mark-good -- generation exhausted, refusing write");
        return -1;
    }
    target = ab_boot_meta_write_target(v0, c0.generation, v1, c1.generation);

    /* Apply the mark-good mutation + the strictly-greater generation. */
    rec.active_slot = (unsigned int)active_slot;
    rec.slot[active_slot].tries = 0u;
    rec.slot[active_slot].successful = 1u;
    rec.generation = next_gen;
    ab_boot_meta_finalize(&rec);

    /* Power-fail-atomic single-copy read-modify-write of the target copy. */
    off = (target == 0u) ? AB_META_COPY0_BYTE_OFF : AB_META_COPY1_BYTE_OFF;
    if (off % bs != 0)
        return -1;
    if (blkdev_read(dev, (uint64_t)(off / bs), 1, buf) != 0)
        return -1;
    {
        unsigned int i;
        const unsigned char *s = (const unsigned char *)&rec;
        for (i = 0; i < AB_BOOT_META_SIZE; i++)
            buf[i] = s[i];
    }
    if (blkdev_write(dev, (uint64_t)(off / bs), 1, buf) != 0) {
        klog(LOG_WARN, "blk", "A/B: mark-good -- metadata write failed");
        return -1;
    }
    /* Durability is the whole point of the atomic write: a flush failure means
     * the record may live only in a volatile device cache, so the next boot
     * could read stale tries/successful and roll back a healthy slot. Treat a
     * flush failure as a write failure -- do NOT report success. */
    if (blkdev_sync(dev) != 0) {
        klog(LOG_WARN, "blk",
             "A/B: mark-good -- metadata flush failed (not durable)");
        return -1;
    }
    klog(LOG_INFO, "blk",
         "A/B: boot marked successful (slot %d, copy %u, gen %u)",
         (uint64_t)active_slot, (uint64_t)target, (uint64_t)next_gen);
    return 0;
}

/* Build the "disk<D>p<P>" sub-blkdev name for a partition. */
static void part_build_subdev_name(const struct partition_info *pi,
                                   char *name, int name_sz)
{
    char num_buf[4];
    int pos;
    part_strcpy(name, "disk", name_sz);
    part_itoa(pi->disk_index, num_buf);
    pos = part_strlen(name);
    part_strcpy(name + pos, num_buf, name_sz - pos);
    pos = part_strlen(name);
    name[pos] = 'p'; name[pos + 1] = '\0';
    pos = part_strlen(name);
    part_itoa(pi->part_index, num_buf);
    part_strcpy(name + pos, num_buf, name_sz - pos);
}

/* Boot-disk lookup result sentinels (negative = no single disk identified). */
#define AB_BOOT_DISK_NONE       (-1)  /* non-GPT / no match -> infer or legacy */
#define AB_BOOT_DISK_AMBIGUOUS  (-2)  /* >1 GUID match (cloned disks) -> fail closed */

/* Identify the boot disk's disk_index by matching the ESP unique GUID the
 * bootloader recorded in boot_info.boot_partition_guid (raw on-disk bytes, the
 * layout gpt.c parses). GPT unique GUIDs are untrusted disk data and disk
 * CLONES routinely duplicate them, so this requires EXACTLY ONE match against
 * an EFI System Partition (the boot partition is the ESP): returns that
 * disk_index, AB_BOOT_DISK_AMBIGUOUS when more than one ESP carries the GUID
 * (cloned/duplicated -> caller fails closed), or AB_BOOT_DISK_NONE when there
 * is no GPT boot / all-zero GUID / no match. A/B root selection is restricted
 * to the identified disk so a same-slot IXFS on a DIFFERENT physical disk
 * cannot be mounted as the system root (TODO-21). */
static int ab_boot_disk_index(void)
{
    const uint8_t *p = g_boot_info.boot_partition_guid;
    struct gpt_guid bg;
    int i, z, found = AB_BOOT_DISK_NONE, count = 0;

    if (g_boot_info.boot_partition_style != 2)
        return AB_BOOT_DISK_NONE;  /* non-GPT boot -- no GPT unique GUID */

    bg.data1 = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
               ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    bg.data2 = (uint16_t)p[4] | ((uint16_t)p[5] << 8);
    bg.data3 = (uint16_t)p[6] | ((uint16_t)p[7] << 8);
    for (i = 0; i < 8; i++)
        bg.data4[i] = p[8 + i];

    z = (bg.data1 == 0 && bg.data2 == 0 && bg.data3 == 0);
    for (i = 0; z && i < 8; i++)
        if (bg.data4[i]) z = 0;
    if (z)
        return AB_BOOT_DISK_NONE;  /* all-zero -- not a real GPT GUID */

    for (i = 0; i < part_count; i++) {
        if (part_at(i)->is_efi &&
            gpt_guid_equal(&part_at(i)->unique_guid, &bg)) {
            found = part_at(i)->disk_index;
            count++;
        }
    }
    if (count == 1) return found;
    if (count > 1)  return AB_BOOT_DISK_AMBIGUOUS;  /* cloned/duplicated GUID */
    return AB_BOOT_DISK_NONE;
}

/* Mount the active A/B slot's IXFS as C:. Prefer the partition whose
 * ixfs_slot matches the bootloader's selection. On an A/B (slot-tagged) disk
 * the kernel mounts ONLY the selected slot -- it never cross-mounts another
 * slot's root, because the bootloader already rejected the alternative (a
 * cross-slot fallback would boot the metadata-rejected, possibly-exhausted
 * root and defeat rollback). If the selected slot is absent or fails to init,
 * C: is left unmounted (g_ab_slot_mismatch=1): this boot will not reach
 * mark-boot-successful, so the slot's tries run out and the bootloader takes
 * the other slot, if that one can still boot. Only a disk with NO slot-tagged IXFS (legacy
 * single-slot / raw volume) keeps the first-IXFS fallback. Success is recorded
 * in g_ab_mounted_slot (>= 0). */
/* Attempt to mount part_at(idx)'s IXFS as C:. Returns 1 on success (records
 * g_ab_mounted_slot), 0 if the partition's filesystem is not mountable IXFS or
 * ixfs_init fails. */
static int try_mount_ixfs_as_c(int idx)
{
    struct partition_info *pi = part_at(idx);
    char name[16];
    const struct blkdev *sub_dev;

    if (pi->fs_type != PART_FS_IXFS)
        return 0;  /* selected slot's root failed to probe as IXFS (corrupt) */
    part_build_subdev_name(pi, name, (int)sizeof(name));
    sub_dev = blkdev_get(name);
    if (!sub_dev)
        return 0;
    if (ixfs_init(sub_dev) != 0) {
        klog(LOG_WARN, "blk", "IXFS: failed to init %s", name);
        return 0;
    }
    vfs_mount('C', ixfs_get_driver(), ixfs_get_root());
    g_ab_mounted_slot = pi->ixfs_slot;
    g_ab_mounted_disk = pi->disk_index;
    return 1;
}

static void mount_active_ixfs(int active_slot)
{
    int i;
    int target = -1;        /* partition index of the selected slot's partition */
    int first = -1;         /* first mountable IXFS (legacy non-A/B fallback) */
    int have_slot_tagged = 0;

    /* Determine which disk A/B root selection binds to. Prefer the boot disk
     * (ESP GUID match). If that cannot be identified, infer the SOLE disk that
     * carries slot-tagged partitions. If slot-tagged partitions exist on MORE
     * THAN ONE disk and the boot disk is unknown, the choice is ambiguous --
     * fail closed rather than risk mounting another disk's same-slot root.
     *
     * A/B detection keys on the GPT slot tag (`ixfs_slot >= 0`), NOT on the
     * filesystem probe: a slot whose root is corrupt enough to fail probe_ixfs
     * is still an A/B slot, and must NOT let the disk fall through to the
     * legacy first-IXFS path (which could mount the wrong root and hide the
     * failure). The filesystem probe gates only whether the SELECTED slot is
     * actually mountable (try_mount_ixfs_as_c). */
    int bind_disk = ab_boot_disk_index();   /* >=0 boot disk; NONE/AMBIGUOUS */
    int ab_ambiguous = 0;
    if (bind_disk == AB_BOOT_DISK_AMBIGUOUS) {
        /* The boot partition GUID matched MORE THAN ONE ESP (cloned/duplicated
         * disks) -- cannot trust which physical disk we booted from. */
        ab_ambiguous = 1;
    } else if (bind_disk == AB_BOOT_DISK_NONE) {
        /* Boot disk not identifiable by GUID -- infer the SOLE disk carrying
         * slot-tagged partitions. Slot-tagged partitions on MORE THAN ONE disk
         * with no boot-disk match is ambiguous: fail closed. */
        int sole = -2;  /* -2 = none seen, -1 = multiple disks */
        for (i = 0; i < part_count; i++) {
            struct partition_info *pi = part_at(i);
            if (pi->is_efi || pi->ixfs_slot < 0)
                continue;
            if (sole == -2) sole = pi->disk_index;
            else if (sole != pi->disk_index) sole = -1;
        }
        if (sole >= 0) bind_disk = sole;        /* exactly one A/B disk */
        else if (sole == -1) ab_ambiguous = 1;  /* multiple A/B disks, boot disk unknown */
        /* sole == -2: no slot-tagged partition at all -> legacy, bind_disk stays NONE */
    }
    if (ab_ambiguous) {
        g_ab_slot_mismatch = 1;
        klog(LOG_WARN, "blk",
             "A/B: boot disk ambiguous (duplicate GUID or multiple A/B disks) "
             "-- C: not mounted (fail-closed)");
        return;
    }

    for (i = 0; i < part_count; i++) {
        struct partition_info *pi = part_at(i);
        if (pi->is_efi)
            continue;
        /* Bind selection to the chosen disk: a partition on a different
         * physical disk is NOT a candidate. */
        if (bind_disk >= 0 && pi->disk_index != bind_disk)
            continue;
        /* Slot tag drives A/B detection + target (FS-independent). */
        if (pi->ixfs_slot >= 0) {
            have_slot_tagged = 1;
            if (pi->ixfs_slot == active_slot && target < 0)
                target = i;
        }
        /* Legacy fallback candidate: first mountable IXFS volume. */
        if (pi->fs_type == PART_FS_IXFS && first < 0)
            first = i;
    }

    if (have_slot_tagged) {
        /* A/B disk: mount ONLY the selected slot. No cross-slot/cross-disk
         * fallback -- the bootloader already rejected the alternatives. If the
         * selected slot is absent, its root failed to probe as IXFS, or
         * ixfs_init fails, leave C: unmounted: this boot will not reach
         * mark-boot-successful, so the slot's tries run out and the bootloader
         * takes the other slot, if that one can still boot. */
        if (target >= 0 && try_mount_ixfs_as_c(target)) {
            g_ab_slot_mismatch = 0;
            klog(LOG_INFO, "blk", "A/B: mounted slot %d as C:",
                 (uint64_t)active_slot);
            return;
        }
        g_ab_slot_mismatch = 1;
        klog(LOG_WARN, "blk",
             "A/B: selected slot %d root unavailable/corrupt -- C: not mounted "
             "(boot will fail; once its tries are used up the loader looks for another slot)",
             (uint64_t)active_slot);
        return;
    }

    /* Legacy / non-A/B disk: mount the first mountable IXFS as C:. */
    if (first >= 0)
        (void)try_mount_ixfs_as_c(first);
}

void partition_mount_filesystems(int active_slot)
{
    int i;
    /* C: = the active A/B slot's IXFS (system), D:+ = non-EFI FAT32 partitions.
     * EFI System Partitions are hidden (no drive letter), like Windows.
     * Special case: partition named "BlackBox" mounts as X: -- X: is the
     * reserved well-known letter for the diagnostics volume, never assigned
     * to a sequential data volume even when no BlackBox partition exists. */
    char next_fat32_letter = 'D';
    int blackbox = -1;

    /* Mount the bootloader-selected root slot as C: first; the inactive slot
     * and the metadata partition deliberately get no drive letter. */
    mount_active_ixfs(active_slot);

    /* X: is the one BlackBox partition on the disk the loader booted from.
     * A BlackBox on another disk, or two on the boot disk, is never repaired,
     * marked dirty or mounted: boot-time cleanup would delete its files. */
    {
        int bd = ab_boot_disk_index(), n = 0, k;

        for (k = 0; k < part_count; k++)
            if (partition_is_boot_blackbox(part_at(k), bd)) {
                blackbox = k;
                n++;
            }
        /* Counted by GPT name before the filesystem probe matters, so a
         * duplicate whose probe failed still makes the choice ambiguous;
         * the one chosen must also probe as FAT32, and every disk must have
         * been scanned, or the "boot disk" may be a clone. */
        int scanned = !__atomic_load_n(&g_scan_incomplete, __ATOMIC_ACQUIRE);

        if (n == 1 && !partition_blackbox_usable(n, part_at(blackbox)->fs_type, scanned)) {
            if (!scanned)
                klog(LOG_WARN, "blk", "BlackBox: a disk could not be scanned, X: not mounted");
            n = 0;
        }
        if (n != 1) {
            if (n > 1)
                klog(LOG_WARN, "blk", "BlackBox: %u partitions on the boot disk, X: not mounted", (uint64_t)n);
            blackbox = -1;
        }
    }

    for (i = 0; i < part_count; i++) {
        struct partition_info *pi = part_at(i);
        char name[16];
        const struct blkdev *sub_dev;

        /* A/B root slots NEVER get a data drive letter, regardless of how
         * their first sector probes. A slot-tagged root whose IXFS superblock
         * is corrupt could otherwise probe as FAT32/NTFS and get mounted as
         * D:, letting a recovery/mutation path touch the failed or standby
         * rollback root. The GPT slot tag (ixfs_slot >= 0) is authoritative
         * here, independent of fs_type. Root mounting is mount_active_ixfs's
         * job (C: only). */
        if (pi->ixfs_slot >= 0)
            continue;

        /* The read-only Recovery partition (custom type GUID) NEVER gets a
         * drive letter in normal mode -- the recovery bootloader reads it
         * pre-EBS, and a normal-mode FAT32 mount would expose kernel.bak to
         * mutation/deletion, defeating the never-unbootable guarantee + the
         * GPT read-only attribute. Authoritative by type GUID, not name. */
        if (pi->is_recovery)
            continue;

        /* IXFS roots are handled by mount_active_ixfs above; the inactive
         * slot stays unmounted (it is a root, not a data volume). */
        if (pi->fs_type != PART_FS_FAT32 && pi->fs_type != PART_FS_NTFS)
            continue;

        /* Skip EFI System Partition -- no drive letter (like Windows) */
        if (pi->is_efi)
            continue;

        part_build_subdev_name(pi, name, (int)sizeof(name));

        sub_dev = blkdev_get(name);
        if (!sub_dev)
            continue;

        if (pi->fs_type == PART_FS_FAT32 && i != blackbox && part_streqi(pi->gpt_name, "BlackBox")) {
            klog(LOG_WARN, "blk", "BlackBox: %s is not the boot disk's only BlackBox, left unmounted", name);
            continue;
        }

        if (pi->fs_type == PART_FS_FAT32) {
            struct fat32_volume *fat_vol = fat32_init(sub_dev);
            if (!fat_vol) {
                klog(LOG_WARN, "blk", "FAT32: failed to init %s", name);
                continue;
            }
            /* The boot disk's BlackBox partition mounts as X:\ */
            if (i == blackbox) {
                /* fat32_init ran, and reported, the repair a dirty volume needs.
                 * Mark dirty on mount (cleared on clean shutdown) */
                fat32_mark_dirty(fat_vol);

                if (vfs_mount('X', fat32_get_driver(),
                              fat32_get_root(fat_vol)) != 0)
                    klog(LOG_WARN, "blk",
                         "BlackBox: vfs_mount X: failed -- letter taken; "
                         "diagnostics may target wrong volume");
                else
                    klog(LOG_INFO, "blk",
                         "BlackBox partition mounted as X:\\");
            } else if (next_fat32_letter <= 'Z') {
                vfs_mount(next_fat32_letter,
                          fat32_get_driver(),
                          fat32_get_root(fat_vol));
                next_fat32_letter++;
                /* Skip X if we reach it (reserved for BlackBox) */
                if (next_fat32_letter == 'X')
                    next_fat32_letter = 'Y';
            }
        } else if (pi->fs_type == PART_FS_NTFS) {
            struct ntfs_volume *ntfs_vol = ntfs_init(sub_dev);
            if (!ntfs_vol) {
                klog(LOG_WARN, "blk", "NTFS: failed to init %s", name);
                continue;
            }

            /* Initialize MFT cache (must be before sysfiles, which reads MFT).
             * Non-fatal: mount continues without caching if this fails. */
            ntfs_cache_init(ntfs_vol, 0);

            /* Load $Bitmap cluster allocation data (NTFS spec 12.1).
             * Required before ntfs_load_sysfiles() for free space counting,
             * and before any cluster allocation (write, create, etc.).
             * Non-fatal: mount continues read-only without bitmap. */
            ntfs_bitmap_load(ntfs_vol);

            /* Load MFT record allocator (NTFS spec 12.3).
             * Enables ntfs_alloc_mft_record() / ntfs_free_mft_record().
             * Requires bitmap to be loaded first.
             * Without the bitmap only writes fail. Without the map of where
             * the records are nothing past the first ones can be found, so
             * the volume is not mounted. */
            if (ntfs_mft_alloc_load(ntfs_vol) != NTFS_OK && ntfs_vol->mft_data_run_count == 0) {
                klog(LOG_ERROR, "ntfs", "%s: the MFT's own run list is damaged; not mounted", name);
                ntfs_volume_free(ntfs_vol);
                continue;
            }

            /* Load system metafiles ($Volume label, $Bitmap, $UpCase, $MFTMirr).
             * Non-fatal: individual failures are logged but mount continues. */
            ntfs_load_sysfiles(ntfs_vol);
            if (next_fat32_letter <= 'Z') {
                struct vfs_node *ntfs_root = ntfs_get_root(ntfs_vol);
                if (ntfs_root) {
                    vfs_mount(next_fat32_letter,
                              ntfs_get_driver(), ntfs_root);
                    klog(LOG_INFO, "ntfs",
                         "Mounted NTFS volume on drive %c: (%u sectors)",
                         (uint64_t)next_fat32_letter,
                         ntfs_vol->total_sectors);

                    /* Run self-test if this is the test volume.
                     * KERNEL_TESTS-gated (release-flavor test-surface exclusion): the volume
                     * label is attacker-controlled data, so the release
                     * flavor drops this call site along with the TU. */
#ifdef KERNEL_TESTS
                    ntfs_run_self_test(ntfs_vol, ntfs_root);
#endif

                    next_fat32_letter++;
                    /* Skip X if we reach it (reserved for BlackBox) --
                     * same reservation the FAT32 path honors above. */
                    if (next_fat32_letter == 'X')
                        next_fat32_letter = 'Y';
                }
            }
        }
    }
}
