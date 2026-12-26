/* ============================================================================
 * mkfs-ixfs.c -- Host-side IXFS v3 image formatter
 *
 * Standalone tool (runs on Linux/macOS) to create IXFS disk images.
 *
 * Usage:
 *   mkfs-ixfs -o output.img -s 32M [-l "Label"] [--populate dir/]
 *
 * Layout (same as kernel ixfs_layout):
 *   Block 0:              Superblock
 *   Blocks 1..B:          Block bitmap
 *   Blocks B+1..B+C:      Checksum table (CRC32C per block; each table block ends with its own)
 *   Blocks B+C+1..B+C+I:  Inode table
 *   Blocks ..+J:          Journal, two areas; empty (all zero) on a new volume
 *   Blocks ..+2:          Refcount table
 *   Blocks ..+1:          Snapshot table
 *   Blocks data_start..:  Data blocks
 * ============================================================================ */

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <time.h>

/* ---- IXFS constants (must match kernel ixfs.h) ---- */

#define IXFS_MAGIC           0x49584653
#define IXFS_VERSION         3
#define IXFS_BLOCK_SIZE      4096
#define IXFS_DEFAULT_INODES  256
#define IXFS_MAX_NAME        252
#define IXFS_ROOT_INODE      1
#define IXFS_INLINE_EXTENTS  4
#define IXFS_INLINE_MAX      48
#define IXFS_INLINE_FLAG     0x02
#define IXFS_BLOCKS_PER_GROUP   (IXFS_BLOCK_SIZE * 8)
#define IXFS_CSUMS_PER_BLOCK    1023u
#define IXFS_MAX_BYTES          (256ull * IXFS_BLOCKS_PER_GROUP * IXFS_BLOCK_SIZE)   /* IXFS_MAX_BLOCK_GROUPS */
#define IXFS_JOURNAL_MORE       64u
#define IXFS_JOURNAL_MORE_SMALL 16u
#define IXFS_JOURNAL_SMALL      8192u
#define IXFS_REFCOUNT_BLOCKS 2
#define IXFS_SNAPSHOT_BLOCKS 1
#define IXFS_S_FILE          0x8000
#define IXFS_S_DIR           0x4000
#define IXFS_PERM_FILE       0x01B4
#define IXFS_PERM_DIR        0x01ED

/* ---- On-disk structures (packed, must match kernel) ---- */

#pragma pack(push, 1)

struct ixfs_extent {
    uint64_t e_start;
    uint32_t e_count;
};

struct ixfs_superblock {
    uint32_t s_magic;
    uint32_t s_version;
    uint32_t s_block_size;
    uint64_t s_total_blocks;
    uint64_t s_free_blocks;
    uint32_t s_total_inodes;
    uint32_t s_free_inodes;
    uint32_t s_bitmap_start;
    uint32_t s_bitmap_blocks;
    uint32_t s_inode_start;
    uint32_t s_inode_blocks;
    uint32_t s_data_start;
    uint32_t s_root_inode;
    uint8_t  s_volume_name[32];
    uint32_t s_journal_start;
    uint32_t s_journal_blocks;
    uint32_t s_journal_seq;
    uint32_t s_refcount_start;
    uint32_t s_refcount_blocks;
    uint32_t s_snapshot_start;
    uint32_t s_snapshot_count;
    uint32_t s_checksum_start;
    uint32_t s_checksum_blocks;
    uint32_t s_checksum;
    uint32_t s_serial;             /* volume serial number, 0 for none */
    uint64_t s_create_time;        /* format time, Unix seconds, 0 for none */
    uint32_t s_table_crc;          /* CRC32C of the checksum table blocks' own CRCs */
    uint8_t  s_reserved[364];      /* pad to 512 bytes */
};

/* Mirror asserts -- must match kernel include/kernel/fs/ixfs.h exactly */
_Static_assert(__builtin_offsetof(struct ixfs_superblock, s_serial) == 132, "s_serial at 132, as the kernel");
_Static_assert(__builtin_offsetof(struct ixfs_superblock, s_create_time) == 136, "s_create_time at 136, as the kernel");
_Static_assert(__builtin_offsetof(struct ixfs_superblock, s_table_crc) == 144, "s_table_crc at 144, as the kernel");
_Static_assert(sizeof(struct ixfs_superblock) == 512,
    "IXFS superblock must be exactly 512 bytes (matches kernel)");
_Static_assert(IXFS_MAGIC == 0x49584653,
    "IXFS magic must be 0x49584653 ('IXFS')");

struct ixfs_inode {
    uint16_t i_mode;
    uint16_t i_links;
    uint16_t i_uid;
    uint16_t i_gid;
    uint64_t i_size;
    uint32_t i_blocks;
    uint32_t i_ctime;
    uint32_t i_mtime;
    uint32_t i_atime;
    struct ixfs_extent i_extents[IXFS_INLINE_EXTENTS];
    uint8_t  i_extent_count;
    uint8_t  i_extent_flags;
    uint16_t i_extent_pad;
    uint64_t i_extent_block;
    uint8_t  i_reserved[36];       /* pad to 128 bytes (matches kernel) */
};

_Static_assert(sizeof(struct ixfs_inode) == 128,
    "IXFS inode must be 128 bytes (matches kernel)");

struct ixfs_dir_entry {
    uint32_t d_inode;
    char     d_name[IXFS_MAX_NAME];
};

#pragma pack(pop)

#define INODES_PER_BLOCK  (IXFS_BLOCK_SIZE / sizeof(struct ixfs_inode))
#define DIRENTS_PER_BLOCK (IXFS_BLOCK_SIZE / sizeof(struct ixfs_dir_entry))

/* ---- Image state ---- */

static uint8_t *g_disk;           /* allocated disk image */
static uint64_t g_disk_size;
static struct ixfs_superblock g_sb;
static uint32_t g_next_inode = 2; /* 0=reserved, 1=root */

/* ---- CRC32C (Castagnoli) ---- */

static uint32_t crc32c(const void *data, size_t len)
{
    static uint32_t table[256];
    static int table_init = 0;
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFF;
    size_t i;
    int j;

    if (!table_init) {
        for (i = 0; i < 256; i++) {
            uint32_t c = (uint32_t)i;
            for (j = 0; j < 8; j++) {
                if (c & 1) c = (c >> 1) ^ 0x82F63B78;
                else       c >>= 1;
            }
            table[i] = c;
        }
        table_init = 1;
    }

    for (i = 0; i < len; i++)
        crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);

    return crc ^ 0xFFFFFFFF;
}

/* Blocks of the journal: two areas, each a commit record, a descriptor, and
 * room for the bitmap, the superblock and the blocks a transaction changes. */
static uint32_t journal_size(uint32_t total)
{
    uint32_t cap = (total + IXFS_BLOCKS_PER_GROUP - 1) / IXFS_BLOCKS_PER_GROUP + 1u +
                   (total < IXFS_JOURNAL_SMALL ? IXFS_JOURNAL_MORE_SMALL : IXFS_JOURNAL_MORE);

    return 2u * (cap + 2u);
}

/* ---- Block helpers ---- */

static uint8_t *block_ptr(uint32_t block)
{
    return g_disk + (uint64_t)block * IXFS_BLOCK_SIZE;
}

static void bitmap_set(uint32_t block)
{
    uint8_t *bitmap = block_ptr(g_sb.s_bitmap_start);
    bitmap[block / 8] |= (uint8_t)(1 << (block % 8));
}

static int bitmap_test(uint32_t block)
{
    uint8_t *bitmap = block_ptr(g_sb.s_bitmap_start);
    return (bitmap[block / 8] >> (block % 8)) & 1;
}

static uint32_t alloc_block(void)
{
    static uint32_t next;       /* no block is ever freed: none below it is free */
    uint32_t i;
    for (i = next > g_sb.s_data_start ? next : g_sb.s_data_start; i < (uint32_t)g_sb.s_total_blocks; i++) {
        if (!bitmap_test(i)) {
            bitmap_set(i);
            next = i + 1;
            g_sb.s_free_blocks--;
            return i;
        }
    }
    fprintf(stderr, "mkfs-ixfs: out of blocks\n");
    exit(1);
}

static uint32_t alloc_inode(void)
{
    uint32_t ino = g_next_inode++;
    if (ino >= g_sb.s_total_inodes) {
        fprintf(stderr, "mkfs-ixfs: out of inodes\n");
        exit(1);
    }
    g_sb.s_free_inodes--;
    return ino;
}

/* ---- Inode access ---- */

static struct ixfs_inode *inode_ptr(uint32_t ino)
{
    uint32_t block = g_sb.s_inode_start + (uint32_t)(ino / INODES_PER_BLOCK);
    uint32_t offset = (uint32_t)((ino % INODES_PER_BLOCK) *
                      sizeof(struct ixfs_inode));
    return (struct ixfs_inode *)(block_ptr(block) + offset);
}

/* Store the CRC32C of every used block but the superblock, the journal and
 * the table itself; close each table block with its own, over the block with
 * its number in that slot; and give the superblock the CRC over those. */
static int write_checksums(void)
{
    uint32_t *own = (uint32_t *)calloc(g_sb.s_checksum_blocks, sizeof(uint32_t));
    uint32_t i;

    if (!own)
        return -1;
    for (i = 1; i < (uint32_t)g_sb.s_total_blocks; i++) {
        uint32_t *table = (uint32_t *)block_ptr(g_sb.s_checksum_start + i / IXFS_CSUMS_PER_BLOCK);
        uint32_t crc;

        if (!bitmap_test(i) || (i >= g_sb.s_checksum_start && i < g_sb.s_checksum_start + g_sb.s_checksum_blocks) ||
            (i >= g_sb.s_journal_start && i < g_sb.s_journal_start + g_sb.s_journal_blocks))
            continue;
        crc = crc32c(block_ptr(i), IXFS_BLOCK_SIZE);
        table[i % IXFS_CSUMS_PER_BLOCK] = crc ? crc : 1u;   /* 0 means none was stored */
    }
    for (i = 0; i < g_sb.s_checksum_blocks; i++) {
        uint32_t *table = (uint32_t *)block_ptr(g_sb.s_checksum_start + i);

        table[IXFS_CSUMS_PER_BLOCK] = i;
        own[i] = crc32c(table, IXFS_BLOCK_SIZE);
        table[IXFS_CSUMS_PER_BLOCK] = own[i];
    }
    g_sb.s_table_crc = crc32c(own, g_sb.s_checksum_blocks * sizeof(uint32_t));
    free(own);
    return 0;
}

/* ---- Directory helpers ---- */

static void dir_add_entry(uint32_t parent_ino, const char *name,
                          uint32_t child_ino)
{
    struct ixfs_inode *parent = inode_ptr(parent_ino);
    struct ixfs_dir_entry *de;
    uint32_t ext_idx, blk_in_ext;
    uint32_t slot_in_blk;
    uint8_t *data;
    uint32_t total_slots = 0;

    if (strlen(name) >= IXFS_MAX_NAME) {
        fprintf(stderr, "mkfs-ixfs: the name '%s' is longer than the %d bytes IXFS holds\n", name, IXFS_MAX_NAME - 1);
        exit(1);
    }
    if (parent->i_extent_count == 0 || parent->i_extents[0].e_count == 0) {
        /* Allocate first directory data block */
        uint32_t blk = alloc_block();
        memset(block_ptr(blk), 0, IXFS_BLOCK_SIZE);
        parent->i_extents[0].e_start = blk;
        parent->i_extents[0].e_count = 1;
        parent->i_extent_count = 1;
        parent->i_blocks = 1;
    }

    /* Walk every allocated block across every used extent; place the new
     * entry in the first empty slot. Matches the runtime readdir walk. */
    for (ext_idx = 0; ext_idx < parent->i_extent_count; ext_idx++) {
        for (blk_in_ext = 0;
             blk_in_ext < parent->i_extents[ext_idx].e_count;
             blk_in_ext++) {
            uint32_t blk = (uint32_t)parent->i_extents[ext_idx].e_start
                           + blk_in_ext;
            data = block_ptr(blk);
            for (slot_in_blk = 0;
                 slot_in_blk < (uint32_t)DIRENTS_PER_BLOCK;
                 slot_in_blk++) {
                de = (struct ixfs_dir_entry *)(data +
                     slot_in_blk * sizeof(struct ixfs_dir_entry));
                if (de->d_inode == 0) {
                    de->d_inode = child_ino;
                    strncpy(de->d_name, name, IXFS_MAX_NAME - 1);
                    de->d_name[IXFS_MAX_NAME - 1] = '\0';
                    parent->i_size = (uint64_t)(total_slots + slot_in_blk + 1) *
                                     sizeof(struct ixfs_dir_entry);
                    return;
                }
                if (strcasecmp(de->d_name, name) == 0) {        /* IXFS tells no case apart, as the kernel */
                    fprintf(stderr, "mkfs-ixfs: '%s' and '%s' are one name in one folder\n", de->d_name, name);
                    exit(1);
                }
            }
            total_slots += (uint32_t)DIRENTS_PER_BLOCK;
        }
    }

    /* All existing blocks full -- grow the directory. Try to extend the
     * last extent if the next block is contiguous; otherwise start a new
     * extent. IXFS_INLINE_EXTENTS = 4, so at 16 entries per block we can
     * reach 64 entries (enough for the sysroot root and then some). */
    {
        uint32_t last = parent->i_extent_count - 1;
        uint32_t next_blk = (uint32_t)parent->i_extents[last].e_start
                            + parent->i_extents[last].e_count;
        uint32_t actual_blk = alloc_block();
        memset(block_ptr(actual_blk), 0, IXFS_BLOCK_SIZE);

        if (actual_blk == next_blk) {
            /* Contiguous -- just widen the extent. */
            parent->i_extents[last].e_count++;
        } else {
            /* Non-contiguous -- need a new extent. */
            if (parent->i_extent_count >= IXFS_INLINE_EXTENTS) {
                fprintf(stderr,
                        "mkfs-ixfs: directory full (%u entries across %u inline extents;"
                        " indirect blocks not yet supported in mkfs)\n",
                        total_slots, IXFS_INLINE_EXTENTS);
                exit(1);
            }
            parent->i_extents[parent->i_extent_count].e_start = actual_blk;
            parent->i_extents[parent->i_extent_count].e_count = 1;
            parent->i_extent_count++;
        }
        parent->i_blocks++;

        /* Place the entry in the freshly allocated block, slot 0. */
        data = block_ptr(actual_blk);
        de = (struct ixfs_dir_entry *)data;
        de->d_inode = child_ino;
        strncpy(de->d_name, name, IXFS_MAX_NAME - 1);
        de->d_name[IXFS_MAX_NAME - 1] = '\0';
        parent->i_size = (uint64_t)(total_slots + 1) *
                         sizeof(struct ixfs_dir_entry);
    }
}

static uint32_t create_directory(uint32_t parent_ino, const char *name)
{
    uint32_t ino = alloc_inode();
    struct ixfs_inode *inode = inode_ptr(ino);

    memset(inode, 0, sizeof(*inode));
    inode->i_mode = IXFS_S_DIR | IXFS_PERM_DIR;
    inode->i_links = 1;

    /* Add . and .. entries */
    dir_add_entry(ino, ".", ino);
    dir_add_entry(ino, "..", parent_ino);

    /* Add to parent directory */
    if (name)
        dir_add_entry(parent_ino, name, ino);

    return ino;
}

static uint32_t create_file(uint32_t parent_ino, const char *name,
                            const uint8_t *fdata, uint64_t size)
{
    uint32_t ino = alloc_inode();
    struct ixfs_inode *inode = inode_ptr(ino);

    memset(inode, 0, sizeof(*inode));
    inode->i_mode = IXFS_S_FILE | IXFS_PERM_FILE;
    inode->i_links = 1;
    inode->i_size = size;

    if (size <= IXFS_INLINE_MAX) {
        /* Inline: store data directly in extent area */
        memcpy(inode->i_extents, fdata, (size_t)size);
        inode->i_extent_flags = IXFS_INLINE_FLAG;
        inode->i_blocks = 0;
    } else {
        /* Normal: allocate data blocks */
        uint64_t remaining = size;
        uint32_t ext_idx = 0;
        const uint8_t *src = fdata;

        while (remaining > 0 && ext_idx < IXFS_INLINE_EXTENTS) {
            uint32_t blk = alloc_block();
            uint32_t chunk = remaining > IXFS_BLOCK_SIZE ?
                             IXFS_BLOCK_SIZE : (uint32_t)remaining;

            memcpy(block_ptr(blk), src, chunk);
            if (chunk < IXFS_BLOCK_SIZE)
                memset(block_ptr(blk) + chunk, 0,
                       IXFS_BLOCK_SIZE - chunk);

            /* Try to extend previous extent */
            if (ext_idx > 0 &&
                inode->i_extents[ext_idx - 1].e_start +
                inode->i_extents[ext_idx - 1].e_count == blk) {
                inode->i_extents[ext_idx - 1].e_count++;
            } else {
                inode->i_extents[ext_idx].e_start = blk;
                inode->i_extents[ext_idx].e_count = 1;
                ext_idx++;
            }

            inode->i_blocks++;
            src += chunk;
            remaining -= chunk;
        }
        inode->i_extent_count = (uint8_t)ext_idx;
        if (remaining > 0) {
            fprintf(stderr, "mkfs-ixfs: '%s' is in too many pieces\n", name);
            exit(1);
        }
    }

    /* Add to parent directory */
    dir_add_entry(parent_ino, name, ino);
    return ino;
}

/* ---- Populate from host directory ---- */

/* An image without a file it was to hold is not made. */
static void populate_failed(const char *path, const char *why)
{
    fprintf(stderr, "mkfs-ixfs: cannot copy '%s': %s\n", path, why);
    exit(1);
}

static void populate_dir(uint32_t ixfs_parent_ino, const char *host_path)
{
    DIR *d = opendir(host_path);
    struct dirent *ent;
    char child_path[4096];

    if (!d)
        populate_failed(host_path, strerror(errno));

    while (errno = 0, (ent = readdir(d)) != NULL) {
        struct stat st;

        if (strcmp(ent->d_name, ".") == 0 ||
            strcmp(ent->d_name, "..") == 0)
            continue;

        if ((size_t)snprintf(child_path, sizeof(child_path), "%s/%s",
                             host_path, ent->d_name) >= sizeof(child_path))
            populate_failed(host_path, "a path in it is too long");

        if (stat(child_path, &st) != 0)
            populate_failed(child_path, strerror(errno));

        if (S_ISDIR(st.st_mode)) {
            uint32_t cino = create_directory(ixfs_parent_ino, ent->d_name);
            printf("  mkdir %s/ (inode %u)\n", ent->d_name, cino);
            populate_dir(cino, child_path);
        } else if (S_ISREG(st.st_mode)) {
            FILE *fp = fopen(child_path, "rb");
            uint8_t *buf;
            uint32_t fino;

            if (!fp)
                populate_failed(child_path, strerror(errno));

            buf = (uint8_t *)calloc(1, (size_t)(st.st_size + 1));
            if (!buf)
                populate_failed(child_path, "out of memory");

            if (fread(buf, 1, (size_t)st.st_size, fp) != (size_t)st.st_size)
                populate_failed(child_path, ferror(fp) ? "read error" : "it became shorter while it was read");
            fclose(fp);

            fino = create_file(ixfs_parent_ino, ent->d_name,
                               buf, (uint64_t)st.st_size);
            printf("  file  %s (%lld B, inode %u%s)\n",
                   ent->d_name, (long long)st.st_size, fino,
                   st.st_size <= IXFS_INLINE_MAX ? ", inline" : "");
            free(buf);
        }
    }
    if (errno != 0)
        populate_failed(host_path, strerror(errno));

    closedir(d);
}

/* ---- Write the image ---- */

static int write_at(FILE *fp, uint64_t at, const void *data, size_t size)
{
    return fseeko(fp, (off_t)at, SEEK_SET) == 0 && fwrite(data, 1, size, fp) == size && fflush(fp) == 0 &&
           (fsync(fileno(fp)) == 0 || errno == EINVAL) ? 0 : -1;     /* EINVAL: a pipe or the like */
}

/* The superblock goes last: a run cut short leaves no volume, neither this one
 * nor the one that was there. */
static int write_image(FILE *fp, uint64_t offset)
{
    static const uint8_t none[IXFS_BLOCK_SIZE];

    return write_at(fp, offset, none, sizeof(none)) == 0 &&
           write_at(fp, offset + IXFS_BLOCK_SIZE, g_disk + IXFS_BLOCK_SIZE,
                    (size_t)g_disk_size - IXFS_BLOCK_SIZE) == 0 &&
           write_at(fp, offset, g_disk, IXFS_BLOCK_SIZE) == 0 ? 0 : -1;
}

/* ---- Parse size string ---- */

/* Bytes in "N", "NK", "NM" or "NG", decimal and nothing after it. Anything else ends the run: a
 * misread offset would write over the wrong part of a disk image. */
static uint64_t parse_size(const char *option, const char *str)
{
    const char *p = str;
    uint64_t val = 0, unit = 1;
    int sound = *p >= '0' && *p <= '9';

    for (; *p >= '0' && *p <= '9'; p++) {
        sound = sound && val <= (UINT64_MAX - (uint64_t)(*p - '0')) / 10u;
        val = val * 10u + (uint64_t)(*p - '0');
    }
    if (*p == 'K' || *p == 'k')
        unit = 1024;
    else if (*p == 'M' || *p == 'm')
        unit = 1024 * 1024;
    else if (*p == 'G' || *p == 'g')
        unit = 1024ULL * 1024 * 1024;
    if (unit != 1)
        p++;
    if (!sound || *p != '\0' || val > INT64_MAX / unit) {
        fprintf(stderr, "mkfs-ixfs: %s '%s' is not a number of bytes (12, 12K, 12M or 12G)\n", option, str);
        exit(1);
    }
    return val * unit;
}

/* ---- Main ---- */

int main(int argc, char *argv[])
{
    const char *output = NULL;
    const char *label = "IXFS";
    const char *populate = NULL;
    uint64_t size = 32ULL * 1024 * 1024;
    uint64_t offset = 0;  /* byte offset into existing file */
    int into_existing = 0;
    FILE *fp;
    uint32_t total_blocks, bitmap_blocks, inode_blocks, checksum_blocks, journal_blocks;
    uint32_t used_blocks, i;

    /* Parse arguments */
    for (i = 1; i < (uint32_t)argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < (uint32_t)argc)
            output = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < (uint32_t)argc)
            size = parse_size("-s", argv[++i]);
        else if (strcmp(argv[i], "-l") == 0 && i + 1 < (uint32_t)argc)
            label = argv[++i];
        else if (strcmp(argv[i], "--populate") == 0 &&
                 i + 1 < (uint32_t)argc)
            populate = argv[++i];
        else if (strcmp(argv[i], "--offset") == 0 &&
                 i + 1 < (uint32_t)argc) {
            offset = parse_size("--offset", argv[++i]);
            into_existing = 1;
        }
        else if (strcmp(argv[i], "-h") == 0 ||
                 strcmp(argv[i], "--help") == 0) {
            printf("Usage: mkfs-ixfs -o FILE [-s SIZE] [-l LABEL] "
                   "[--populate DIR] [--offset BYTES]\n\n"
                   "  -o FILE        Output image (required)\n"
                   "  -s SIZE        Volume size (default: 32M)\n"
                   "  -l LABEL       Volume label (default: IXFS)\n"
                   "  --populate DIR Copy host directory into image\n"
                   "  --offset BYTES Write at offset in existing file\n");
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 1;
        }
    }

    if (!output) {
        fprintf(stderr, "mkfs-ixfs: -o output.img is required\n");
        return 1;
    }

    if (size > IXFS_MAX_BYTES) {
        fprintf(stderr, "mkfs-ixfs: a volume is at most 32 GiB\n");
        return 1;
    }

    /* Allocate disk image */
    g_disk_size = size;
    g_disk = (uint8_t *)calloc(1, (size_t)g_disk_size);
    if (!g_disk) {
        fprintf(stderr, "mkfs-ixfs: cannot allocate %llu bytes\n",
                (unsigned long long)g_disk_size);
        return 1;
    }

    /* Compute layout */
    total_blocks = (uint32_t)(g_disk_size / IXFS_BLOCK_SIZE);
    bitmap_blocks = (total_blocks + IXFS_BLOCK_SIZE * 8 - 1) /
                    (IXFS_BLOCK_SIZE * 8);
    inode_blocks = (uint32_t)((IXFS_DEFAULT_INODES *
                   sizeof(struct ixfs_inode) + IXFS_BLOCK_SIZE - 1) /
                   IXFS_BLOCK_SIZE);
    checksum_blocks = (total_blocks + IXFS_CSUMS_PER_BLOCK - 1) / IXFS_CSUMS_PER_BLOCK;
    journal_blocks = journal_size(total_blocks);
    used_blocks = 1 + bitmap_blocks + checksum_blocks + inode_blocks +
                  journal_blocks + IXFS_REFCOUNT_BLOCKS +
                  IXFS_SNAPSHOT_BLOCKS + 1;

    if (used_blocks >= total_blocks) {
        fprintf(stderr, "mkfs-ixfs: volume too small (%u blocks needed, "
                "%u available)\n", used_blocks, total_blocks);
        free(g_disk);
        return 1;
    }

    printf("mkfs-ixfs: %s -- %u blocks (%llu bytes)\n",
           output, total_blocks, (unsigned long long)g_disk_size);

    /* Build superblock */
    memset(&g_sb, 0, sizeof(g_sb));
    g_sb.s_magic = IXFS_MAGIC;
    g_sb.s_version = IXFS_VERSION;
    g_sb.s_block_size = IXFS_BLOCK_SIZE;
    g_sb.s_total_blocks = total_blocks;
    g_sb.s_free_blocks = total_blocks - used_blocks;
    g_sb.s_total_inodes = IXFS_DEFAULT_INODES;
    g_sb.s_free_inodes = IXFS_DEFAULT_INODES - 2;
    g_sb.s_bitmap_start = 1;
    g_sb.s_bitmap_blocks = bitmap_blocks;
    g_sb.s_checksum_start = 1 + bitmap_blocks;
    g_sb.s_checksum_blocks = checksum_blocks;
    g_sb.s_inode_start = 1 + bitmap_blocks + checksum_blocks;
    g_sb.s_inode_blocks = inode_blocks;
    g_sb.s_data_start = 1 + bitmap_blocks + checksum_blocks +
                        inode_blocks + journal_blocks +
                        IXFS_REFCOUNT_BLOCKS + IXFS_SNAPSHOT_BLOCKS;
    g_sb.s_root_inode = IXFS_ROOT_INODE;
    strncpy((char *)g_sb.s_volume_name, label, 31);
    /* The format time and a serial made from it, the label, the size and the
     * offset: SOURCE_DATE_EPOCH when set, so a build is reproducible, else now. */
    {
        const char *sde = getenv("SOURCE_DATE_EPOCH");
        uint64_t when = (sde && *sde) ? strtoull(sde, NULL, 10) : (uint64_t)time(NULL);
        uint32_t h = 2166136261u;   /* FNV-1a */
        const unsigned char *p;
        uint64_t parts[3] = { when, g_disk_size, offset };
        size_t k;

        for (p = (const unsigned char *)parts, k = 0; k < sizeof(parts); k++)
            h = (h ^ p[k]) * 16777619u;
        for (p = (const unsigned char *)label; *p; p++)
            h = (h ^ *p) * 16777619u;
        g_sb.s_create_time = when;
        g_sb.s_serial = h ? h : 1u;
    }
    g_sb.s_journal_start = 1 + bitmap_blocks + checksum_blocks +
                           inode_blocks;
    g_sb.s_journal_blocks = journal_blocks;
    g_sb.s_journal_seq = 0;
    g_sb.s_refcount_start = g_sb.s_journal_start + journal_blocks;
    g_sb.s_refcount_blocks = IXFS_REFCOUNT_BLOCKS;
    g_sb.s_snapshot_start = g_sb.s_refcount_start + IXFS_REFCOUNT_BLOCKS;
    g_sb.s_snapshot_count = 0;

    /* Mark metadata blocks as used in bitmap */
    for (i = 0; i < used_blocks; i++)
        bitmap_set(i);

    /* Create root directory (inode 1) with . and .. */
    {
        struct ixfs_inode *root = inode_ptr(IXFS_ROOT_INODE);
        uint32_t root_blk = g_sb.s_data_start;
        struct ixfs_dir_entry *de;

        memset(root, 0, sizeof(*root));
        root->i_mode = IXFS_S_DIR | IXFS_PERM_DIR;
        root->i_links = 1;
        root->i_extents[0].e_start = root_blk;
        root->i_extents[0].e_count = 1;
        root->i_extent_count = 1;
        root->i_blocks = 1;

        de = (struct ixfs_dir_entry *)block_ptr(root_blk);
        de[0].d_inode = IXFS_ROOT_INODE;
        strcpy(de[0].d_name, ".");
        de[1].d_inode = IXFS_ROOT_INODE;
        strcpy(de[1].d_name, "..");
        root->i_size = 2 * sizeof(struct ixfs_dir_entry);
    }

    /* Populate from host directory if requested */
    if (populate) {
        printf("Populating from: %s\n", populate);
        populate_dir(IXFS_ROOT_INODE, populate);
    }

    /* One owner for each used block, as the kernel's ixfs_refcount_init */
    for (i = 0; i < total_blocks && i < IXFS_REFCOUNT_BLOCKS * IXFS_BLOCK_SIZE; i++)
        block_ptr(g_sb.s_refcount_start)[i] = (uint8_t)bitmap_test(i);

    if (write_checksums() != 0) {
        fprintf(stderr, "mkfs-ixfs: out of memory\n");
        free(g_disk);
        return 1;
    }
    g_sb.s_checksum = 0;
    g_sb.s_checksum = crc32c(&g_sb, sizeof(g_sb));

    /* Copy superblock to disk image */
    memcpy(block_ptr(0), &g_sb, sizeof(g_sb));

    /* Write to file */
    if (into_existing) {
        /* Write into existing file at offset (for GPT partition) */
        fp = fopen(output, "r+b");
        if (!fp) {
            fprintf(stderr, "mkfs-ixfs: cannot open '%s' for r+w: %s\n",
                    output, strerror(errno));
            free(g_disk);
            return 1;
        }
    } else {
        /* Create new standalone image */
        fp = fopen(output, "wb");
        if (!fp) {
            fprintf(stderr, "mkfs-ixfs: cannot create '%s': %s\n",
                    output, strerror(errno));
            free(g_disk);
            return 1;
        }
    }

    if (write_image(fp, offset) != 0) {
        fprintf(stderr, "mkfs-ixfs: write error: %s\n", strerror(errno));
        fclose(fp);
        free(g_disk);
        return 1;
    }
    if (fclose(fp) != 0) {
        fprintf(stderr, "mkfs-ixfs: write error: %s\n", strerror(errno));
        free(g_disk);
        return 1;
    }
    printf("mkfs-ixfs: done -- %u/%u blocks used, %u inodes, "
           "label=\"%s\"\n",
           (uint32_t)(total_blocks - g_sb.s_free_blocks),
           total_blocks, g_sb.s_total_inodes, label);

    free(g_disk);
    return 0;
}
