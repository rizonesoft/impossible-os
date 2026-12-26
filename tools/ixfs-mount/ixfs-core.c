/* ============================================================================
 * ixfs-core.c -- Shared IXFS parser for host tools
 *
 * It reads and never writes: a change to a volume belongs in its journal, which
 * only the kernel keeps.
 *
 * Ported from kernel: ixfs_core.c, ixfs_inode.c, ixfs_extent.c, ixfs_ops.c
 * No kernel dependencies -- uses <stdint.h>, <stdio.h>, <stdlib.h>, <string.h>.
 * ============================================================================ */

#define _POSIX_C_SOURCE 200809L
#include "ixfs-core.h"
#include "ixfs-disk.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* --- Disk I/O --- */

/* A block outside the partition is another's, or nothing. */
static int in_partition(const ixfs_disk_ctx_t *disk, uint32_t block)
{
    return block < disk->part_size / IXFS_BLOCK_SIZE;
}

#define RUN_BLOCKS 16u  /* one request; the kernel's IXFS_IO_BLOCKS */
_Static_assert(RUN_BLOCKS * IXFS_BLOCK_SIZE <= DISK_READ_DEVICE_MAX, "a run is one request of the device");

/* LEN bytes from the start of BLOCK, once and no byte beside them, so a bad sector behind a short structure
 * takes nothing away. DEVICE: past the system's cache, which would give the same wrong bytes again. */
static int read_once(ixfs_disk_ctx_t *disk, uint32_t block, size_t len, void *buf, int device)
{
    for (size_t at = 0; at < len; at += RUN_BLOCKS * IXFS_BLOCK_SIZE, block += RUN_BLOCKS) {
        const size_t n = len - at < RUN_BLOCKS * IXFS_BLOCK_SIZE ? len - at : RUN_BLOCKS * IXFS_BLOCK_SIZE;
        const uint64_t from = (uint64_t)block * IXFS_BLOCK_SIZE;

        if (!in_partition(disk, block + (uint32_t)((n - 1u) / IXFS_BLOCK_SIZE)) ||
            (device ? disk_read_device(disk, from, n, (uint8_t *)buf + at)
                    : disk_read(disk, from, n, (uint8_t *)buf + at)) != 0)
            return -1;
    }
    return 0;
}

/* --- Volume operations --- */

/* CRC32C (Castagnoli), as the kernel's ixfs_crc32c. ixfs_open() fills the table with its
 * first sum, before a mount has a second thread. */
static uint32_t crc32c(const void *data, uint32_t len)
{
    static uint32_t table[256];
    const uint8_t *p = data;
    uint32_t crc = 0xFFFFFFFFu;

    for (uint32_t i = 0; table[255] == 0 && i < 256; i++) {
        uint32_t c = i;

        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0x82F63B78u & (0u - (c & 1u)));
        table[i] = c;
    }
    while (len--)
        crc = (crc >> 8) ^ table[(crc ^ *p++) & 0xFFu];
    return ~crc;
}

/* Version 3: whether a block read from its place is the one last written there.
 * Every block a file, a folder or an inode may be in has a checksum; 0 stands
 * for none, or for one that lies in a damaged part of the table. The superblock,
 * the table and the journal are not covered: the code that proves them reads
 * them, and nothing else is read from there. */
static uint32_t block_sum(const ixfs_vol_t *vol, uint32_t block)
{
    const struct ixfs_superblock *sb = &vol->sb;

    if (!vol->sums || !ixfs_block_has_checksum(sb, block) || block / IXFS_CSUMS_PER_BLOCK >= sb->s_checksum_blocks)
        return 0;
    return vol->sums[block];
}

#define READS_MAX 4     /* times what fails its own proof is read before it is damage; the kernel's IXFS_READS_MAX */

typedef int (*proof_fn)(const ixfs_vol_t *vol, uint32_t block, void *buf, void *arg);

/* Every read of the volume, and the only caller of read_once, as the kernel's ixfs_read_proved: a read can
 * fail, go wrong or give what stood there before, once, with the disk sound. So it is made again, at most
 * READS_MAX times, until PROOF takes it; each after the first, and with DEVICE that one too, is asked of
 * the device. A block the last transaction holds is that copy. */
static int read_proved(const ixfs_vol_t *vol, uint32_t block, size_t len, void *buf, int device, proof_fn proof,
                       void *arg)
{
    const struct ixfs_journal_desc *d = (const struct ixfs_journal_desc *)vol->txn;

    for (uint32_t i = 0; i < vol->txn_count; i++)
        if (d->jd_target[i].jt_block == block) {
            memcpy(buf, vol->txn + (size_t)(i + 1u) * IXFS_BLOCK_SIZE, len);
            return proof(vol, block, buf, arg) || proof(vol, block, buf, arg) ? 0 : -1;     /* two reads gave it */
        }
    for (int reads = 0; reads < READS_MAX; reads++)
        if (read_once(vol->disk, block, len, buf, device || reads > 0) == 0 && proof(vol, block, buf, arg))
            return 0;
    return -1;
}

/* The last word of a read that met IXFS_SUM_OF_SEALED. */
struct seal {
    uint32_t word;
    int      have;
};

static int proof_sum(const ixfs_vol_t *vol, uint32_t block, void *buf, void *arg)
{
    struct seal *s = arg;
    uint32_t crc, word;
    int same;

    if (vol->sb.s_version < 3u)
        return 1;                       /* an older version has none to meet */
    crc = crc32c(buf, IXFS_BLOCK_SIZE);
    if (block_sum(vol, block) != (crc ? crc : 1u))
        return 0;
    if (crc != IXFS_SUM_OF_SEALED)
        return 1;
    memcpy(&word, (const uint8_t *)buf + IXFS_BLOCK_SIZE - sizeof(word), sizeof(word));
    same = s->have && s->word == word;
    s->word = word;
    s->have = 1;
    return same;
}

int ixfs_read_block(const ixfs_vol_t *vol, uint32_t block, void *buf)
{
    struct seal s = { .have = 0 };

    if (block >= vol->sb.s_total_blocks || (vol->sb.s_version >= 3u && block_sum(vol, block) == 0))
        return -1;                      /* no read could prove a block whose sum is not known */
    return read_proved(vol, block, IXFS_BLOCK_SIZE, buf, 0, proof_sum, &s);
}

/* Version 3: s_checksum covers all 512 bytes, itself taken as 0. */
/* Before version 3 the sum covers the fields up to the snapshot's (ixfs_superblock_crc). A version 3
 * whose version is damaged fails it, and is not read as an older one, without its journal. */
static int sb_sound(const struct ixfs_superblock *sb)
{
    struct ixfs_superblock s = *sb;

    if (sb->s_version < 3u)
        return crc32c(sb, offsetof(struct ixfs_superblock, s_snapshot_start)) == sb->s_checksum;

    s.s_checksum = 0;
    return crc32c(&s, sizeof(s)) == sb->s_checksum;
}

/* The read before gave the same. */
struct again {
    uint8_t last[512];
    int     have;
};
_Static_assert(sizeof(struct ixfs_superblock) == 512 && sizeof(struct ixfs_journal_record) == 512,
               "read_head reads all of either");

static int proof_again(const ixfs_vol_t *vol, uint32_t block, void *buf, void *arg)
{
    struct again *a = arg;

    (void)vol;
    (void)block;
    if (a->have && memcmp(a->last, buf, sizeof(a->last)) == 0)
        return 1;
    memcpy(a->last, buf, sizeof(a->last));
    a->have = 1;
    return 0;
}

/* The superblock or a commit record, which nothing else can vouch for: two reads in a row of the device
 * agree. One that gives what the block held before would hide the last commit. */
static int read_head(const ixfs_vol_t *vol, uint32_t block, void *buf)
{
    struct again a = { .have = 0 };

    return read_proved(vol, block, sizeof(a.last), buf, 1, proof_again, &a);
}

/* A transaction as the journal records it. With HELD, for one that is used, the read before gave the same, every
 * byte: any two blocks that end in their own CRC32C have the same sum, so the sums alone do not tell a read of what
 * the journal held before. */
struct txn_read {
    const struct ixfs_journal_record *rec;
    uint8_t                          *held;
    int                               have;
};

static int proof_transaction(const ixfs_vol_t *vol, uint32_t block, void *buf, void *arg)
{
    struct txn_read *t = arg;
    const size_t len = (size_t)(t->rec->jr_count + 1u) * IXFS_BLOCK_SIZE;

    (void)block;
    if (!ixfs_transaction_sound(&vol->sb, t->rec, buf, crc32c))
        return 0;
    if (!t->held || (t->have && memcmp(t->held, buf, len) == 0))
        return 1;
    memcpy(t->held, buf, len);
    t->have = 1;
    return 0;
}

/* Whether a commit may be in the damaged journal alone. REC is the record of the waiting area, or null. */
static int commit_waits(const ixfs_vol_t *vol, const struct ixfs_journal_record *rec)
{
    const int waits = ixfs_record_waits(&vol->sb, rec, crc32c);
    struct ixfs_journal_desc desc = {0};

    if (waits >= 0)
        return waits;
    return ixfs_desc_waits(&vol->sb, read_head(vol, ixfs_journal_area(&vol->sb, ixfs_waiting_area(&vol->sb)) + 1u,
                                               &desc) == 0 ? &desc : NULL);
}

/* Load the last recorded transaction while it is owed, by the kernel's rules (ixfs_disk.h): in its places it is
 * read from there, so that a block which is damaged there shows. 0 when none is owed or it is loaded, 1 when the
 * journal is damaged and no commit waits in it, -1 when one may: then nothing of it is used. */
static int load_last_transaction(ixfs_vol_t *vol)
{
    const uint32_t first = ixfs_waiting_area(&vol->sb);
    struct ixfs_journal_record rec[2];
    const struct ixfs_journal_record *last;
    struct txn_read t = {0};
    size_t len;
    uint8_t *mem;
    int owed, rc;

    for (uint32_t i = 0; i < 2u; i++)       /* the area a commit may wait in first: its record decides */
        if (read_head(vol, ixfs_journal_area(&vol->sb, first ^ i), &rec[first ^ i]) != 0)
            return commit_waits(vol, i ? &rec[first] : NULL) ? -1 : 1;
    if (ixfs_journal_last(&vol->sb, rec, crc32c, &last) != 0)
        return commit_waits(vol, &rec[first]) ? -1 : 1;
    if (!last)
        return 0;
    len = (size_t)(last->jr_count + 1u) * IXFS_BLOCK_SIZE;
    owed = last->jr_seq != vol->sb.s_journal_seq;
    mem = malloc(len);
    t.held = owed ? malloc(len) : NULL;
    rc = !mem || (owed && !t.held) ? -1 : 0;
    t.rec = last;
    if (rc == 0 && read_proved(vol, ixfs_journal_area(&vol->sb, last->jr_seq) + 1u, len, mem, 1, proof_transaction,
                               &t) != 0)
        rc = commit_waits(vol, &rec[first]) ? -1 : 1;
    free(t.held);
    if (rc != 0 || !owed) {
        free(mem);
        return rc;
    }
    vol->txn = mem;
    vol->txn_count = last->jr_count;
    memcpy(&vol->sb, mem + (size_t)last->jr_count * IXFS_BLOCK_SIZE, sizeof(vol->sb));
    return 0;
}

/* A load of the checksum table: what is known of each of its blocks. */
struct table_load {
    uint32_t *own;              /* each block's sum */
    uint8_t  *asked, *whole;    /* requests that took it in, READS_MAX at most; reads in a row that gave
                                 * the same and met its sum */
    uint8_t  *failed;           /* requests for it that gave nothing, since it last came whole */
    uint32_t  need;             /* so many of them settle a block */
};

/* Take block BI of the table from ENTRIES when it meets its own sum. */
static void table_take(ixfs_vol_t *vol, struct table_load *t, uint32_t bi, uint32_t *entries)
{
    const uint32_t stored = entries[IXFS_CSUMS_PER_BLOCK];

    entries[IXFS_CSUMS_PER_BLOCK] = bi;
    if (crc32c(entries, IXFS_BLOCK_SIZE) != stored)
        return;
    t->failed[bi] = 0;
    if (t->whole[bi] && t->own[bi] == stored) {     /* the entries are there */
        t->whole[bi]++;
        return;
    }
    t->whole[bi] = 1;
    t->own[bi] = stored;
    memcpy(vol->sums + (size_t)bi * IXFS_CSUMS_PER_BLOCK, entries, IXFS_CSUMS_PER_BLOCK * sizeof(uint32_t));
}

/* As the kernel's ixfs_table_span and ixfs_table_turn; what was asked for before is asked of the device. */
static uint32_t table_span(const struct table_load *t, uint32_t bi)
{
    if (t->asked[bi] >= READS_MAX || t->whole[bi] >= t->need)
        return 0;
    return RUN_BLOCKS >> (2 * (t->failed[bi] < 2 ? t->failed[bi] : 2));
}

static int table_turn(ixfs_vol_t *vol, struct table_load *t, uint32_t *run)
{
    const uint32_t blocks = vol->sb.s_checksum_blocks;
    int requests = 0;

    for (uint32_t bi = 0, n; bi < blocks; bi += n ? n : 1u) {
        const uint32_t span = table_span(t, bi);
        int device = 0;

        for (n = 0; n < span && bi + n < blocks && table_span(t, bi + n) == span; n++)
            device |= t->asked[bi + n]++;
        if (n == 0)
            continue;
        requests++;
        if (read_once(vol->disk, vol->sb.s_checksum_start + bi, (size_t)n * IXFS_BLOCK_SIZE, run, device) != 0) {
            for (uint32_t i = 0; i < n; i++)
                t->failed[bi + i]++;
            continue;
        }
        for (uint32_t i = 0; i < n; i++)
            table_take(vol, t, bi + i, run + (size_t)i * (IXFS_BLOCK_SIZE / sizeof(uint32_t)));
    }
    return requests;
}

/* Load the checksum table, the last transaction's copy where it has one. -1
 * when part of it is damaged: the blocks that part covers then do not read. 1
 * when every part is whole but one is older than the superblock: which one
 * cannot be told, so what reads may be older than what was last saved. */
static int load_checksums(ixfs_vol_t *vol)
{
    const struct ixfs_journal_desc *d = (const struct ixfs_journal_desc *)vol->txn;
    const uint32_t blocks = vol->sb.s_checksum_blocks;
    struct table_load t = { .own = calloc(blocks, sizeof(uint32_t)), .asked = calloc(blocks, 1),
                            .whole = calloc(blocks, 1), .failed = calloc(blocks, 1) };
    uint32_t *run = malloc(RUN_BLOCKS * IXFS_BLOCK_SIZE);
    int rc = -1, requests, met;

    vol->sums = calloc((size_t)blocks * IXFS_CSUMS_PER_BLOCK, sizeof(uint32_t));
    if (t.own && t.asked && t.whole && t.failed && run && vol->sums) {
        for (uint32_t i = 0; i < vol->txn_count; i++) {
            const uint32_t bi = d->jd_target[i].jt_block - vol->sb.s_checksum_start;

            if (bi >= blocks)
                continue;
            t.asked[bi] = READS_MAX;    /* never from its place */
            memcpy(run, vol->txn + (size_t)(i + 1u) * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE);
            table_take(vol, &t, bi, run);
            t.whole[bi] = t.whole[bi] ? READS_MAX : 0;      /* the journal vouches for it */
        }
        t.need = 1;
        do {
            int lost = 0;

            requests = table_turn(vol, &t, run);
            for (uint32_t i = 0; i < blocks; i++)
                lost |= !t.whole[i] && t.asked[i] >= READS_MAX;
            rc = memchr(t.whole, 0, blocks) ? -1 : 1;
            met = rc == 1 && crc32c(t.own, blocks * (uint32_t)sizeof(uint32_t)) == vol->sb.s_table_crc;
            t.need = rc == 1 ? READS_MAX + 1u : lost ? 2u : 1u;
        } while (requests != 0 && !met);
        for (uint32_t i = 0; !met && i < blocks; i++)
            if (t.whole[i] == 1) {      /* read whole once, and then not again: as the kernel, it is lost */
                memset(vol->sums + (size_t)i * IXFS_CSUMS_PER_BLOCK, 0, IXFS_CSUMS_PER_BLOCK * sizeof(uint32_t));
                rc = -1;
            }
        if (met)
            rc = 0;
    }
    free(t.own);
    free(t.asked);
    free(t.whole);
    free(t.failed);
    free(run);
    return rc;
}

/* Whether the root is a folder that opens with its own entry, the kernel's rule for C: (ixfs_root_lists). One that is
 * cut to nothing would show an empty volume where the files still are. A block of it that does not read fails the
 * listing, which gives the names behind it, so it does not keep the volume shut. */
static int root_lists(ixfs_vol_t *vol, const struct ixfs_inode *root)
{
    uint8_t block[IXFS_BLOCK_SIZE];
    const struct ixfs_dir_entry *self = (const struct ixfs_dir_entry *)block;
    const uint32_t first = ixfs_extent_lookup(root, 0);

    if ((root->i_mode & IXFS_S_TYPEMASK) != IXFS_S_DIR || root->i_size / sizeof(*self) < 2u || first == 0)
        return 0;
    return ixfs_read_block(vol, first, block) != 0 ||
           (self->d_inode == IXFS_ROOT_INODE && self->d_name[0] == '.' && self->d_name[1] == '\0');
}

ixfs_vol_t *ixfs_open(ixfs_disk_ctx_t *disk)
{
    ixfs_vol_t *vol;
    struct ixfs_inode root;

    vol = calloc(1, sizeof(ixfs_vol_t));
    if (!vol)
        return NULL;
    vol->disk = disk;
    if (read_head(vol, 0, &vol->sb) != 0) {
        fprintf(stderr, "ixfs: failed to read superblock\n");
        free(vol);
        return NULL;
    }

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

    if (!sb_sound(&vol->sb) ||
        !ixfs_layout_sound(&vol->sb, disk->part_size / IXFS_BLOCK_SIZE)) {
        fprintf(stderr, "ixfs: the superblock is damaged: nothing says where the files are\n");
        free(vol);
        return NULL;
    }
    if (vol->sb.s_version >= 3u) {
        const int journal = load_last_transaction(vol);
        int sums;

        if (journal < 0) {
            fprintf(stderr, "ixfs: the journal is damaged, and a commit may be in it alone: the volume is not read\n");
            ixfs_close(vol);
            return NULL;
        }
        sums = load_checksums(vol);
        if (journal != 0)
            fprintf(stderr, "ixfs: the journal is damaged: no commit waits in it, and the disk is read as it is\n");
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
    if (vol->sb.s_root_inode != IXFS_ROOT_INODE || ixfs_read_inode(vol, IXFS_ROOT_INODE, &root) != 0 ||
        !root_lists(vol, &root)) {
        fprintf(stderr, "ixfs: the root folder cannot be read: the volume is not opened\n");
        ixfs_close(vol);
        return NULL;
    }
    return vol;
}

void ixfs_close(ixfs_vol_t *vol)
{
    if (!vol) return;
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

/* Whether an inode is one the kernel writes, by its check's rules (fsck_inode_shape and its walk of the extents):
 * inline bytes own no block, and an extent map covers exactly i_blocks, each run a hole or in the data area. What
 * another map leaves out would read as zeros, and what it takes from the volume's own blocks as the file. */
static int inode_sound(const ixfs_vol_t *vol, const struct ixfs_inode *in)
{
    const uint16_t type = in->i_mode & IXFS_S_TYPEMASK;
    uint64_t span = 0;

    if ((type != IXFS_S_FILE && type != IXFS_S_DIR) || (in->i_extent_flags & IXFS_EXTENT_OVERFLOW) ||
        in->i_extent_block != 0)
        return 0;
    if (in->i_extent_flags & IXFS_INLINE)
        return type == IXFS_S_FILE && in->i_size <= IXFS_INLINE_MAX && in->i_extent_count == 0 && in->i_blocks == 0;
    if (in->i_extent_count != ixfs_extents_of(in))
        return 0;
    for (uint32_t i = 0; i < in->i_extent_count; i++) {
        const uint64_t start = in->i_extents[i].e_start, n = in->i_extents[i].e_count;

        if (start != 0 && (start < vol->sb.s_data_start || start >= vol->sb.s_total_blocks ||
                           n > vol->sb.s_total_blocks - start))
            return 0;
        span += n;
    }
    return span == in->i_blocks;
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
    return inode_sound(vol, inode) ? 0 : -1;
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
        if (disk_block == 0)
            return -1;                  /* no folder has a hole: the listing ends here, as the kernel's does */
        if (blk_off == 0 && ixfs_read_block(vol, disk_block, block_buf) != 0) {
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
        if (blk_off == 0 && (disk_block == 0 || ixfs_read_block(vol, disk_block, block_buf) != 0))
            return IXFS_LOOKUP_ERROR;

        de = (const struct ixfs_dir_entry *)(block_buf + blk_off);

        if (de->d_inode != 0 && !name_ends(de))
            return IXFS_LOOKUP_ERROR;
        if (de->d_inode != 0 && strcmp(de->d_name, name) == 0)
            return de->d_inode;
    }

    return cut ? IXFS_LOOKUP_ERROR : 0;     /* not found, or not where it can be seen */
}

uint32_t ixfs_resolve(ixfs_vol_t *vol, const char *path)
{
    uint32_t ino = IXFS_ROOT_INODE;

    for (path += strspn(path, "/"); *path; path += strspn(path, "/")) {
        const size_t len = strcspn(path, "/");
        struct ixfs_inode dir;
        char name[IXFS_MAX_NAME];

        if (ixfs_read_inode(vol, ino, &dir) != 0)
            return IXFS_LOOKUP_ERROR;
        if (len >= sizeof(name) || (dir.i_mode & IXFS_S_TYPEMASK) != IXFS_S_DIR)
            return 0;
        memcpy(name, path, len);
        name[len] = '\0';
        ino = ixfs_lookup(vol, &dir, name);
        if (ino == 0 || ino == IXFS_LOOKUP_ERROR)
            return ino;
        path += len;
    }
    return ino;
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
                return -1;
            memcpy(dst, block_buf + blk_off, chunk);
        }

        dst += chunk;
        offset += chunk;
        len -= chunk;
        total_read += chunk;
    }

    return (int64_t)total_read;
}
