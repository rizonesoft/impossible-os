/* ============================================================================
 * ixfs_fsck.c -- IXFS filesystem integrity check + auto-repair
 *
 * Verifies the superblock, inode table, free-block bitmap, directory tree,
 * per-block refcounts, and the write-ahead journal. Pass-based, mirroring
 * e2fsck / chkdsk and the sibling fat32_fsck().
 *
 * A repair only ever adds. The mount check and the repair tool mark blocks
 * in use and recount free space; neither clears an entry,
 * frees an inode or a block, lowers a refcount or touches the journal. The
 * inode table has no checksum on the disk, so no read of it is proof that
 * something is unused, and nothing is taken away on the strength of one.
 * What looks unused (an orphan, a block marked with no owner) is reported.
 * An entry naming an inode the table holds free keeps its name, and that
 * inode is withheld from the allocator, in memory, until the next mount.
 *
 *   - The volume must be quiesced (no concurrent VFS writers). The repair
 *     tool flushes the write-back cache first, then scans the raw disk.
 *   - Every block below s_data_start is metadata and counts as in use.
 *   - The expected use unions the live tree and every active snapshot's
 *     saved inode table.
 *   - A repair, and a writable mount, pass one gate (fsck_gate).
 * ============================================================================ */

#include "ixfs_internal.h"
#include "kernel/mm/pmm.h"

/* ---- bit helpers for the scratch expected-use bitmap ---- */

static inline void fsck_bit_set(uint8_t *bits, uint64_t idx)
{
    bits[idx / 8] |= (uint8_t)(1u << (idx % 8));
}

static inline int fsck_bit_test(const uint8_t *bits, uint64_t idx)
{
    return (bits[idx / 8] >> (idx % 8)) & 1;
}

/* Freestanding byte fill/copy (the kernel has no shared mem* header; each
 * subsystem provides its own, mirroring ntfs_memset/ntfs_memcpy). */
static inline void fsck_zero(void *p, uint32_t n)
{
    uint8_t *b = (uint8_t *)p;
    uint32_t i;
    for (i = 0; i < n; i++)
        b[i] = 0;
}

static inline void fsck_copy(void *dst, const void *src, uint32_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    uint32_t i;
    for (i = 0; i < n; i++)
        d[i] = s[i];
}

/* Zeroed scratch allocation: kmalloc for <= 4 KiB, pmm_alloc_contiguous
 * otherwise (CLAUDE.md sizing rule -- fsck scratch buffers routinely exceed
 * one page on real volumes). *out_pages = pmm page count (0 = kmalloc). */
/* Memory the caller writes before it reads: not cleared. */
static void *fsck_alloc_raw(uint32_t bytes, uint32_t *out_pages)
{
    void *p;

    if (bytes == 0)
        bytes = 1;

    if (bytes <= 4096u) {
        *out_pages = 0;
        p = kmalloc(bytes);
    } else {
        uint32_t pages = (bytes + 4095u) / 4096u;
        *out_pages = pages;
        p = (void *)pmm_alloc_run(pages);
    }
    return p;
}

static void *fsck_alloc(uint32_t bytes, uint32_t *out_pages)
{
    void *p = fsck_alloc_raw(bytes, out_pages);

    if (p)
        fsck_zero(p, *out_pages ? *out_pages * 4096u : (bytes ? bytes : 1u));
    return p;
}

/* What fsck_alloc took for `bytes`: the pages it ran, or the bytes asked. */
static uint64_t fsck_held(uint64_t bytes, uint32_t pages)
{
    return pages ? (uint64_t)pages * 4096u : (bytes ? bytes : 1u);
}

static void fsck_free(void *p, uint32_t pages)
{
    if (!p)
        return;
    if (pages == 0) {
        kfree(p);
        return;
    }
    {
        uintptr_t base = mm_hhdm_to_phys(p);
        uint32_t pg;
        for (pg = 0; pg < pages; pg++)
            pmm_free_frame(base + (uintptr_t)pg * 4096u);
    }
}

/* A metadata range [start, start+blocks) is valid when it is absent
 * (blocks == 0) or sits wholly below `limit` (s_data_start) with no overflow
 * and does not claim the superblock at block 0. Every on-disk metadata region
 * (bitmap, inode table, checksum/journal/refcount/snapshot tables) must pass
 * this before fsck trusts the "mark every block below s_data_start used" rule. */
static int fsck_meta_range_ok(uint64_t start, uint64_t blocks, uint64_t limit)
{
    if (blocks == 0)
        return 1;                       /* region absent */
    if (start == 0)
        return 0;                       /* block 0 is the superblock */
    if (start + blocks < start)
        return 0;                       /* overflow */
    return (start + blocks) <= limit;
}

/* ============================================================================
 * Pure validators (no I/O) -- exposed for unit tests.
 * ============================================================================ */

int ixfs_fsck_check_superblock(const struct ixfs_superblock *sb)
{
    int errs = 0;
    uint32_t crc;

    if (!sb)
        return 1;

    if (sb->s_magic != IXFS_MAGIC)
        errs++;
    if (sb->s_version == 0 || sb->s_version > IXFS_VERSION)
        errs++;
    if (sb->s_block_size != IXFS_BLOCK_SIZE)
        errs++;
    if (sb->s_total_blocks == 0)
        errs++;
    if (sb->s_root_inode != IXFS_ROOT_INODE)
        errs++;

    /* Layout ordering: bitmap < inode table < data start, and the data
     * region must fit inside the volume. All other metadata regions
     * (checksum/journal/refcount/snapshot tables) are required to sit
     * below s_data_start so the "mark every block below s_data_start used"
     * rule covers them; verify they do. */
    if (!(sb->s_bitmap_start < sb->s_inode_start &&
          sb->s_inode_start < sb->s_data_start))
        errs++;
    if ((uint64_t)sb->s_data_start > sb->s_total_blocks)
        errs++;

    /* CRC32C of bytes [0..111] (the checksum field at offset 128 and the
     * reserved tail are excluded by construction). Every formatter and
     * flush writes it, so a zero is one that was lost, as the mount holds
     * too (ixfs_mount_tables). */
    crc = ixfs_crc32c(sb, 112);
    if (crc != sb->s_checksum)
        errs++;

    return errs;
}

uint32_t ixfs_fsck_reconcile_bitmap(const uint8_t *expected, uint8_t *actual,
                                    uint32_t nbits, int fix)
{
    uint32_t mismatches = 0;
    uint32_t i;

    if (!expected || !actual)
        return 0;

    for (i = 0; i < nbits; i++) {
        int e = (expected[i / 8] >> (i % 8)) & 1;
        int a = (actual[i / 8] >> (i % 8)) & 1;
        if (e != a) {
            mismatches++;
            if (fix && e)
                actual[i / 8] |= (uint8_t)(1u << (i % 8));
        }
    }
    return mismatches;
}

int ixfs_fsck_journal_entry_valid(uint32_t je_type, uint32_t je_target,
                                  uint32_t je_checksum, const uint8_t *je_data,
                                  uint32_t je_data_len, uint64_t total_blocks)
{
    if (je_type == IXFS_JE_COMMIT)
        return 1;                       /* commit records carry no payload */
    if (je_type != IXFS_JE_DATA)
        return 0;                       /* unknown entry type */
    if (je_target == 0 || (uint64_t)je_target >= total_blocks)
        return 0;                       /* target out of range */
    if (!je_data || je_data_len == 0)
        return 0;                       /* a real DATA entry carries payload */
    if (ixfs_journal_checksum(je_data, je_data_len) != je_checksum)
        return 0;                       /* payload checksum mismatch */
    return 1;
}

/* ============================================================================
 * Orchestrator helpers.
 * ============================================================================ */

/* Mark every block referenced by an inode's extents in the expected-use
 * bitmap and bump the expected per-block refcount (saturating at 255).
 * When count_cross != 0, a data-region block already claimed by a previously
 * scanned LIVE inode is reported as a cross-link. With `stop` the walk ends at
 * the first error or cross-link. Returns the number of out-of-range extent
 * references (inode errors). */
uint32_t ixfs_fsck_scan_extents(const struct ixfs_inode *inode,
                                uint8_t *expected, uint8_t *refc,
                                uint64_t nbits, uint32_t data_start,
                                int count_cross, int stop, uint32_t *cross_links)
{
    uint32_t errors = 0;
    uint32_t ei, ne;

    /* A corrupt inline extent count is itself an inode error; the walk
     * below is clamped to the array either way. */
    if (inode->i_extent_count > IXFS_INLINE_EXTENTS)
        errors++;
    if ((stop && errors != 0) || (inode->i_extent_flags & IXFS_INLINE))
        return errors;                  /* the bytes live in the inode */

    /* Walk the physical runs, not the logical span: a sparse file's span
     * can exceed the volume (a block at 4 GiB on a small disk), and a
     * logical walk capped at the volume size would miss that block. Holes
     * (start 0) own nothing. */
    ne = ixfs_extent_count_clamped(inode);
    for (ei = 0; ei < ne; ei++) {
        uint64_t start = inode->i_extents[ei].e_start;
        uint64_t n = inode->i_extents[ei].e_count, j;

        if (start == 0)
            continue;                   /* sparse hole */
        if (start < data_start || start >= nbits || n > nbits - start) {
            errors++;                   /* run reaches outside the data region */
            if (stop)
                return errors;
            if (start < data_start || start >= nbits)
                continue;
            n = nbits - start;          /* account the in-range part */
        }
        for (j = 0; j < n; j++) {
            uint64_t blk = start + j;

            /* Two live owners claim one block. The count saturates: a wrap
             * back to 0 would read as no cross-link at all. */
            if (count_cross && fsck_bit_test(expected, blk)) {
                if (*cross_links != 0xFFFFFFFFu)
                    (*cross_links)++;
                if (stop)
                    return errors;
            }
            fsck_bit_set(expected, blk);
            if (refc && refc[blk] < 255)
                refc[blk]++;
        }
    }
    return errors;
}

/* Bits set in `bits` and clear in `without` (NULL: none are), of the first
 * nbits: 64 at a time, then the tail. */
static uint64_t fsck_count_bits(const uint8_t *bits, const uint8_t *without, uint64_t nbits)
{
    uint64_t i, n = 0;

    for (i = 0; nbits - i >= 64u; i += 64u) {
        uint64_t w, x = 0;

        __builtin_memcpy(&w, bits + i / 8u, sizeof(w));
        if (without)
            __builtin_memcpy(&x, without + i / 8u, sizeof(x));
        n += (uint64_t)__builtin_popcountll(w & ~x);
    }
    for (; i < nbits; i++)
        if (fsck_bit_test(bits, i) && !(without && fsck_bit_test(without, i)))
            n++;
    return n;
}

/* Blocks set in a bitmap of nbits. */
static uint64_t fsck_popcount(const uint8_t *bits, uint64_t nbits)
{
    return fsck_count_bits(bits, (const uint8_t *)0, nbits);
}

/* Blocks set in `expected` and clear in `actual`: in use, yet free to the
 * allocator, which would hand them out again. */
uint32_t ixfs_fsck_count_unmarked(const uint8_t *expected, const uint8_t *actual, uint64_t nbits)
{
    if (!expected || !actual)
        return 0;
    return (uint32_t)fsck_count_bits(expected, actual, nbits);
}

/* ============================================================================
 * The shared scan: one pass over the inode table a block at a time and one
 * walk of the folders from the root, used by the repair tool
 * (ixfs_fsck_volume) and by the mount check. It only reads the disk, and
 * nothing is written until every pass has finished with complete evidence.
 * ============================================================================ */

/* What the inode table says of each inode: one byte an inode. */
#define FSCK_INO_FREE   0u
#define FSCK_INO_FILE   1u
#define FSCK_INO_DIR    2u
#define FSCK_INO_BAD    3u      /* unknown type, or its table block unreadable */
#define FSCK_INO_TYPE   3u
#define FSCK_INO_NAMED  0x80u   /* an entry (or being the root) names it */

#define FSCK_MAX_ALIKE  64u     /* names sharing one folded hash compared pairwise */
#define FSCK_ALIKE_SIZE (FSCK_MAX_ALIKE * (uint32_t)IXFS_MAX_NAME)

struct fsck_scan {
    struct ixfs_volume      *vol;
    struct ixfs_fsck_report *r;
    uint64_t                 total_blocks;
    uint32_t                 total_inodes;
    uint32_t                 data_start;
    uint8_t                 *expected;      /* blocks the inodes and metadata use */
    uint8_t                 *refc;          /* per-block owners: the repair tool only */
    uint8_t                 *cls;           /* FSCK_INO_* per inode */
    uint64_t                *queue;         /* folders still to walk: folder << 32 | parent */
    uint64_t                *names;         /* one folder's name hashes and entry indexes */
    char                    *alike;         /* FSCK_MAX_ALIKE names, IXFS_MAX_NAME apart */
    uint32_t                 ndirs;         /* folders in the table: what the queue can hold */
    uint32_t                 max_entries;   /* the longest listing's, at most one an inode */
    uint8_t                 *buf;
    uint8_t                 *buf2;
    uint32_t                 buf2_ino_blk;  /* the inode-table block buf2 holds, 0 for none */
    uint32_t                 exp_pages, refc_pages, cls_pages, q_pages, names_pages, alike_pages;
    int                      mount;         /* the mount check: stop once writing is ruled out */
    uint64_t                 work_max;      /* and at the work a sound volume can need (fsck_spend) */
    int                      withheld_full; /* more free inodes named than the volume can withhold */
};

/* The size fsck_alloc takes for `bytes`: kmalloc'd as asked, or whole pages. */
static uint64_t fsck_alloc_size(uint64_t bytes)
{
    if (bytes == 0)
        bytes = 1;
    return bytes <= 4096u ? bytes : (bytes + 4095u) & ~(uint64_t)4095u;
}

/* The most the check can need: its queue and names are sized by the folders
 * the table turns out to hold (fsck_alloc_walk), at most one an inode. */
uint64_t ixfs_mount_check_scratch(uint64_t total_blocks, uint64_t total_inodes)
{
    return fsck_alloc_size((total_blocks + 7u) / 8u) +             /* expected */
           fsck_alloc_size(total_inodes) +                          /* cls */
           fsck_alloc_size(total_inodes * sizeof(uint64_t)) +       /* queue */
           fsck_alloc_size(total_inodes * sizeof(uint64_t)) +       /* names */
           fsck_alloc_size(FSCK_ALIKE_SIZE) +                       /* alike */
           3u * IXFS_BLOCK_SIZE;            /* buf, buf2, and a checksum flush's block during repair */
}

/* The one gate every writable mount and every repair write passes, in the
 * mount check and in the repair tool. It denies by default and allows only on
 * positive evidence: the layout and counts within the superblock's limits,
 * every read made, the volume's tables loaded whole and no write lost, every
 * folder and snapshot block read with a stored checksum, every free inode an
 * entry names withheld, and nothing that decides who owns what found damaged.
 * A folder block failing its checksum does not deny: a crash between a
 * flush's block writes and its checksum table leaves exactly that, only the
 * redo journal can tell it from damage (todo/answers.md Q169), and a repair
 * takes nothing away. */
static int fsck_gate(const struct fsck_scan *s)
{
    const struct ixfs_fsck_report *r = s->r;
    const struct ixfs_volume *vol = s->vol;

    if (!vol || !vol->checksum_table || vol->tables_incomplete || vol->writes_lost || vol->read_only)
        return 0;
    return !(r->structural_corruption || r->incomplete || r->superblock_errors || r->inode_errors ||
             r->name_errors || r->cross_links || r->journal_errors || r->snapshot_errors ||
             r->unverified_blocks || r->over_budget || s->withheld_full);
}

/* The mount check only asks whether the volume may be written, so the first
 * damage that rules it out ends it. Every read asks (fsck_read), so no pass
 * reads on after it. The repair tool reports everything. */
static int fsck_decided(const struct fsck_scan *s)
{
    return s->mount && !fsck_gate(s);
}

/* The most work the check of a sound volume takes, in blocks read and blocks
 * claimed by extents: each block is read at most twice and claimed once, and an
 * inode costs at most six reads more (a
 * folder's own inode again, twice, the one a torn create at its end takes,
 * twice, a name read back to compare). A volume with snapshots, whose blocks
 * are shared, is already read-only. */
uint64_t ixfs_mount_check_work(uint64_t total_blocks, uint64_t total_inodes)
{
    return 3u * total_blocks + 6u * total_inodes;
}

/* Charge `n` to the mount check's budget: 1 while it lasts. A volume that asks
 * for more than a sound one can is damaged, whatever the damage, so this one
 * bound holds where no pass saw anything wrong. */
static int fsck_spend(struct fsck_scan *s, uint64_t n)
{
    if (!s->mount)
        return 1;
    if (n > s->work_max - s->r->work) {
        s->r->over_budget = 1;
        return 0;
    }
    s->r->work += n;
    return 1;
}

static int fsck_read(struct fsck_scan *s, uint32_t blk, void *buf)
{
    if (fsck_decided(s) || !fsck_spend(s, 1u))
        return -1;
    s->r->reads++;
    return ixfs_disk_read(s->vol, blk, buf);
}

/* One block of the inode table, read twice: no checksum covers the table yet
 * (05-storage-filesystems/TODO-06), and this check runs once a mount. An inode
 * wrongly read as free would leave its blocks unclaimed, whether or not a name
 * leads to it, and a folder's would hide the names in it. -1 when a read fails
 * or the two differ. */
static int fsck_read_table(struct fsck_scan *s, uint32_t blk, void *buf)
{
    if (fsck_read(s, blk, buf) != 0 || fsck_read(s, blk, s->vol->confirm_buf) != 0)
        return -1;
    return __builtin_memcmp(buf, s->vol->confirm_buf, IXFS_BLOCK_SIZE) == 0 ? 0 : -1;
}

/* A block the check takes evidence from (a folder listing, a snapshot's
 * inodes), read raw and checked against its stored checksum. A mismatch is read
 * again: two reads unlike each other are a failed read, since a name missed in
 * one would not be withheld. One both reads show is counted, not refused: a
 * crash between a flush's block writes and its checksum table leaves it too,
 * and no repair takes anything away. */
static int fsck_read_checked(struct fsck_scan *s, uint32_t blk, void *buf)
{
    if (fsck_read(s, blk, buf) != 0)
        return -1;
    if (!s->vol->checksum_table || (uint64_t)blk >= s->total_blocks || s->vol->checksum_table[blk] == 0) {
        if (s->r->unverified_blocks != 0xFFFFFFFFu)
            s->r->unverified_blocks++;   /* a zero entry proves nothing either way */
    } else if (ixfs_checksum_verify(s->vol, blk, buf) != 0) {
        if (fsck_read(s, blk, s->vol->confirm_buf) != 0 ||
            __builtin_memcmp(buf, s->vol->confirm_buf, IXFS_BLOCK_SIZE) != 0)
            return -1;
        if (s->r->listing_checksum_errors != 0xFFFFFFFFu)
            s->r->listing_checksum_errors++;
    }
    return 0;
}

/* One inode from the table, through s->buf2. */
static int fsck_read_inode(struct fsck_scan *s, uint32_t ino, struct ixfs_inode *out)
{
    uint32_t blk = s->vol->sb.s_inode_start + ino / IXFS_INODES_PER_BLOCK;

    /* Folders made together sit together: one read serves a block's worth. */
    if (s->buf2_ino_blk != blk) {
        s->buf2_ino_blk = 0;
        if (fsck_read_table(s, blk, s->buf2) != 0)
            return -1;
        s->buf2_ino_blk = blk;
    }
    fsck_copy(out, s->buf2 + (ino % IXFS_INODES_PER_BLOCK) * sizeof(*out), (uint32_t)sizeof(*out));
    return 0;
}

/* The superblock and the layout it declares. Every count the scan sizes a
 * buffer from or indexes with is bounded here, before anything is allocated.
 * Returns -1 (structural corruption: nothing may be scanned or repaired). */
static int fsck_geometry(struct fsck_scan *s)
{
    struct ixfs_volume *vol = s->vol;
    struct ixfs_fsck_report *r = s->r;
    int sb_errs = ixfs_fsck_check_superblock(&vol->sb);

    if (fsck_read(s, 0, s->buf) == 0) {
        struct ixfs_superblock disk_sb;

        /* The copy on the disk must be sound in itself and equal the mounted
         * one in every byte, whichever fields the checksum covers. Only the
         * counts a mounted volume keeps in memory until its next flush may
         * differ. */
        fsck_copy(&disk_sb, s->buf, (uint32_t)sizeof(disk_sb));
        sb_errs += ixfs_fsck_check_superblock(&disk_sb);
        disk_sb.s_free_blocks = vol->sb.s_free_blocks;
        disk_sb.s_free_inodes = vol->sb.s_free_inodes;
        disk_sb.s_journal_seq = vol->sb.s_journal_seq;
        if (__builtin_memcmp(&disk_sb, &vol->sb, sizeof(disk_sb)) != 0)
            sb_errs++;
    } else {
        sb_errs++;
    }
    r->superblock_errors = (uint32_t)sb_errs;

    /* A broken layout makes every later pass meaningless and repair unsafe. */
    if (sb_errs > 0 &&
        (!(vol->sb.s_bitmap_start < vol->sb.s_inode_start &&
           vol->sb.s_inode_start < vol->sb.s_data_start) ||
         (uint64_t)vol->sb.s_data_start > s->total_blocks ||
         s->total_blocks == 0 || s->data_start == 0)) {
        klog(LOG_ERROR, "fsck", "superblock layout is corrupt; refusing to scan/repair");
        goto corrupt;
    }

    /* Hostile counts. The block count is bounded by the device and the IXFS
     * maximum (256 groups * 32768 blocks); the inode count by the inode
     * table's capacity, which a small volume may hold more inodes than it
     * has blocks (mkfs-ixfs gives 64 blocks 128 inodes), not by the block
     * count. */
    {
        uint64_t dev_blocks = (vol->dev && IXFS_DEV_SECTORS_PER_BLK(vol->dev))
            ? (vol->dev->sector_count / IXFS_DEV_SECTORS_PER_BLK(vol->dev)) : 0;
        uint64_t max_blocks = (uint64_t)IXFS_MAX_BLOCK_GROUPS * IXFS_BLOCKS_PER_GROUP;
        uint64_t table_cap = (uint64_t)vol->sb.s_inode_blocks * IXFS_INODES_PER_BLOCK;

        if (s->total_blocks == 0 || s->total_blocks > max_blocks ||
            (dev_blocks != 0 && s->total_blocks > dev_blocks) ||
            s->total_inodes <= IXFS_ROOT_INODE || (uint64_t)s->total_inodes > table_cap) {
            klog(LOG_ERROR, "fsck", "superblock counts implausible (blocks=%u inodes=%u); refusing",
                 (uint64_t)s->total_blocks, (uint64_t)s->total_inodes);
            goto corrupt;
        }
    }
    /* Every metadata region must sit below s_data_start with no overflow;
     * otherwise the "mark [0, s_data_start) used" rule would miss it and a
     * repair could clobber a data block. */
    if (!fsck_meta_range_ok(vol->sb.s_bitmap_start, vol->sb.s_bitmap_blocks, s->data_start) ||
        !fsck_meta_range_ok(vol->sb.s_inode_start, vol->sb.s_inode_blocks, s->data_start) ||
        !fsck_meta_range_ok(vol->sb.s_checksum_start, vol->sb.s_checksum_blocks, s->data_start) ||
        !fsck_meta_range_ok(vol->sb.s_journal_start, vol->sb.s_journal_blocks, s->data_start) ||
        !fsck_meta_range_ok(vol->sb.s_refcount_start, vol->sb.s_refcount_blocks, s->data_start) ||
        !fsck_meta_range_ok(vol->sb.s_snapshot_start,
                            vol->sb.s_snapshot_start ? IXFS_SNAPSHOT_BLOCKS : 0, s->data_start)) {
        klog(LOG_ERROR, "fsck", "superblock metadata region out of bounds or in data area; refusing");
        goto corrupt;
    }
    /* Metadata regions must also be pairwise non-overlapping (a crafted
     * superblock could nest the journal inside the inode table, etc.). */
    {
        struct { uint64_t s, n; } mr[7];
        int nmr = 0, a, b;
#define FSCK_ADD_MR(cnt, start, blocks) \
        do { if (cnt) { mr[nmr].s = (start); mr[nmr].n = (blocks); nmr++; } } while (0)
        mr[nmr].s = 0; mr[nmr].n = 1; nmr++;  /* superblock at block 0 */
        FSCK_ADD_MR(vol->sb.s_bitmap_blocks,   vol->sb.s_bitmap_start,   vol->sb.s_bitmap_blocks);
        FSCK_ADD_MR(vol->sb.s_inode_blocks,    vol->sb.s_inode_start,    vol->sb.s_inode_blocks);
        FSCK_ADD_MR(vol->sb.s_checksum_blocks, vol->sb.s_checksum_start, vol->sb.s_checksum_blocks);
        FSCK_ADD_MR(vol->sb.s_journal_blocks,  vol->sb.s_journal_start,  vol->sb.s_journal_blocks);
        FSCK_ADD_MR(vol->sb.s_refcount_blocks, vol->sb.s_refcount_start, vol->sb.s_refcount_blocks);
        FSCK_ADD_MR(vol->sb.s_snapshot_start,  vol->sb.s_snapshot_start, IXFS_SNAPSHOT_BLOCKS);
#undef FSCK_ADD_MR
        for (a = 0; a < nmr; a++)
            for (b = a + 1; b < nmr; b++)
                if (mr[a].s < mr[b].s + mr[b].n && mr[b].s < mr[a].s + mr[a].n) {
                    r->superblock_errors++;
                    klog(LOG_ERROR, "fsck", "superblock metadata regions overlap; refusing");
                    goto corrupt;
                }
    }
    return 0;

corrupt:
    r->structural_corruption = 1;
    return -1;
}

static int fsck_alloc_scan(struct fsck_scan *s, int with_refc)
{
    /* Every size below is taken in 32 bits. */
    if ((uint64_t)s->total_inodes * sizeof(uint64_t) > 0xFFFFFFFFull || s->total_blocks > 0xFFFFFFFFull) {
        klog(LOG_ERROR, "fsck", "volume too large to scan");
        return -1;
    }
    s->expected = (uint8_t *)fsck_alloc((uint32_t)((s->total_blocks + 7u) / 8u), &s->exp_pages);
    s->cls      = (uint8_t *)fsck_alloc(s->total_inodes, &s->cls_pages);
    if (!s->buf)
        s->buf  = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    s->buf2     = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (with_refc)
        s->refc = (uint8_t *)fsck_alloc((uint32_t)s->total_blocks, &s->refc_pages);
    if (!s->expected || !s->cls || !s->buf || !s->buf2 ||
        (with_refc && !s->refc)) {
        klog(LOG_ERROR, "fsck", "out of memory for scan structures");
        return -1;
    }
    /* Everything above is held at once, until fsck_free_scan. */
    s->r->scratch_bytes = fsck_held((s->total_blocks + 7u) / 8u, s->exp_pages) +
                          fsck_held(s->total_inodes, s->cls_pages) +
                          2u * IXFS_BLOCK_SIZE +
                          (with_refc ? fsck_held(s->total_blocks, s->refc_pages) : 0u);
    return 0;
}

/* What the folder walk works in, sized by the folders the table holds. */
static int fsck_alloc_walk(struct fsck_scan *s)
{
    uint32_t q = s->ndirs * (uint32_t)sizeof(uint64_t), n = s->max_entries * (uint32_t)sizeof(uint64_t);

    s->queue = (uint64_t *)fsck_alloc_raw(q, &s->q_pages);
    s->names = (uint64_t *)fsck_alloc_raw(n, &s->names_pages);
    s->alike = (char *)fsck_alloc_raw(FSCK_ALIKE_SIZE, &s->alike_pages);
    if (!s->queue || !s->names || !s->alike) {
        klog(LOG_ERROR, "fsck", "out of memory for the folder walk");
        return -1;
    }
    s->r->scratch_bytes += fsck_held(q, s->q_pages) + fsck_held(n, s->names_pages) +
                           fsck_held(FSCK_ALIKE_SIZE, s->alike_pages);
    return 0;
}

static void fsck_free_scan(struct fsck_scan *s)
{
    fsck_free(s->expected, s->exp_pages);
    fsck_free(s->refc, s->refc_pages);
    fsck_free(s->cls, s->cls_pages);
    fsck_free(s->queue, s->q_pages);
    fsck_free(s->names, s->names_pages);
    fsck_free(s->alike, s->alike_pages);
    if (s->buf)
        kfree(s->buf);
    if (s->buf2)
        kfree(s->buf2);
}

static int fsck_all_zero(const void *p, uint32_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint32_t i;

    for (i = 0; i < n; i++)
        if (b[i] != 0)
            return 0;
    return 1;
}

/* Names in a listing block past its folder's end, from slot `first` of the
 * folder on. A create writes its entry before the size that publishes it,
 * so a crash leaves at most one, in the first slot past the end, and it
 * adds 1 (its inode in *torn); any other adds 2: a shortened size, damage,
 * whose names an append would write over, counted once a folder, here, so a
 * mount check reads no more of it. */
static void fsck_trailing(struct fsck_scan *s, const uint8_t *blk, uint64_t first, uint32_t entries, uint32_t *trail,
                          uint32_t *torn)
{
    uint32_t e, before = *trail;

    for (e = entries > first ? (uint32_t)(entries - first) : 0u; e < (uint32_t)IXFS_DIRENTS_PER_BLOCK; e++) {
        uint32_t tino = ((const struct ixfs_dir_entry *)blk + e)->d_inode;

        if (tino == 0)
            continue;
        if (first + e == entries) {
            *trail += 1u;
            *torn = tino;
        } else {
            *trail += 2u;
        }
    }
    if (before <= 1u && *trail > 1u)
        s->r->name_errors++;
}

static int fsck_dot_name(const struct ixfs_dir_entry *de)
{
    return de->d_name[0] == '.' &&
           (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0'));
}

/* A folder no name reaches, as a create cut before its name landed, or a
 * delete cut after the name went, leaves: every block it maps holds "."
 * naming itself, ".." and nothing else, so nothing is lost with it and it
 * costs only space. Any other name in it, a hole or a listing longer than its
 * blocks, or a block that cannot be read, is names the walk missed. */
static void fsck_unnamed_dir(struct fsck_scan *s, uint32_t ino)
{
    struct ixfs_inode in;
    uint64_t blocks = 0, j;
    uint32_t i, e, nx;

    if (fsck_read_inode(s, ino, &in) != 0) {
        s->r->incomplete = 1;
        return;
    }
    nx = ixfs_extent_count_clamped(&in);
    for (i = 0; i < nx; i++) {
        uint64_t start = in.i_extents[i].e_start;

        if (start == 0)
            goto names;
        for (j = 0; j < in.i_extents[i].e_count; j++, blocks++) {
            const struct ixfs_dir_entry *de = (const struct ixfs_dir_entry *)s->buf;

            if (start + j < s->data_start || start + j >= s->total_blocks ||
                fsck_read_checked(s, (uint32_t)(start + j), s->buf) != 0) {
                s->r->incomplete = 1;
                return;
            }
            for (e = 0; e < (uint32_t)IXFS_DIRENTS_PER_BLOCK; e++)
                if (de[e].d_inode != 0 &&
                    (!ixfs_dirent_name_ok(&de[e]) || !fsck_dot_name(&de[e]) ||
                     (de[e].d_name[1] == '\0' && de[e].d_inode != ino)))
                    goto names;
        }
    }
    if (blocks != 0 && in.i_size <= blocks * IXFS_BLOCK_SIZE)
        return;
names:
    if (s->r->name_errors != 0xFFFFFFFFu)
        s->r->name_errors++;
}

/* An inode exactly as a create leaves it before its name is published: an
 * empty inline file, or a folder holding only its "." and ".." block. Any
 * other target of a name past the end holds data that name may be the only
 * one for. */
static int fsck_as_created(const struct ixfs_inode *in)
{
    uint16_t type = in->i_mode & IXFS_S_TYPEMASK;

    if (type == IXFS_S_FILE)
        return in->i_size == 0 && in->i_blocks == 0 && in->i_extent_count == 0 && in->i_extent_block == 0 &&
               fsck_all_zero(in->i_extents, (uint32_t)sizeof(in->i_extents));
    if (type == IXFS_S_DIR)
        return in->i_size == 2u * sizeof(struct ixfs_dir_entry) && in->i_blocks == 1u &&
               in->i_extent_count == 1u && in->i_extents[0].e_count == 1u;
    return 0;
}

/* Pass 2: every block below s_data_start is metadata, in use. */
static void fsck_mark_metadata(struct fsck_scan *s)
{
    uint32_t b;

    for (b = 0; b < s->data_start && (uint64_t)b < s->total_blocks; b++) {
        fsck_bit_set(s->expected, b);
        if (s->refc && s->refc[b] < 255)
            s->refc[b]++;
    }
}

/* Logical blocks an inode's extent runs cover, holes included. */
static uint64_t fsck_extent_span(const struct ixfs_inode *in)
{
    uint64_t span = 0;
    uint32_t ei, ne = ixfs_extent_count_clamped(in);

    for (ei = 0; ei < ne; ei++)
        span += in->i_extents[ei].e_count;
    return span;
}

/* What an inode is (FSCK_INO_*) and how many ways its own fields disagree.
 * The live table and a snapshot's saved one are held to the same shape; the
 * blocks its extents name are ixfs_fsck_scan_extents's to judge. */
static uint32_t fsck_inode_shape(const struct ixfs_inode *in, uint8_t *cls)
{
    uint16_t type = in->i_mode & IXFS_S_TYPEMASK;
    uint32_t errors = 0;

    if (ixfs_inode_is_free(in)) {
        /* Every path that frees an inode zeroes all of it: a zero mode over
         * anything else is damage, and its extents may still be a file's. */
        *cls = fsck_all_zero(in, (uint32_t)sizeof(*in)) ? FSCK_INO_FREE : FSCK_INO_BAD;
        return *cls == FSCK_INO_BAD;
    }
    *cls = type == IXFS_S_FILE ? FSCK_INO_FILE : type == IXFS_S_DIR ? FSCK_INO_DIR : FSCK_INO_BAD;
    /* Nothing writes an overflow extent block (an inode out of inline extents
     * refuses the block), so one is damage, and its blocks would be unseen by
     * every pass. Inline bytes are a file's, fit in the inode and own no
     * block (no extent, i_blocks 0): an inline flag set over an extent map
     * cannot hide its blocks. */
    if ((in->i_extent_flags & IXFS_EXTENT_OVERFLOW) || in->i_extent_block != 0 ||
        ((in->i_extent_flags & IXFS_INLINE) &&
         (type != IXFS_S_FILE || in->i_size > IXFS_INLINE_MAX || in->i_extent_count != 0 || in->i_blocks != 0)))
        *cls = FSCK_INO_BAD;
    if (*cls == FSCK_INO_BAD)
        errors++;
    /* An extent map covers exactly i_blocks logical blocks, as every write
     * keeps it (one inode, one write): any other map is one the file
     * operations refuse to free or remap (ixfs_extent_map_sane). */
    if (!(in->i_extent_flags & IXFS_INLINE) && fsck_extent_span(in) != in->i_blocks)
        errors++;
    return errors;
}

/* Claim an inode's blocks, charged before they are walked. */
static uint32_t fsck_claim(struct fsck_scan *s, const struct ixfs_inode *in, int count_cross)
{
    uint32_t ei, ne = (in->i_extent_flags & IXFS_INLINE) ? 0 : ixfs_extent_count_clamped(in);
    uint64_t n = 0;

    for (ei = 0; ei < ne; ei++)
        if (in->i_extents[ei].e_start != 0)
            n += in->i_extents[ei].e_count;
    if (!fsck_spend(s, n))
        return 0;
    return ixfs_fsck_scan_extents(in, s->expected, s->refc, s->total_blocks, s->data_start, count_cross,
                                  s->mount, &s->r->cross_links);
}

/* Pass 3: the inode table, a block at a time. Each inode is classified once
 * here, so the folder walk never reads an inode it names; a table block that
 * cannot be read, or reads two ways, leaves its inodes unknown (BAD) and the
 * evidence incomplete. */
static void fsck_scan_inodes(struct fsck_scan *s)
{
    struct ixfs_fsck_report *r = s->r;
    struct ixfs_inode in;
    uint32_t bi, k;

    for (bi = 0; bi < s->vol->sb.s_inode_blocks; bi++) {
        uint32_t first = bi * (uint32_t)IXFS_INODES_PER_BLOCK;

        if (first >= s->total_inodes || fsck_decided(s))
            break;
        if (fsck_read_table(s, s->vol->sb.s_inode_start + bi, s->buf) != 0) {
            r->incomplete = 1;
            for (k = 0; k < IXFS_INODES_PER_BLOCK && first + k < s->total_inodes; k++)
                s->cls[first + k] = FSCK_INO_BAD;
            continue;
        }
        for (k = 0; k < IXFS_INODES_PER_BLOCK && first + k < s->total_inodes; k++) {
            uint32_t ino = first + k;

            fsck_copy(&in, s->buf + k * sizeof(in), (uint32_t)sizeof(in));
            if (ino == IXFS_INODE_FREE) {
                s->cls[ino] = FSCK_INO_FREE;        /* inode 0 is reserved */
                continue;
            }
            r->inode_errors += fsck_inode_shape(&in, &s->cls[ino]);
            if (fsck_decided(s))
                return;
            if (ixfs_inode_is_free(&in))
                continue;
            if (s->cls[ino] == FSCK_INO_DIR) {
                uint64_t entries = in.i_size / sizeof(struct ixfs_dir_entry);

                s->ndirs++;
                if (entries > s->max_entries)
                    s->max_entries = entries < s->total_inodes ? (uint32_t)entries : s->total_inodes;
            }
            r->inode_errors += fsck_claim(s, &in, 1 /*detect cross-links*/);
        }
    }
}

/* Pass 4: each active snapshot's saved inode table (legitimate sharing).
 * Whatever of a snapshot cannot be followed (a count unlike the table, a
 * saved table of a length or place none can have, which is not read, a saved
 * inode damaged or with a bad extent) is counted: the blocks it owns are
 * then not all known. */
static void fsck_scan_snapshots(struct fsck_scan *s)
{
    struct ixfs_volume *vol = s->vol;
    struct ixfs_fsck_report *r = s->r;
    struct ixfs_inode in;
    uint32_t si, active = 0, bad;
    uint8_t cls;

    for (si = 0; si < IXFS_MAX_SNAPSHOTS; si++) {
        struct ixfs_snapshot_entry *se = &vol->snapshots[si];
        uint32_t root = se->se_root_block;
        uint32_t nblk = se->se_inode_blocks;
        uint32_t bi, k;

        if (se->se_flags == 0)
            continue;               /* inactive snapshot slot */
        active++;
        /* No saved table is empty or longer than the live one. */
        if (nblk == 0 || nblk > vol->sb.s_inode_blocks || root < s->data_start ||
            (uint64_t)root + nblk > s->total_blocks) {
            r->snapshot_errors++;
            continue;
        }
        /* The snapshot's saved inode table is also metadata; protect it. */
        for (bi = 0; bi < nblk; bi++) {
            uint32_t mb = root + bi;
            if (!fsck_bit_test(s->expected, mb)) {
                fsck_bit_set(s->expected, mb);
                if (s->refc && s->refc[mb] < 255)
                    s->refc[mb]++;
            }
        }
        /* Walk each saved inode's extents so snapshot-referenced data blocks
         * are counted (and therefore never freed). */
        for (bi = 0; bi < nblk; bi++) {
            if (fsck_read_checked(s, root + bi, s->buf) != 0) {
                r->incomplete = 1;
                continue;
            }
            for (k = 0; k < IXFS_INODES_PER_BLOCK; k++) {
                fsck_copy(&in, s->buf + k * sizeof(in), (uint32_t)sizeof(in));
                if (bi == 0 && k == IXFS_INODE_FREE)
                    continue;       /* inode 0 is reserved */
                bad = fsck_inode_shape(&in, &cls);
                if (!ixfs_inode_is_free(&in))
                    bad += fsck_claim(s, &in, 0 /*no cross-link flag*/);
                if (bad != 0 && r->snapshot_errors != 0xFFFFFFFFu)
                    r->snapshot_errors++;
                if (fsck_decided(s))
                    return;
            }
        }
    }
    if (active != vol->sb.s_snapshot_count)
        r->snapshot_errors++;
}

/* An entry naming an inode the table holds free: what a crash between a
 * create's two writes leaves. The entry stays, and the allocator never hands
 * its inode out while the volume is mounted. */
static void fsck_withhold(struct fsck_scan *s, uint32_t ino)
{
    s->r->bad_dirents++;
    if (ixfs_inode_withheld(s->vol, ino))
        return;
    if (s->vol->nwithheld >= IXFS_MAX_WITHHELD) {
        s->withheld_full = 1;
        return;
    }
    s->vol->withheld[s->vol->nwithheld++] = ino;
}

/* In-place heapsort: a folder may hold many names, and the kernel has no
 * shared sort. */
static void fsck_sift(uint64_t *a, uint32_t root, uint32_t n)
{
    for (;;) {
        uint32_t child = 2u * root + 1u;
        uint64_t t;

        if (child >= n)
            return;
        if (child + 1u < n && a[child + 1u] > a[child])
            child++;
        if (a[root] >= a[child])
            return;
        t = a[root];
        a[root] = a[child];
        a[child] = t;
        root = child;
    }
}

static void fsck_sort_u64(uint64_t *a, uint32_t n)
{
    uint32_t i;

    if (n < 2u)
        return;
    for (i = n / 2u; i-- > 0;)
        fsck_sift(a, i, n);
    for (i = n - 1u; i > 0; i--) {
        uint64_t t = a[0];
        a[0] = a[i];
        a[i] = t;
        fsck_sift(a, 0, i);
    }
}

/* Two names alike as lookup folds them (ixfs_fnv1a, ixfs_strcmp) in one
 * folder: lookup answers one, unlink may remove the other. The folder's name
 * hashes are sorted, the names of a run of equal hashes are read back (in
 * listing order, so a block they share is read once) and every pair compared
 * (two names alike need not sort next to each other: "liquid" shares a hash
 * with "costarring"). A run longer than FSCK_MAX_ALIKE is no workload a real
 * folder has, and is not compared: the check is incomplete. */
static void fsck_alike_names(struct fsck_scan *s, const struct ixfs_inode *dir, uint32_t n)
{
    const uint32_t per = (uint32_t)IXFS_DIRENTS_PER_BLOCK;
    uint32_t g = 0;

    fsck_sort_u64(s->names, n);
    while (g < n) {
        uint32_t end = g + 1u, have = 0xFFFFFFFFu, i, j;

        while (end < n && (s->names[end] >> 32) == (s->names[g] >> 32))
            end++;
        if (end - g > FSCK_MAX_ALIKE) {
            s->r->incomplete = 1;
            return;
        }
        for (i = g; end - g > 1u && i < end; i++) {
            uint32_t e = (uint32_t)s->names[i];
            const struct ixfs_dir_entry *de = (const struct ixfs_dir_entry *)s->buf + e % per;
            char *name = s->alike + (i - g) * (uint32_t)IXFS_MAX_NAME;

            if (have != e / per) {
                have = e / per;
                if (fsck_read_checked(s, ixfs_get_block(s->vol, dir, have), s->buf) != 0) {
                    s->r->incomplete = 1;
                    return;
                }
            }
            if (!ixfs_dirent_name_ok(de)) {
                s->r->incomplete = 1;   /* not the name this block held a moment ago */
                return;
            }
            fsck_copy(name, de->d_name, (uint32_t)IXFS_MAX_NAME);
            for (j = g; j < i; j++)
                if (ixfs_strcmp(s->alike + (j - g) * (uint32_t)IXFS_MAX_NAME, name))
                    s->r->name_errors++;
            if (fsck_decided(s))
                return;
        }
        g = end;
    }
}

/* Blocks a folder maps past its end (listing block `from` on) hold no names
 * either. Run by run, to the last one: a hole, however long, costs one step,
 * and a run after a hole longer than the volume is read like any other. */
static void fsck_dir_tail(struct fsck_scan *s, const struct ixfs_inode *dir, uint32_t from, uint32_t entries,
                          uint32_t *trail, uint32_t *torn)
{
    const uint32_t per = (uint32_t)IXFS_DIRENTS_PER_BLOCK;
    uint32_t i, nx = ixfs_extent_count_clamped(dir);
    uint64_t at = 0, m, end;

    for (i = 0; i < nx; i++, at = end) {
        uint64_t start = dir->i_extents[i].e_start;

        end = at + dir->i_extents[i].e_count;
        if (start == 0)
            continue;
        for (m = at > from ? at : from; m < end; m++) {
            uint64_t blk = start + (m - at);

            if (blk < s->data_start || blk >= s->total_blocks ||
                fsck_read_checked(s, (uint32_t)blk, s->buf) != 0) {
                s->r->incomplete = 1;
                return;
            }
            fsck_trailing(s, s->buf, m * per, entries, trail, torn);
        }
    }
}

/* Pass 5: the folders, from the root, reading the blocks lookup reads: the
 * listing is i_size bytes, and every block of it must be mapped inside the
 * data region and readable, or the walk is incomplete. Each inode may be
 * named once (IXFS has no hard links): a second name is damage, as is a name
 * with no end, an inode number past the table, a folder without exactly one
 * "." naming itself and one ".." naming the folder that named it (the root's
 * naming the root), a listing longer than its i_blocks, or two names alike in
 * a folder. An entry naming an inode the table holds free is a crash's
 * leftover: kept, its inode withheld. */
static void fsck_walk(struct fsck_scan *s)
{
    const uint32_t per = (uint32_t)IXFS_DIRENTS_PER_BLOCK;
    struct ixfs_fsck_report *r = s->r;
    struct ixfs_inode dir;
    uint32_t head = 0, tail = 0, level = 0;

    if ((s->cls[IXFS_ROOT_INODE] & FSCK_INO_TYPE) != FSCK_INO_DIR) {
        r->incomplete = 1;              /* no root folder to walk from */
        return;
    }
    s->cls[IXFS_ROOT_INODE] |= FSCK_INO_NAMED;
    s->queue[tail++] = ((uint64_t)IXFS_ROOT_INODE << 32) | IXFS_ROOT_INODE;

    while (head < tail && !fsck_decided(s)) {
        uint32_t dino, parent;
        uint64_t entries64;
        uint32_t entries, nblocks, b, nnames = 0, ndot = 0, ndotdot = 0, trail = 0, torn = 0;

        /* Each level in inode order, so each inode-table block is read once
         * for all the folders of the level that it holds. */
        if (head == level) {
            fsck_sort_u64(s->queue + head, tail - head);
            level = tail;
        }
        dino = (uint32_t)(s->queue[head] >> 32);
        parent = (uint32_t)s->queue[head];
        head++;
        if (fsck_read_inode(s, dino, &dir) != 0) {
            r->incomplete = 1;
            continue;
        }
        if (dir.i_size % sizeof(struct ixfs_dir_entry) != 0)
            r->name_errors++;           /* the listing ends inside an entry */
        entries64 = dir.i_size / sizeof(struct ixfs_dir_entry);
        if (entries64 > (uint64_t)s->total_blocks * per) {
            r->incomplete = 1;          /* larger than the volume could hold */
            continue;
        }
        entries = (uint32_t)entries64;
        nblocks = (entries + per - 1u) / per;
        if (nblocks > dir.i_blocks)
            r->name_errors++;           /* a listing past the blocks its inode counts */

        for (b = 0; b < nblocks; b++) {
            uint32_t blk = ixfs_get_block(s->vol, &dir, b);
            uint32_t e;

            if (blk < s->data_start || (uint64_t)blk >= s->total_blocks ||
                fsck_read_checked(s, blk, s->buf) != 0) {
                r->incomplete = 1;      /* a hole, a block outside the data, or unreadable */
                break;
            }
            for (e = 0; e < per && b * per + e < entries; e++) {
                const struct ixfs_dir_entry *de = (const struct ixfs_dir_entry *)s->buf + e;
                uint32_t tino = de->d_inode, c;

                if (tino == 0)
                    continue;           /* free slot */
                if (!ixfs_dirent_name_ok(de)) {
                    r->name_errors++;
                    continue;
                }
                if (fsck_dot_name(de)) {
                    /* "." names the folder, ".." the folder that named it. */
                    if (de->d_name[1] == '\0') {
                        if (ndot++ != 0 || tino != dino)
                            r->name_errors++;
                    } else {
                        if (ndotdot++ != 0 || tino != parent)
                            r->name_errors++;
                    }
                    continue;
                }
                if (tino >= s->total_inodes) {
                    r->name_errors++;   /* no inode it could be: damage, not a crash */
                    continue;
                }
                /* Every name lookup can answer is compared, a kept one too. Only
                 * names sharing an inode can outnumber the inodes, and only a
                 * listing that reads longer than it did the table's longest. */
                if (nnames < s->max_entries)
                    s->names[nnames++] = ((uint64_t)ixfs_fnv1a(de->d_name) << 32) | (b * per + e);
                else
                    r->incomplete = 1;
                c = s->cls[tino] & FSCK_INO_TYPE;
                if (c == FSCK_INO_FREE) {
                    fsck_withhold(s, tino);   /* or the allocator would hand it out */
                    continue;
                }
                if (s->cls[tino] & FSCK_INO_NAMED) {
                    r->name_errors++;   /* a second name (the root is named already) */
                    continue;
                }
                s->cls[tino] |= FSCK_INO_NAMED;
                if (c == FSCK_INO_DIR)
                    s->queue[tail++] = ((uint64_t)tino << 32) | dino;
            }
            if (b + 1u == nblocks)
                fsck_trailing(s, s->buf, b * per, entries, &trail, &torn);
        }
        if (b == nblocks) {
            fsck_dir_tail(s, &dir, nblocks, entries, &trail, &torn);
            if (trail == 1u && torn >= s->total_inodes) {
                r->name_errors++;       /* no inode it could be: no create left it */
            } else if (trail == 1u && (s->cls[torn] & FSCK_INO_TYPE) == FSCK_INO_FREE) {
                fsck_withhold(s, torn);     /* a file given this inode would have two names */
            } else if (trail == 1u) {
                struct ixfs_inode t;

                if (fsck_read_inode(s, torn, &t) != 0)
                    r->incomplete = 1;
                else if (!fsck_as_created(&t))
                    r->name_errors++;   /* a populated file's name, past a shortened end */
            }
        }
        if (b == nblocks && (ndot == 0 || ndotdot == 0))
            r->name_errors++;
        if (fsck_decided(s))
            return;
        fsck_alike_names(s, &dir, nnames);
    }

    /* A folder the walk never reached may name inodes the walk then calls
     * unnamed: no writable mount may rest on that, unless it names nothing. */
    if (!r->incomplete && !fsck_decided(s)) {
        uint32_t ino;

        for (ino = 1; ino < s->total_inodes && !fsck_decided(s); ino++)
            if ((s->cls[ino] & FSCK_INO_TYPE) == FSCK_INO_DIR && !(s->cls[ino] & FSCK_INO_NAMED))
                fsck_unnamed_dir(s, ino);
    }
}

/* Free inodes as the allocator and the formatters count them: from inode 2
 * (0 is reserved, 1 is the root). With `full`, a volume's ino_full is built in
 * the same pass: a create reads only the table blocks that hold a free inode. */
static uint32_t fsck_free_inodes(const struct fsck_scan *s, uint8_t *full)
{
    uint32_t ino, n = 0;

    if (full)
        __builtin_memset(full, 0xFF, IXFS_INO_FULL_BYTES);
    for (ino = IXFS_ROOT_INODE + 1u; ino < s->total_inodes; ino++) {
        uint32_t tb = ino / (uint32_t)IXFS_INODES_PER_BLOCK;

        if ((s->cls[ino] & FSCK_INO_TYPE) != FSCK_INO_FREE)
            continue;
        n++;
        if (full && tb / 8u < IXFS_INO_FULL_BYTES)
            full[tb / 8u] &= (uint8_t)~(1u << (tb % 8u));
    }
    return n;
}

/* Mark in the volume's bitmap every block set in `expected`; only a bitmap
 * block that gains a mark is owed to the disk. */
void ixfs_fsck_mark_blocks(struct ixfs_volume *vol, const uint8_t *expected)
{
    uint64_t at, n, total = vol->sb.s_total_blocks;

    for (at = 0; at < total; at += n) {
        n = total - at < IXFS_BLOCKS_PER_GROUP ? total - at : IXFS_BLOCKS_PER_GROUP;
        if (ixfs_fsck_count_unmarked(expected + at / 8u, vol->block_bitmap + at / 8u, n) == 0)
            continue;
        (void)ixfs_fsck_reconcile_bitmap(expected + at / 8u, vol->block_bitmap + at / 8u, (uint32_t)n, 1);
        ixfs_bitmap_touch(vol, (uint32_t)at);
    }
    ixfs_init_groups(vol);
}

/* Mark every block in use that the bitmap calls free, then take both free
 * counts from the bitmap and the table: blocks marked with no owner stay
 * counted as used. 0 when nothing was due or it reached the disk; -1 when a
 * write failed, and the volume then writes nothing more, so the disk keeps a
 * prefix of the repair, which the next mount checks and finishes. */
static int fsck_mark_and_recount(struct fsck_scan *s)
{
    struct ixfs_volume *vol = s->vol;
    uint32_t free_inodes = fsck_free_inodes(s, s->mount ? vol->ino_full : (uint8_t *)0);
    uint32_t unmarked = s->r->unmarked_blocks;
    uint64_t free_blocks;

    if (unmarked != 0)
        ixfs_fsck_mark_blocks(vol, s->expected);
    free_blocks = s->total_blocks - fsck_popcount(vol->block_bitmap, s->total_blocks);
    if (unmarked == 0 && vol->sb.s_free_blocks == free_blocks && vol->sb.s_free_inodes == free_inodes)
        return 0;
    vol->sb.s_free_blocks = free_blocks;
    vol->sb.s_free_inodes = free_inodes;
    if ((unmarked != 0 && ixfs_flush_bitmap(vol) != 0) || ixfs_flush_superblock(vol) != 0 ||
        ixfs_cache_flush(vol) != 0) {
        ixfs_enter_read_only(vol);
        return -1;
    }
    s->r->blocks_repaired = unmarked;
    s->r->repaired = 1;
    return 0;
}

static void fsck_scan_init(struct fsck_scan *s, struct ixfs_volume *vol, struct ixfs_fsck_report *r)
{
    fsck_zero(s, (uint32_t)sizeof(*s));
    s->vol = vol;
    s->r = r;
    s->total_blocks = vol->sb.s_total_blocks;
    s->total_inodes = vol->sb.s_total_inodes;
    s->data_start = vol->sb.s_data_start;
}

/* ============================================================================
 * The mount check.
 * ============================================================================ */

/* What the mount check says of the volume. A listing that failed its checksum
 * is never "clean" or "repaired", writable or not. */
const char *ixfs_mount_check_status(const struct ixfs_fsck_report *report, int rc)
{
    if (rc != 0)
        return "read-only";
    if (report->listing_checksum_errors != 0)
        return "degraded";
    return report->repaired ? "repaired" : "clean";
}

int ixfs_mount_check(struct ixfs_volume *vol, struct ixfs_fsck_report *report)
{
    struct ixfs_fsck_report local;
    struct fsck_scan s;
    uint64_t need;
    int geo;
    int rc = 0;

    if (!report)
        report = &local;
    fsck_zero(report, (uint32_t)sizeof(*report));
    if (!vol)
        return -1;
    if (vol->read_only)
        return 1;                       /* nothing will write it: nothing to protect */
    fsck_scan_init(&s, vol, report);

    /* The budget is decided from counts not yet validated, so compute it in
     * 64 bits; an absurd count is far over it and caught below anyway. */
    need = ixfs_mount_check_scratch(s.total_blocks, s.total_inodes);
    report->scratch_kib = (uint32_t)((need > 0xFFFFFFFFull ? 0xFFFFFFFFull : need) / 1024u);

    /* A check that cannot run is evidence not had: a volume whose layout
     * fails, or whose counts need more scratch than the budget (only an
     * inode count in the millions does: a volume of the largest size with
     * 65536 inodes fits), mounts read-only and says why (todo/answers.md
     * Q170). */
    s.buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    geo = s.buf ? fsck_geometry(&s) : -1;
    s.work_max = ixfs_mount_check_work(s.total_blocks, s.total_inodes);
#ifdef KERNEL_TESTS
    if (vol->test_work_max)
        s.work_max = vol->test_work_max;
#endif
    s.mount = 1;                        /* the superblock is read and judged whatever else is wrong */
    if (geo == 0 && need > IXFS_MOUNT_CHECK_BUDGET)
        klog(LOG_WARN, "ixfs", "IXFS: mount check cannot run: %u blocks and %u inodes need %u KiB, over %u KiB",
             s.total_blocks, (uint64_t)s.total_inodes, (uint64_t)report->scratch_kib,
             (uint64_t)(IXFS_MOUNT_CHECK_BUDGET / 1024u));
    if (geo != 0 || need > IXFS_MOUNT_CHECK_BUDGET || fsck_alloc_scan(&s, 0) != 0) {
        if (!report->structural_corruption)
            report->incomplete = 1;
    } else {
        fsck_mark_metadata(&s);
        fsck_scan_inodes(&s);
        if (!fsck_decided(&s))
            fsck_scan_snapshots(&s);
        if (!fsck_decided(&s)) {
            if (fsck_alloc_walk(&s) == 0)
                fsck_walk(&s);
            else
                report->incomplete = 1;
        }
        report->unmarked_blocks = ixfs_fsck_count_unmarked(s.expected, vol->block_bitmap, s.total_blocks);
    }

    /* What a crash leaves, put right: blocks in use marked, the groups
     * rebuilt and both free counts taken again. Entries naming free inodes,
     * blocks marked but unused and orphans are left; they cost space, never
     * data. Anything the gate does not allow mounts read-only, with a line
     * naming what was found before the check stopped. */
    if (!fsck_gate(&s)) {
        vol->read_only = 1;
        klog(LOG_WARN, "ixfs",
             "IXFS: mount check found damage (inodes %u, shared blocks %u, names %u, bad entries %u, "
             "folder blocks failing or without a checksum %u/%u, snapshots %u%s%s%s): mounted read-only",
             (uint64_t)report->inode_errors, (uint64_t)report->cross_links, (uint64_t)report->name_errors,
             (uint64_t)report->bad_dirents, (uint64_t)report->listing_checksum_errors,
             (uint64_t)report->unverified_blocks, (uint64_t)report->snapshot_errors,
             report->incomplete ? ", unreadable or incomplete" : "",
             report->structural_corruption ? ", layout" : "",
             report->over_budget ? ", more work than a sound volume" : "");
        rc = 1;
        goto out;
    }
    if (fsck_mark_and_recount(&s) != 0) {
        klog(LOG_ERROR, "ixfs", "IXFS: mount repair could not be written: mounted read-only");
        rc = 1;
        goto out;
    }
    if (report->blocks_repaired)
        klog(LOG_WARN, "ixfs", "IXFS: mount check marked %u blocks in use", (uint64_t)report->blocks_repaired);
    if (report->bad_dirents)
        klog(LOG_WARN, "ixfs", "IXFS: %u names have no file behind them: kept, and %u inodes withheld",
             (uint64_t)report->bad_dirents, (uint64_t)vol->nwithheld);

out:
    if (rc == 0 && report->listing_checksum_errors)
        klog(LOG_WARN, "ixfs", "IXFS: %u folder blocks fail their checksum: mounted writable, names not proven",
             (uint64_t)report->listing_checksum_errors);
    klog(LOG_INFO, "ixfs", "IXFS: mount check %s: %u inodes, %u reads, %u KiB scratch",
         ixfs_mount_check_status(report, rc),
         (uint64_t)s.total_inodes, (uint64_t)report->reads, (uint64_t)report->scratch_kib);
    fsck_free_scan(&s);
    return rc;
}

/* ============================================================================
 * ixfs_fsck_volume -- the repair tool.
 * ============================================================================ */

/* The journal, read before any repair. Nothing replays it (Q93), so an
 * interval not yet replayed holds writes the scan cannot see, and leaves the
 * evidence incomplete; a header or entry out of contract is counted. Either
 * stops every repair, and the journal itself is left as it is for the redo
 * journal's recovery. */
static void fsck_check_journal(struct fsck_scan *s)
{
    struct ixfs_fsck_report *r = s->r;
    uint32_t jbase = s->vol->sb.s_journal_start;
    uint32_t jsize = s->vol->sb.s_journal_blocks;
    const struct ixfs_journal_header *jh = (const struct ixfs_journal_header *)s->buf2;
    uint32_t slot, head, guard = 0;

    if (jbase == 0 || jsize < 2u || (uint64_t)jbase + jsize > s->data_start) {
        r->journal_errors++;            /* every volume has one, below its data */
        return;
    }
    s->buf2_ino_blk = 0;
    if (fsck_read(s, jbase, s->buf2) != 0) {
        r->incomplete = 1;
        return;
    }
    switch (ixfs_journal_header_state(jh, jsize)) {
    case IXFS_JH_NONE:
    case IXFS_JH_EMPTY:
        return;                         /* nothing to replay */
    case IXFS_JH_BAD:
        r->journal_errors++;            /* a damaged header, as the mount reads it */
        return;
    default:
        r->incomplete = 1;              /* writes not yet replayed */
        break;
    }
    slot = jh->jh_tail;
    head = jh->jh_head;
    while (slot != head && guard < jsize) {
        const struct ixfs_journal_entry *je = (const struct ixfs_journal_entry *)s->buf;

        if (fsck_read(s, jbase + slot, s->buf) != 0) {
            r->incomplete = 1;
            return;
        }
        if (!ixfs_fsck_journal_entry_valid(je->je_type, je->je_target, je->je_checksum,
                                           je->je_data, 4080, s->total_blocks))
            r->journal_errors++;
        slot++;
        if (slot >= jsize)
            slot = 1;                   /* wrap (slot 0 is the header) */
        guard++;
    }
}

/* The refcount entries the disk keeps: the table holds IXFS_REFCOUNT_BLOCKS
 * blocks of one byte a block, and an entry past them lives only in memory,
 * so the check does not count one there. An entry of 0 or 1 both say "not
 * shared", as copy-on-write reads them (ixfs_cow_block): the allocator sets
 * none, so a table of zeros is sound. Only a snapshot shares a block, and a
 * volume with one is read-only, so no repair writes the table. */
static uint64_t fsck_refc_span(const struct fsck_scan *s)
{
    uint64_t span = (uint64_t)IXFS_REFCOUNT_BLOCKS * IXFS_BLOCK_SIZE;

    if (span > s->vol->refcount_bytes)
        span = s->vol->refcount_bytes;
    return span < s->total_blocks ? span : s->total_blocks;
}


/* Every error the report counts. The counts are 32-bit and some saturate, so
 * the sum is taken in 64 bits: a wrap would read as a clean volume. */
uint64_t ixfs_fsck_error_total(const struct ixfs_fsck_report *r)
{
    return (uint64_t)r->superblock_errors + r->inode_errors + r->bitmap_mismatches + r->free_count_errors +
           r->orphan_inodes + r->bad_dirents + r->cross_links + r->refcount_mismatches + r->journal_errors +
           r->data_checksum_errors + r->name_errors + r->listing_checksum_errors + r->unverified_blocks +
           r->snapshot_errors + r->unverified_data + r->unreadable_data;
}

/* The errors a repair run leaves. It only marks blocks in use and recounts
 * free space; every other class stays as it was. blocks_repaired <=
 * bitmap_mismatches by construction, so nothing underflows. */
uint64_t ixfs_fsck_unrepaired(const struct ixfs_fsck_report *r)
{
    return ixfs_fsck_error_total(r) - r->free_count_errors - r->blocks_repaired;
}

int ixfs_fsck_volume(struct ixfs_volume *vol, int fix,
                     struct ixfs_fsck_report *report)
{
    struct ixfs_fsck_report local;
    struct fsck_scan s;
    int repair_ok = 0;
    int repair_failed = 0;
    int rc = 0;
    uint64_t errors = 0;           /* a sum of 32-bit counts: never wraps to 0 */
    uint32_t ino;
    uint64_t b;

    if (!report)
        report = &local;
    fsck_zero(report, (uint32_t)sizeof(*report));

    if (!vol || !vol->in_use)
        return -1;
    fsck_scan_init(&s, vol, report);

    klog(LOG_INFO, "fsck", "IXFS fsck starting (%s mode)",
         fix ? "repair" : "read-only");

    /* Read-only volumes (legacy v1) cannot be repaired; force check-only. */
    if (vol->read_only) {
        report->read_only = 1;
        if (fix) {
            klog(LOG_WARN, "fsck",
                 "volume is read-only; downgrading to check-only");
            fix = 0;
        }
    }

    /* A table the mount could not load whole, or a write that failed,
     * leaves memory unlike the disk: the scan cannot call the volume clean. */
    if (vol->tables_incomplete) {
        report->incomplete = 1;
        klog(LOG_WARN, "fsck", "the volume's tables are not the disk's (a load or a write failed); "
             "nothing can be proven clean");
    }

    /* Cache coherence: flush dirty cached blocks so the on-disk image
     * reflects current state, then scan the disk. A flush that fails leaves
     * the disk older than the volume (a listing naming a new file may not be
     * there), so the scan's evidence is incomplete and nothing is repaired. */
    if (ixfs_cache_flush(vol) != 0) {
        report->incomplete = 1;
        klog(LOG_WARN, "fsck", "cache flush failed before scan; nothing will be repaired");
    }

    s.buf = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    if (!s.buf) {
        klog(LOG_ERROR, "fsck", "out of memory for scratch buffers");
        rc = -1;
        goto done;
    }

    /* ---- Pass 1: superblock and layout ---- */
    if (fsck_geometry(&s) != 0) {
        rc = -1;
        goto done;
    }
    if (fsck_alloc_scan(&s, 1) != 0) {
        rc = -1;
        goto done;
    }

    /* ---- Passes 2-5: metadata, inode table, snapshots, folders ---- */
    fsck_mark_metadata(&s);
    fsck_scan_inodes(&s);
    fsck_scan_snapshots(&s);
    if (fsck_alloc_walk(&s) != 0) {
        rc = -1;
        goto done;
    }
    fsck_walk(&s);
    report->unmarked_blocks = ixfs_fsck_count_unmarked(s.expected, vol->block_bitmap, s.total_blocks);

    fsck_check_journal(&s);

    /* ---- Data-block checksums (delegated to scrub), read before any write
     * so the report describes the disk as found. A file block that cannot be
     * read, is unlike its checksum or has none is an error the repair leaves,
     * and no reason to refuse one, here as in the mount check, which reads no
     * file data: the inode that maps a block is what proves it in use, and
     * marking it only keeps it from being handed out. A power cut in the
     * middle of a write leaves such a sector. Folder and snapshot blocks are
     * evidence, and the walk has read them. ---- */
    {
        struct ixfs_scrub_result scrub;

        if (ixfs_scrub_blocks(vol, s.expected, &scrub) != 0) {
            report->incomplete = 1;
            klog(LOG_WARN, "fsck", "data-checksum scrub did not complete; result untrustworthy");
        }
        report->data_checksum_errors = scrub.corrupted;
        report->unreadable_data = scrub.unreadable;
        /* Folder blocks the walk already counted are in unverified_blocks. */
        report->unverified_data = scrub.unverified > report->unverified_blocks ?
                                  scrub.unverified - report->unverified_blocks : 0;
    }

    /* ---- Pass 6: what looks unused is reported, never freed ---- */
    for (ino = IXFS_ROOT_INODE + 1u; ino < s.total_inodes; ino++)
        if ((s.cls[ino] & FSCK_INO_TYPE) != FSCK_INO_FREE && !(s.cls[ino] & FSCK_INO_NAMED))
            report->orphan_inodes++;
    report->bitmap_mismatches = ixfs_fsck_reconcile_bitmap(s.expected, vol->block_bitmap,
                                                           (uint32_t)s.total_blocks, 0);
    if (vol->sb.s_free_blocks != s.total_blocks - fsck_popcount(vol->block_bitmap, s.total_blocks))
        report->free_count_errors++;
    if (vol->sb.s_free_inodes != fsck_free_inodes(&s, (uint8_t *)0))
        report->free_count_errors++;
    for (b = s.data_start; vol->refcount_table && b < fsck_refc_span(&s); b++)
        if (s.refc[b] != 0 && (vol->refcount_table[b] > 1u ? vol->refcount_table[b] : 1u) != s.refc[b])
            report->refcount_mismatches++;   /* a free block's entry means nothing */

    /* ---- Pass 7: the repairs, each of which only adds ---- */
    repair_ok = fix && fsck_gate(&s);
    if (repair_ok && fsck_mark_and_recount(&s) != 0)
        repair_failed = 1;
    if (repair_failed)
        klog(LOG_ERROR, "fsck", "IXFS: a repair write failed: the volume is now read-only");

done:
    fsck_free_scan(&s);

    if (rc != 0 && report->structural_corruption == 0)
        return rc;                      /* allocation / no-volume failure */

    errors = ixfs_fsck_error_total(report);

    report->repair_refused = fix && errors != 0 && !repair_ok;

    klog(LOG_INFO, "fsck",
         "IXFS fsck done: %u errors (orphans=%u bad-dirents=%u cross=%u "
         "names=%u bitmap=%u journal=%u) -- %s",
         (uint64_t)errors, (uint64_t)report->orphan_inodes,
         (uint64_t)report->bad_dirents, (uint64_t)report->cross_links,
         (uint64_t)report->name_errors,
         (uint64_t)report->bitmap_mismatches, (uint64_t)report->journal_errors,
         report->structural_corruption ? "STRUCTURAL CORRUPTION" :
         report->incomplete ? "incomplete: nothing repaired" :
         (errors == 0 ? "clean" :
          !fix ? "errors remain" :
          report->repair_refused ? "repair refused: evidence not proven, nothing written" :
          repair_failed ? "repair failed: errors remain" :
          ixfs_fsck_unrepaired(report) ? "partly repaired: errors remain" : "repaired"));

    /* Return contract (mirrors fat32_fsck):
     *   0  = consistent (clean, or fully repaired with every write OK).
     *   -1 = untrustworthy: structural corruption, incomplete evidence, a
     *        torn repair write, or check-only mode that found errors. */
    if (report->structural_corruption || report->incomplete ||
        (fix && repair_failed))
        return -1;
    if (!fix && errors > 0)
        return -1;
    if (fix) {
        if (ixfs_fsck_unrepaired(report) > 0)
            return -1;
    }
    return 0;
}

/* ============================================================================
 * Public entry: fsck the active volume.
 * ============================================================================ */

int ixfs_fsck(int fix, struct ixfs_fsck_report *report)
{
    struct ixfs_volume *vol = ixfs_get_active_volume();
    int rc;

    if (!vol)
        return -1;
    ixfs_vol_lock(vol);     /* the repair writes the tables the volume's users share */
    rc = ixfs_fsck_volume(vol, fix, report);
    ixfs_vol_unlock(vol);
    return rc;
}
