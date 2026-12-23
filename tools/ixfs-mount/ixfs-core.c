/* ============================================================================
 * ixfs-core.c -- Shared IXFS parser for host tools
 *
 * Ported from kernel: ixfs_core.c, ixfs_inode.c, ixfs_extent.c, ixfs_ops.c
 * No kernel dependencies -- uses <stdint.h>, <stdio.h>, <stdlib.h>, <string.h>.
 * ============================================================================ */

#define _POSIX_C_SOURCE 200809L
#include "ixfs-core.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* --- Disk I/O --- */

/* A block outside the partition is another's, or nothing. */
static int in_partition(const ixfs_disk_ctx_t *disk, uint32_t block)
{
    return block < disk->part_size / IXFS_BLOCK_SIZE;
}

int ixfs_disk_read_block(ixfs_disk_ctx_t *disk, uint32_t block, void *buf)
{
    uint64_t byte_offset = disk->part_offset + (uint64_t)block * IXFS_BLOCK_SIZE;

    if (!in_partition(disk, block))
        return -1;
    if (fseeko(disk->fp, (off_t)byte_offset, SEEK_SET) != 0)
        return -1;

    if (fread(buf, IXFS_BLOCK_SIZE, 1, disk->fp) != 1)
        return -1;

    return 0;
}

int ixfs_disk_write_block(ixfs_disk_ctx_t *disk, uint32_t block, const void *buf)
{
    uint64_t byte_offset = disk->part_offset + (uint64_t)block * IXFS_BLOCK_SIZE;

    if (!in_partition(disk, block))
        return -1;
    if (fseeko(disk->fp, (off_t)byte_offset, SEEK_SET) != 0)
        return -1;

    if (fwrite(buf, IXFS_BLOCK_SIZE, 1, disk->fp) != 1 || fflush(disk->fp) != 0)
        return -1;                          /* a failure is this write's, not a later one's */

    return 0;
}

/* --- Volume operations --- */

/* CRC32C (Castagnoli), as the kernel's ixfs_crc32c. */
static uint32_t crc32c(const void *data, uint32_t len)
{
    const uint8_t *p = data;
    uint32_t crc = 0xFFFFFFFFu;

    while (len--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
    }
    return ~crc;
}

/* Version 3: whether a block read from its place is the one last written there.
 * Every block a file, a folder or an inode may be in has a checksum; 0 stands
 * for none, or for one that lies in a damaged part of the table. The superblock,
 * the table and the journal have none: they are read by the code that proves
 * them, and nothing else is read from there. */
static int block_sound(const ixfs_vol_t *vol, uint32_t block, const void *buf)
{
    const struct ixfs_superblock *sb = &vol->sb;
    uint32_t crc;

    if (!vol->sums || block >= sb->s_total_blocks || block / IXFS_CSUMS_PER_BLOCK >= sb->s_checksum_blocks)
        return 0;
    crc = crc32c(buf, IXFS_BLOCK_SIZE);
    return vol->sums[block] == (crc ? crc : 1u);
}

/* A block as the last transaction leaves it, whatever vouches for it. */
static int read_current(const ixfs_vol_t *vol, uint32_t block, void *buf)
{
    const struct ixfs_journal_desc *d = (const struct ixfs_journal_desc *)vol->txn;

    for (uint32_t i = 0; i < vol->txn_count; i++)
        if (d->jd_target[i].jt_block == block) {
            memcpy(buf, vol->txn + (size_t)(i + 1u) * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE);
            return 0;
        }
    return ixfs_disk_read_block(vol->disk, block, buf);
}

int ixfs_read_block(const ixfs_vol_t *vol, uint32_t block, void *buf)
{
    if (block >= vol->sb.s_total_blocks || read_current(vol, block, buf) != 0)
        return -1;
    return vol->sb.s_version < 3u || block_sound(vol, block, buf) ? 0 : -1;
}

/* Every write goes through here, so a read-only volume takes none, and a block that did not get to
 * the disk, whatever the reason, is the last: what follows it in a change rests on it. Each change
 * asks change_refused before it starts and says at its end whether all of it was written
 * (vol->failed), so no caller of this has to. */
static int vol_write_block(ixfs_vol_t *vol, uint32_t block, const void *buf)
{
    if (vol->read_only || vol->failed || block >= vol->sb.s_total_blocks ||
        ixfs_disk_write_block(vol->disk, block, buf) != 0)
        vol->failed = 1;
    return vol->failed ? -1 : 0;
}

/* Whether the volume takes no changes: asked by each before it touches anything. Without the bitmap
 * nothing could be taken or given back, so one that did not load refuses them all. */
static int change_refused(const ixfs_vol_t *vol)
{
    return vol->read_only || vol->failed || !vol->bitmap;
}

/* Version 2: s_checksum covers the first 112 bytes. */
#define SB_V2_COVERED 112u

/* Version 3: s_checksum covers all 512 bytes, itself taken as 0. */
static int sb_sound(const struct ixfs_superblock *sb)
{
    struct ixfs_superblock s = *sb;

    s.s_checksum = 0;
    return crc32c(&s, sizeof(s)) == sb->s_checksum;
}

/* Load the last recorded transaction, by the kernel's rules (ixfs_disk.h). 0 when there is none or
 * it is loaded, -1 when the journal is damaged: then nothing of it is used. */
static int load_last_transaction(ixfs_vol_t *vol)
{
    struct ixfs_journal_record rec[2];
    const struct ixfs_journal_record *last;
    uint8_t blk[IXFS_BLOCK_SIZE], *mem;
    uint32_t i, start;

    for (i = 0; i < 2u; i++) {
        if (ixfs_disk_read_block(vol->disk, ixfs_journal_area(&vol->sb, i), blk) != 0)
            return -1;
        memcpy(&rec[i], blk, sizeof(rec[i]));
    }
    if (ixfs_journal_last(&vol->sb, rec, crc32c, &last) != 0)
        return -1;
    if (!last)
        return 0;
    mem = malloc((size_t)(last->jr_count + 1u) * IXFS_BLOCK_SIZE);
    if (!mem)
        return -1;
    start = ixfs_journal_area(&vol->sb, last->jr_seq) + 1u;
    for (i = 0; i <= last->jr_count; i++)
        if (ixfs_disk_read_block(vol->disk, start + i, mem + (size_t)i * IXFS_BLOCK_SIZE) != 0)
            break;
    if (i <= last->jr_count || !ixfs_transaction_sound(&vol->sb, last, mem, crc32c)) {
        free(mem);
        return -1;
    }
    vol->txn = mem;
    vol->txn_count = last->jr_count;
    memcpy(&vol->sb, mem + (size_t)last->jr_count * IXFS_BLOCK_SIZE, sizeof(vol->sb));
    return 0;
}

/* Load the checksum table, the last transaction's copy where it has one. -1
 * when part of it is damaged: the blocks that part covers then do not read. 1
 * when every part is whole but one is older than the superblock: which one
 * cannot be told, so what reads may be older than what was last saved. */
static int load_checksums(ixfs_vol_t *vol)
{
    const uint32_t n = vol->sb.s_checksum_blocks;
    uint32_t blk[IXFS_BLOCK_SIZE / sizeof(uint32_t)], *own, bi;
    int rc = 0;

    own = calloc(n, sizeof(uint32_t));
    vol->sums = calloc((size_t)n * IXFS_CSUMS_PER_BLOCK, sizeof(uint32_t));
    if (!own || !vol->sums) {
        free(own);
        return -1;
    }
    for (bi = 0; bi < n; bi++) {
        uint32_t stored;

        if (read_current(vol, vol->sb.s_checksum_start + bi, blk) != 0) {
            rc = -1;
            continue;
        }
        stored = blk[IXFS_CSUMS_PER_BLOCK];
        blk[IXFS_CSUMS_PER_BLOCK] = bi;
        own[bi] = crc32c(blk, sizeof(blk));
        if (own[bi] == stored)
            memcpy(vol->sums + (size_t)bi * IXFS_CSUMS_PER_BLOCK, blk, IXFS_CSUMS_PER_BLOCK * sizeof(uint32_t));
        else
            rc = -1;
    }
    if (rc == 0 && crc32c(own, n * (uint32_t)sizeof(uint32_t)) != vol->sb.s_table_crc)
        rc = 1;
    free(own);
    return rc;
}

ixfs_vol_t *ixfs_open(ixfs_disk_ctx_t *disk)
{
    ixfs_vol_t *vol;
    uint8_t block_buf[IXFS_BLOCK_SIZE];

    if (ixfs_disk_read_block(disk, 0, block_buf) != 0) {
        fprintf(stderr, "ixfs: failed to read superblock\n");
        return NULL;
    }

    vol = calloc(1, sizeof(ixfs_vol_t));
    if (!vol)
        return NULL;

    vol->disk = disk;
    memcpy(&vol->sb, block_buf, sizeof(struct ixfs_superblock));

    if (vol->sb.s_magic != IXFS_MAGIC) {
        fprintf(stderr, "ixfs: bad magic 0x%08X (expected 0x%08X)\n",
                vol->sb.s_magic, IXFS_MAGIC);
        free(vol);
        return NULL;
    }

    if (vol->sb.s_version == 0 || vol->sb.s_version > IXFS_VERSION) {
        fprintf(stderr, "ixfs: unsupported version %u (1 to %u)\n",
                vol->sb.s_version, IXFS_VERSION);
        free(vol);
        return NULL;
    }

    /* A damaged version number must not open a newer volume to this writer. */
    if (vol->sb.s_version != IXFS_VERSION_WRITE || crc32c(&vol->sb, SB_V2_COVERED) != vol->sb.s_checksum)
        vol->read_only = 1;
    if ((vol->sb.s_version > IXFS_VERSION_WRITE && !sb_sound(&vol->sb)) ||
        !ixfs_layout_sound(&vol->sb, disk->part_size / IXFS_BLOCK_SIZE)) {
        fprintf(stderr, "ixfs: the superblock is damaged: nothing says where the files are\n");
        free(vol);
        return NULL;
    }
    if (vol->sb.s_version > IXFS_VERSION_WRITE) {
        const int journal = load_last_transaction(vol), sums = load_checksums(vol);

        if (journal != 0)
            fprintf(stderr, "ixfs: the journal is damaged: reading the disk without its last transaction\n");
        if (journal != 0 && sums != 0) {    /* blocks of two transactions, and nothing tells them apart */
            fprintf(stderr, "ixfs: and so is the checksum table: the volume cannot be read\n");
            ixfs_close(vol);
            return NULL;
        }
        switch (sums) {
        case 0:
            break;
        case 1:
            fprintf(stderr, "ixfs: part of the checksum table is an older copy: files may read as they were before "
                            "the last save\n");
            break;
        default:
            fprintf(stderr, "ixfs: the checksum table is damaged: what it covers cannot be read\n");
        }
    }
    return vol;
}

void ixfs_close(ixfs_vol_t *vol)
{
    if (!vol) return;
    if (vol->dirty)
        ixfs_flush(vol);
    free(vol->bitmap);
    free(vol->txn);
    free(vol->sums);
    free(vol);
}

/* --- Inode operations --- */

static int inode_exists(const ixfs_vol_t *vol, uint32_t ino)
{
    return ino >= IXFS_ROOT_INODE && ino < vol->sb.s_total_inodes &&
           ino / IXFS_INODES_PER_BLOCK < vol->sb.s_inode_blocks;
}

/* The entries directory DIR says it has, in *SLOTS no more than its extents, and the volume, have
 * room for: 0, or -1 when it says more than that, and part of it cannot be seen. */
static int dir_slots(const ixfs_vol_t *vol, const struct ixfs_inode *dir, uint32_t *slots)
{
    const uint64_t n = dir->i_size / sizeof(struct ixfs_dir_entry);
    uint64_t room = 0;

    for (uint32_t i = 0; i < ixfs_extents_of(dir); i++)
        room += dir->i_extents[i].e_count;
    if (room > vol->sb.s_total_blocks)
        room = vol->sb.s_total_blocks;
    room *= IXFS_DIRENTS_PER_BLOCK;
    if (room > 0xFFFFFFF0u)
        room = 0xFFFFFFF0u;             /* whole blocks, and the slot after the last still counts */
    *slots = (uint32_t)(n < room ? n : room);
    return n <= room ? 0 : -1;
}

/* The last slot of the directory block slot I is in: the next one is in another. */
static uint32_t last_of_block(uint32_t i)
{
    return i | (uint32_t)(IXFS_DIRENTS_PER_BLOCK - 1u);
}

/* An entry's name ends within its field. */
static int name_ends(const struct ixfs_dir_entry *de)
{
    return memchr(de->d_name, 0, IXFS_MAX_NAME) != NULL;
}

int ixfs_read_inode(ixfs_vol_t *vol, uint32_t ino, struct ixfs_inode *inode)
{
    uint32_t inodes_per_block = IXFS_BLOCK_SIZE / sizeof(struct ixfs_inode);
    uint32_t block = vol->sb.s_inode_start + (ino / inodes_per_block);
    uint32_t offset = (ino % inodes_per_block) * sizeof(struct ixfs_inode);
    uint8_t block_buf[IXFS_BLOCK_SIZE];

    if (!inode_exists(vol, ino) || ixfs_read_block(vol, block, block_buf) != 0)
        return -1;

    memcpy(inode, block_buf + offset, sizeof(struct ixfs_inode));
    return 0;
}

uint32_t ixfs_extent_lookup(const struct ixfs_inode *inode, uint64_t file_block)
{
    return ixfs_extent_block(inode, file_block);
}

/* --- Directory operations --- */

int ixfs_readdir(ixfs_vol_t *vol, const struct ixfs_inode *dir_inode,
                 ixfs_readdir_cb callback, void *ctx)
{
    uint32_t total_entries;
    uint8_t block_buf[IXFS_BLOCK_SIZE];
    int rc = dir_slots(vol, dir_inode, &total_entries);

    for (uint32_t i = 0; i < total_entries; i++) {
        uint32_t blk_idx = i / IXFS_DIRENTS_PER_BLOCK;
        uint32_t blk_off = i % IXFS_DIRENTS_PER_BLOCK * (uint32_t)sizeof(struct ixfs_dir_entry);
        uint32_t disk_block;
        const struct ixfs_dir_entry *de;

        disk_block = ixfs_extent_lookup(dir_inode, blk_idx);
        if (disk_block == 0 || ixfs_read_block(vol, disk_block, block_buf) != 0) {
            rc = -1;
            i = last_of_block(i);
            continue;
        }

        de = (const struct ixfs_dir_entry *)(block_buf + blk_off);

        /* Skip free/deleted entries */
        if (de->d_inode == 0)
            continue;
        if (!name_ends(de)) {
            rc = -1;
            continue;
        }

        /* Skip . and .. */
        if (de->d_name[0] == '.' &&
            (de->d_name[1] == '\0' ||
             (de->d_name[1] == '.' && de->d_name[2] == '\0')))
            continue;

        /* Read the inode for this entry */
        struct ixfs_inode entry_inode;
        if (ixfs_read_inode(vol, de->d_inode, &entry_inode) != 0) {
            rc = -1;
            continue;
        }

        if (callback(de, &entry_inode, ctx) != 0)
            return 0;  /* caller requested stop */
    }

    return rc;
}

uint32_t ixfs_lookup(ixfs_vol_t *vol, const struct ixfs_inode *dir_inode,
                     const char *name)
{
    uint32_t total_entries;
    const int cut = dir_slots(vol, dir_inode, &total_entries);
    uint8_t block_buf[IXFS_BLOCK_SIZE];

    for (uint32_t i = 0; i < total_entries; i++) {
        uint32_t blk_idx = i / IXFS_DIRENTS_PER_BLOCK;
        uint32_t blk_off = i % IXFS_DIRENTS_PER_BLOCK * (uint32_t)sizeof(struct ixfs_dir_entry);
        uint32_t disk_block;
        const struct ixfs_dir_entry *de;

        disk_block = ixfs_extent_lookup(dir_inode, blk_idx);
        if (disk_block == 0 || ixfs_read_block(vol, disk_block, block_buf) != 0)
            return IXFS_LOOKUP_ERROR;

        de = (const struct ixfs_dir_entry *)(block_buf + blk_off);

        if (de->d_inode != 0 && !name_ends(de))
            return IXFS_LOOKUP_ERROR;
        if (de->d_inode != 0 && strcmp(de->d_name, name) == 0)
            return de->d_inode;
    }

    return cut ? IXFS_LOOKUP_ERROR : 0;     /* not found, or not where it can be seen */
}

/* --- File data --- */

int64_t ixfs_read_data(ixfs_vol_t *vol, const struct ixfs_inode *inode,
                       uint64_t offset, void *buf, uint64_t len)
{
    uint8_t *dst = (uint8_t *)buf;
    uint64_t remaining;
    uint64_t total_read = 0;

    /* Clamp to file size */
    if (offset >= inode->i_size)
        return 0;
    remaining = inode->i_size - offset;
    if (len > remaining)
        len = remaining;

    /* Handle inline files (data stored directly in extent area) */
    if (inode->i_extent_flags & IXFS_INLINE) {
        if (offset >= IXFS_INLINE_MAX)
            return 0;
        if (len > IXFS_INLINE_MAX - offset)
            len = IXFS_INLINE_MAX - offset;
        memcpy(dst, (const uint8_t *)inode->i_extents + offset, len);
        return (int64_t)len;
    }

    /* Read block by block */
    while (len > 0) {
        uint64_t file_block = offset / IXFS_BLOCK_SIZE;
        uint32_t blk_off = (uint32_t)(offset % IXFS_BLOCK_SIZE);
        uint32_t chunk = IXFS_BLOCK_SIZE - blk_off;
        uint32_t disk_block;
        uint8_t block_buf[IXFS_BLOCK_SIZE];

        if (chunk > len)
            chunk = (uint32_t)len;

        disk_block = ixfs_extent_lookup(inode, file_block);
        if (disk_block == 0) {
            /* Hole -- zero fill */
            memset(dst, 0, chunk);
        } else {
            if (ixfs_read_block(vol, disk_block, block_buf) != 0)
                return (total_read > 0) ? (int64_t)total_read : -1;
            memcpy(dst, block_buf + blk_off, chunk);
        }

        dst += chunk;
        offset += chunk;
        len -= chunk;
        total_read += chunk;
    }

    return (int64_t)total_read;
}

/* ========================================================================
 * Write support -- bitmap, block alloc, inode write, dir ops, flush
 * ======================================================================== */

/* --- Bitmap --- */

static void bmap_set(uint8_t *bmap, uint32_t bit)   { bmap[bit/8] |= (uint8_t)(1 << (bit%8)); }
static void bmap_clear(uint8_t *bmap, uint32_t bit)  { bmap[bit/8] &= (uint8_t)~(1 << (bit%8)); }
static int  bmap_test(const uint8_t *bmap, uint32_t bit) { return (bmap[bit/8] >> (bit%8)) & 1; }

int ixfs_load_bitmap(ixfs_vol_t *vol)
{
    if (vol->read_only) return -1;
    if (vol->bitmap) return 0;  /* already loaded */

    vol->bitmap_bytes = (uint32_t)((vol->sb.s_total_blocks + 7) / 8);
    vol->bitmap = calloc(1, vol->bitmap_bytes);
    if (!vol->bitmap) return -1;

    for (uint32_t i = 0; i < vol->sb.s_bitmap_blocks; i++) {
        uint8_t blk[IXFS_BLOCK_SIZE];
        if (ixfs_read_block(vol, vol->sb.s_bitmap_start + i, blk) != 0) {
            free(vol->bitmap); vol->bitmap = NULL;
            return -1;
        }
        uint32_t off = i * IXFS_BLOCK_SIZE;
        uint32_t chunk = vol->bitmap_bytes - off;
        if (chunk > IXFS_BLOCK_SIZE) chunk = IXFS_BLOCK_SIZE;
        memcpy(vol->bitmap + off, blk, chunk);
    }
    return 0;
}

/* --- Block allocation --- */

uint32_t ixfs_alloc_block(ixfs_vol_t *vol)
{
    if (!vol->bitmap || vol->sb.s_free_blocks == 0) return 0;

    uint32_t start = vol->sb.s_data_start;
    uint32_t total = (uint32_t)vol->sb.s_total_blocks;

    for (uint32_t b = start; b < total; b++) {
        if (!bmap_test(vol->bitmap, b)) {
            bmap_set(vol->bitmap, b);
            vol->sb.s_free_blocks--;
            vol->dirty = 1;
            return b;
        }
    }
    return 0;
}

void ixfs_free_block(ixfs_vol_t *vol, uint32_t block)
{
    if (!vol->bitmap) return;
    if (block < vol->sb.s_data_start || block >= vol->sb.s_total_blocks) return;
    if (!bmap_test(vol->bitmap, block)) return;

    bmap_clear(vol->bitmap, block);
    vol->sb.s_free_blocks++;
    vol->dirty = 1;
}

/* --- Inode write --- */

int ixfs_write_inode(ixfs_vol_t *vol, uint32_t ino, const struct ixfs_inode *inode)
{
    uint32_t inodes_per_block = IXFS_BLOCK_SIZE / sizeof(struct ixfs_inode);
    uint32_t block = vol->sb.s_inode_start + (ino / inodes_per_block);
    uint32_t offset = (ino % inodes_per_block) * sizeof(struct ixfs_inode);
    uint8_t block_buf[IXFS_BLOCK_SIZE];

    if (change_refused(vol))
        return -1;
    if (!inode_exists(vol, ino) || ixfs_read_block(vol, block, block_buf) != 0) {
        vol->failed = 1;            /* as a write that failed: the change lacks this block */
        return -1;
    }

    memcpy(block_buf + offset, inode, sizeof(struct ixfs_inode));

    if (vol_write_block(vol, block, block_buf) != 0)
        return -1;

    vol->dirty = 1;
    return 0;
}

/* --- Extent allocation --- */

uint32_t ixfs_extent_alloc(ixfs_vol_t *vol, struct ixfs_inode *inode)
{
    uint32_t new_blk = ixfs_alloc_block(vol);
    if (new_blk == 0) return 0;

    uint32_t ec = ixfs_extents_of(inode);

    /* Try to merge with last extent, unless it is a hole */
    if (ec > 0 && inode->i_extents[ec-1].e_count > 0 && inode->i_extents[ec-1].e_start != 0) {
        uint64_t last_end = inode->i_extents[ec-1].e_start + inode->i_extents[ec-1].e_count;
        if (new_blk == last_end) {
            inode->i_extents[ec-1].e_count++;
            inode->i_blocks++;
            return new_blk;
        }
    }

    /* New extent */
    if (ec < IXFS_INLINE_EXTENTS) {
        inode->i_extents[ec].e_start = (uint64_t)new_blk;
        inode->i_extents[ec].e_count = 1;
        inode->i_extent_count = ec + 1;
        inode->i_blocks++;
        return new_blk;
    }

    /* Out of inline extents */
    ixfs_free_block(vol, new_blk);
    return 0;
}

/* --- Write data --- */

int64_t ixfs_write_data(ixfs_vol_t *vol, uint32_t ino, struct ixfs_inode *inode,
                        uint64_t offset, const void *buf, uint64_t len)
{
    const uint8_t *src = (const uint8_t *)buf;
    uint64_t total_written = 0;

    /* A file kept in its inode has its bytes where the extents would be. */
    if (change_refused(vol) || (inode->i_extent_flags & IXFS_INLINE))
        return -1;
    /* What ends the loop early leaves a shorter write: the inode is written all the same, for what
     * did get there and for the blocks it has now. */
    while (len > 0) {
        uint64_t file_block = offset / IXFS_BLOCK_SIZE;
        uint32_t blk_off = (uint32_t)(offset % IXFS_BLOCK_SIZE);
        uint32_t chunk = IXFS_BLOCK_SIZE - blk_off;
        uint32_t disk_block;
        uint8_t block_buf[IXFS_BLOCK_SIZE];

        if (chunk > len) chunk = (uint32_t)len;

        /* Find or allocate the disk block for this file block */
        disk_block = ixfs_extent_lookup(inode, file_block);
        if (disk_block == 0) {
            /* Need to allocate blocks up to this file_block */
            uint64_t existing_blocks = 0;
            for (uint32_t i = 0; i < ixfs_extents_of(inode); i++)
                existing_blocks += inode->i_extents[i].e_count;

            while (existing_blocks <= file_block) {
                uint32_t nb = ixfs_extent_alloc(vol, inode);
                if (nb == 0) break;
                /* Zero the new block */
                memset(block_buf, 0, IXFS_BLOCK_SIZE);
                if (vol_write_block(vol, nb, block_buf) != 0) break;
                existing_blocks++;
            }
            disk_block = ixfs_extent_lookup(inode, file_block);
            if (disk_block == 0 || vol->failed) break;
        }

        /* Read-modify-write for partial blocks */
        if (chunk < IXFS_BLOCK_SIZE) {
            if (ixfs_read_block(vol, disk_block, block_buf) != 0) break;
        }

        memcpy(block_buf + blk_off, src, chunk);

        if (vol_write_block(vol, disk_block, block_buf) != 0) break;

        src += chunk;
        offset += chunk;
        len -= chunk;
        total_written += chunk;
    }

    if (vol->failed)
        return -1;
    /* Update file size if we wrote past the end */
    if (total_written > 0 && offset > inode->i_size)
        inode->i_size = offset;
    if (total_written > 0)
        inode->i_mtime = (uint32_t)time(NULL);
    ixfs_write_inode(vol, ino, inode);
    vol->dirty = 1;
    return vol->failed || (len > 0 && total_written == 0) ? -1 : (int64_t)total_written;
}

/* --- Directory operations (write) --- */

/* Find a free inode. Returns its number or 0; writing it is what takes it. */
static uint32_t find_free_inode(ixfs_vol_t *vol)
{
    for (uint32_t ino = 2; ino < vol->sb.s_total_inodes; ino++) {
        struct ixfs_inode tmp;
        if (ixfs_read_inode(vol, ino, &tmp) != 0) continue;
        if (tmp.i_mode == 0 && tmp.i_links == 0)
            return ino;
    }
    return 0;
}

uint32_t ixfs_create(ixfs_vol_t *vol, uint32_t parent_ino,
                     struct ixfs_inode *parent_inode,
                     const char *name, uint16_t type)
{
    const struct ixfs_inode parent_was = *parent_inode;
    struct ixfs_inode new_inode;
    struct ixfs_dir_entry *de;
    uint8_t slot_blk[IXFS_BLOCK_SIZE], dir_data[IXFS_BLOCK_SIZE];
    uint32_t total_entries, slot, blk_idx, disk_block = 0, dir_blk = 0, new_ino;

    /* Check if name already exists */
    if (change_refused(vol) || ixfs_lookup(vol, parent_inode, name) != 0 ||
        dir_slots(vol, parent_inode, &total_entries) != 0)
        return 0;

    /* All that can be refused comes first: the slot, the inode and the blocks. Nothing is on the
     * disk until each is had. */
    for (slot = 0; slot < total_entries; slot++) {      /* a deleted entry, else one more */
        if (slot % IXFS_DIRENTS_PER_BLOCK == 0) {
            disk_block = ixfs_extent_lookup(parent_inode, slot / IXFS_DIRENTS_PER_BLOCK);
            if (disk_block == 0 || ixfs_read_block(vol, disk_block, slot_blk) != 0)
                return 0;
        }
        de = (struct ixfs_dir_entry *)slot_blk + slot % IXFS_DIRENTS_PER_BLOCK;
        if (de->d_inode == 0)
            break;
    }
    blk_idx = slot / IXFS_DIRENTS_PER_BLOCK;
    if (slot == total_entries) {
        disk_block = ixfs_extent_lookup(parent_inode, blk_idx);
        if (disk_block != 0 && ixfs_read_block(vol, disk_block, slot_blk) != 0)
            return 0;
    }
    new_ino = find_free_inode(vol);
    if (new_ino == 0)
        return 0;
    if (type == IXFS_S_DIR && (dir_blk = ixfs_alloc_block(vol)) == 0)
        return 0;
    if (disk_block == 0) {                              /* the parent grows by a block */
        const uint32_t grown = ixfs_extent_alloc(vol, parent_inode);

        disk_block = ixfs_extent_lookup(parent_inode, blk_idx);
        if (grown == 0 || disk_block != grown) {
            *parent_inode = parent_was;
            ixfs_free_block(vol, grown);
            ixfs_free_block(vol, dir_blk);
            return 0;
        }
        memset(slot_blk, 0, sizeof(slot_blk));
    }

    /* From here a failure is one of the disk's: it is the last write (vol->failed). The name comes
     * after what it names. */
    memset(&new_inode, 0, sizeof(new_inode));
    new_inode.i_mode = type | 0x01ED; /* rwxrwxr-x */
    new_inode.i_links = 1;
    new_inode.i_ctime = new_inode.i_mtime = new_inode.i_atime = (uint32_t)time(NULL);
    if (type == IXFS_S_DIR) {
        /* The . and .. entries */
        memset(dir_data, 0, sizeof(dir_data));
        de = (struct ixfs_dir_entry *)dir_data;
        de[0].d_inode = new_ino;
        strncpy(de[0].d_name, ".", IXFS_MAX_NAME - 1);
        de[1].d_inode = parent_ino;
        strncpy(de[1].d_name, "..", IXFS_MAX_NAME - 1);
        vol_write_block(vol, dir_blk, dir_data);

        new_inode.i_extents[0].e_start = dir_blk;
        new_inode.i_extents[0].e_count = 1;
        new_inode.i_extent_count = 1;
        new_inode.i_blocks = 1;
        new_inode.i_size = 2 * sizeof(struct ixfs_dir_entry);
    }
    ixfs_write_inode(vol, new_ino, &new_inode);
    vol->sb.s_free_inodes--;

    de = (struct ixfs_dir_entry *)slot_blk + slot % IXFS_DIRENTS_PER_BLOCK;
    de->d_inode = new_ino;
    memset(de->d_name, 0, IXFS_MAX_NAME);
    strncpy(de->d_name, name, IXFS_MAX_NAME - 1);
    vol_write_block(vol, disk_block, slot_blk);

    /* Update parent inode size if we appended */
    if (slot >= total_entries)
        parent_inode->i_size = ((uint64_t)slot + 1u) * sizeof(struct ixfs_dir_entry);
    parent_inode->i_mtime = (uint32_t)time(NULL);
    ixfs_write_inode(vol, parent_ino, parent_inode);

    vol->dirty = 1;
    return vol->failed ? 0 : new_ino;
}

int ixfs_delete(ixfs_vol_t *vol, uint32_t parent_ino,
                struct ixfs_inode *parent_inode, const char *name)
{
    uint32_t total_entries;

    if (change_refused(vol))
        return -1;
    (void)dir_slots(vol, parent_inode, &total_entries);
    for (uint32_t i = 0; i < total_entries; i++) {
        uint32_t blk_idx = i / IXFS_DIRENTS_PER_BLOCK;
        uint32_t blk_off = i % IXFS_DIRENTS_PER_BLOCK * (uint32_t)sizeof(struct ixfs_dir_entry);
        uint32_t disk_block = ixfs_extent_lookup(parent_inode, blk_idx);
        if (disk_block == 0) break;

        uint8_t blk[IXFS_BLOCK_SIZE];
        if (ixfs_read_block(vol, disk_block, blk) != 0) break;

        struct ixfs_dir_entry *de = (struct ixfs_dir_entry *)(blk + blk_off);
        if (de->d_inode != 0 && name_ends(de) && strcmp(de->d_name, name) == 0) {
            uint32_t victim_ino = de->d_inode;

            /* Read victim inode */
            struct ixfs_inode victim;
            if (ixfs_read_inode(vol, victim_ino, &victim) != 0)
                return -1;

            /* Don't delete non-empty directories */
            if (victim.i_mode & IXFS_S_DIR) {
                uint32_t dir_entries;
                uint32_t real_count = 0;

                /* What cannot be seen may be a file. */
                if (dir_slots(vol, &victim, &dir_entries) != 0) return -1;
                for (uint32_t j = 0; j < dir_entries; j++) {
                    uint32_t jbi = j / IXFS_DIRENTS_PER_BLOCK;
                    uint32_t jbo = j % IXFS_DIRENTS_PER_BLOCK * (uint32_t)sizeof(struct ixfs_dir_entry);
                    uint32_t jdb = ixfs_extent_lookup(&victim, jbi);
                    if (jdb == 0) return -1;
                    uint8_t jblk[IXFS_BLOCK_SIZE];
                    if (ixfs_read_block(vol, jdb, jblk) != 0) return -1;
                    struct ixfs_dir_entry *jde = (struct ixfs_dir_entry *)(jblk + jbo);
                    if (jde->d_inode != 0 &&
                        !(jde->d_name[0] == '.' && (jde->d_name[1] == '\0' ||
                          (jde->d_name[1] == '.' && jde->d_name[2] == '\0'))))
                        real_count++;
                }
                if (real_count > 0) return -1; /* not empty */
            }

            /* Free all data blocks */
            for (uint32_t e = 0; e < ixfs_extents_of(&victim); e++) {
                const uint64_t from = victim.i_extents[e].e_start;

                for (uint64_t b = 0; from != 0 && from < vol->sb.s_total_blocks && b < victim.i_extents[e].e_count &&
                                     from + b < vol->sb.s_total_blocks; b++)
                    ixfs_free_block(vol, (uint32_t)(from + b));
            }

            /* The name goes first. A failure then leaves an inode without a name, and never a name
             * whose inode is free for the next file. */
            de->d_inode = 0;
            memset(de->d_name, 0, IXFS_MAX_NAME);
            vol_write_block(vol, disk_block, blk);

            /* Zero the inode */
            memset(&victim, 0, sizeof(victim));
            ixfs_write_inode(vol, victim_ino, &victim);
            vol->sb.s_free_inodes++;

            parent_inode->i_mtime = (uint32_t)time(NULL);
            ixfs_write_inode(vol, parent_ino, parent_inode);
            vol->dirty = 1;
            return vol->failed ? -1 : 0;
        }
    }
    return -1; /* not found */
}

int ixfs_rename(ixfs_vol_t *vol, uint32_t parent_ino,
                struct ixfs_inode *parent_inode,
                const char *old_name, const char *new_name)
{
    uint32_t total_entries;

    if (change_refused(vol))
        return -1;
    (void)dir_slots(vol, parent_inode, &total_entries);
    /* Check new name doesn't already exist */
    if (ixfs_lookup(vol, parent_inode, new_name) != 0)
        return -1;

    for (uint32_t i = 0; i < total_entries; i++) {
        uint32_t blk_idx = i / IXFS_DIRENTS_PER_BLOCK;
        uint32_t blk_off = i % IXFS_DIRENTS_PER_BLOCK * (uint32_t)sizeof(struct ixfs_dir_entry);
        uint32_t disk_block = ixfs_extent_lookup(parent_inode, blk_idx);
        if (disk_block == 0) break;

        uint8_t blk[IXFS_BLOCK_SIZE];
        if (ixfs_read_block(vol, disk_block, blk) != 0) break;

        struct ixfs_dir_entry *de = (struct ixfs_dir_entry *)(blk + blk_off);
        if (de->d_inode != 0 && name_ends(de) && strcmp(de->d_name, old_name) == 0) {
            memset(de->d_name, 0, IXFS_MAX_NAME);
            strncpy(de->d_name, new_name, IXFS_MAX_NAME - 1);
            vol_write_block(vol, disk_block, blk);
            parent_inode->i_mtime = (uint32_t)time(NULL);
            ixfs_write_inode(vol, parent_ino, parent_inode);
            vol->dirty = 1;
            return vol->failed ? -1 : 0;
        }
    }
    return -1;
}

/* --- Flush --- */

int ixfs_flush(ixfs_vol_t *vol)
{
    if (vol->failed) return -1;
    if (!vol->dirty) return 0;

    /* Flush bitmap */
    if (vol->bitmap) {
        for (uint32_t i = 0; i < vol->sb.s_bitmap_blocks; i++) {
            uint8_t blk[IXFS_BLOCK_SIZE];
            uint32_t off = i * IXFS_BLOCK_SIZE;
            uint32_t chunk = vol->bitmap_bytes - off;
            if (chunk > IXFS_BLOCK_SIZE) chunk = IXFS_BLOCK_SIZE;
            memset(blk, 0, IXFS_BLOCK_SIZE);
            memcpy(blk, vol->bitmap + off, chunk);
            if (vol_write_block(vol, vol->sb.s_bitmap_start + i, blk) != 0)
                return -1;
        }
    }

    /* Flush superblock */
    {
        uint8_t blk[IXFS_BLOCK_SIZE];
        memset(blk, 0, IXFS_BLOCK_SIZE);
        vol->sb.s_checksum = crc32c(&vol->sb, SB_V2_COVERED);
        memcpy(blk, &vol->sb, sizeof(struct ixfs_superblock));
        if (vol_write_block(vol, 0, blk) != 0)
            return -1;
    }

    /* Flush file handle */
    if (fflush(vol->disk->fp) != 0) {
        vol->failed = 1;
        return -1;
    }
    vol->dirty = 0;
    return 0;
}
