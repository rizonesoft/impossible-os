/* Unit tests for the NTFS index-entry parser over in-memory fixtures.
 *
 * The directory walk reads the decoded $FILE_NAME of every non-sentinel entry,
 * so the parser must leave no field of it unwritten whatever the entry's
 * stream length says. No disk: the parsers are pure functions of the bytes,
 * and the one volume here is a zeroed struct over a device that fails reads. */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/test/klog_suppress.h"
#include "kernel/mm/heap.h"
#include "kernel/fs/ntfs.h"
#include "kernel/drivers/blkdev.h"
#include "kernel/mm/pmm.h"
#include "kernel/fs/vfs.h"
#include "libc/string.h"
#include "kernel/fs/vfs.h"

/* An index entry header with the given stream length and flags, no payload. */
static void ntfs_entry_fixture(uint8_t e[0x60], uint16_t stream_len, uint8_t flags)
{
    for (uint32_t i = 0; i < 0x60u; i++)
        e[i] = 0xEEu;                       /* poison the payload area */
    for (uint32_t i = 0; i < 8u; i++)
        e[i] = (uint8_t)(0x10u + i);        /* MFT reference */
    e[0x08] = 0x60; e[0x09] = 0x00;         /* entry_length */
    e[0x0A] = (uint8_t)stream_len;
    e[0x0B] = (uint8_t)(stream_len >> 8);
    e[0x0C] = flags;
}

static int ntfs_fn_is_zero(const struct ntfs_file_name *fn)
{
    const uint8_t *p = (const uint8_t *)fn;
    for (uint32_t i = 0; i < (uint32_t)sizeof *fn; i++)
        if (p[i] != 0u)
            return 0;
    return 1;
}

static void ntfs_entry_poison(struct ntfs_index_entry *ie)
{
    uint8_t *p = (uint8_t *)ie;
    for (uint32_t i = 0; i < (uint32_t)sizeof *ie; i++)
        p[i] = 0xA5u;
}

/* A non-sentinel entry whose stream is shorter than a $FILE_NAME header
 * decodes to an all-zero name record, never the caller's stale bytes. */
static void test_ntfs_index_entry_short_stream(void)
{
    static uint8_t e[0x60];
    static struct ntfs_index_entry ie;
    struct ntfs_index_node_header nh = { 0u, 0x60u, 0x60u, 0u };

    ntfs_entry_fixture(e, 0x10u, 0u);
    ntfs_entry_poison(&ie);
    TEST_ASSERT(ntfs_index_entry_first(e, &nh, &ie) == e,
                "short-stream entry still parses");
    TEST_ASSERT_EQ(ie.stream_length, 0x10u, "stream length decoded");
    TEST_ASSERT(ntfs_fn_is_zero(&ie.fn), "short stream leaves a zeroed name record");

    ntfs_entry_fixture(e, 0u, 0u);
    ntfs_entry_poison(&ie);
    TEST_ASSERT(ntfs_index_entry_first(e, &nh, &ie) == e, "empty-stream entry parses");
    TEST_ASSERT(ntfs_fn_is_zero(&ie.fn), "empty stream leaves a zeroed name record");
}

/* The sentinel carries no name: its record is zeroed in full. */
static void test_ntfs_index_entry_sentinel(void)
{
    static uint8_t e[0x60];
    static struct ntfs_index_entry ie;
    struct ntfs_index_node_header nh = { 0u, 0x60u, 0x60u, 0u };

    ntfs_entry_fixture(e, 0x52u, NTFS_INDEX_ENTRY_LAST);
    ntfs_entry_poison(&ie);
    TEST_ASSERT(ntfs_index_entry_first(e, &nh, &ie) == e, "sentinel parses");
    TEST_ASSERT(ntfs_fn_is_zero(&ie.fn), "sentinel has a zeroed name record");
}

/* A block device that counts reads and fails every one. */
static uint32_t g_ntfs_fixture_reads;

static int ntfs_fixture_read(uint64_t lba, uint32_t count, void *buf, void *ctx)
{
    (void)lba; (void)count; (void)buf; (void)ctx;
    g_ntfs_fixture_reads++;
    return -1;
}

/* Base record 0 with one resident $ATTRIBUTE_LIST of two entries, both living
 * in extension record 5: an unnamed $DATA and an $INDEX_ROOT named "$I30". */
static void ntfs_attr_list_record(uint8_t rec[0x100], struct ntfs_mft_header *hdr)
{
    static const char name[4] = { '$', 'I', '3', '0' };
    uint8_t *al = rec + 0x38;
    uint8_t *e;

    for (uint32_t i = 0; i < 0x100u; i++)
        rec[i] = 0u;
    al[0x00] = (uint8_t)NTFS_ATTR_ATTRIBUTE_LIST;    /* type */
    al[0x04] = 0x60;                                 /* total_length */
    al[0x10] = 0x48;                                 /* content_length */
    al[0x14] = 0x18;                                 /* content_offset */

    e = al + 0x18;                                   /* entry 1: unnamed $DATA */
    e[0x00] = (uint8_t)NTFS_ATTR_DATA;
    e[0x04] = 0x20;                                  /* entry_length */
    e[0x07] = 0x1A;                                  /* name_offset */
    e[0x10] = 5;                                     /* MFT reference: record 5 */

    e = al + 0x38;                                   /* entry 2: $INDEX_ROOT "$I30" */
    e[0x00] = (uint8_t)NTFS_ATTR_INDEX_ROOT;
    e[0x04] = 0x28;
    e[0x06] = 4;                                     /* name_length */
    e[0x07] = 0x1A;
    e[0x10] = 5;
    for (uint32_t i = 0; i < 4u; i++)
        e[0x1A + 2u * i] = (uint8_t)name[i];         /* UTF-16LE */

    rec[0x98] = 0xFF; rec[0x99] = 0xFF; rec[0x9A] = 0xFF; rec[0x9B] = 0xFF;  /* $END */
    for (uint32_t i = 0; i < (uint32_t)sizeof *hdr; i++)
        ((uint8_t *)hdr)[i] = 0u;
    hdr->attrs_offset = 0x38;
    hdr->used_size = 0xA0;
    hdr->alloc_size = 0x100;
}

/* An extension-record hit hands the caller a frame through ext_record, so a
 * caller that passes none is answered from the base record alone: the volume
 * is never read. The same lookups WITH an ext_record do reach the device,
 * which is the control showing the fixture leads to the extension read. */
static void test_ntfs_attr_find_ext_without_owner(void)
{
    static uint8_t rec[0x100];
    static struct blkdev dev;
    static struct ntfs_volume vol;
    struct ntfs_mft_header hdr, ehdr;
    struct ntfs_attr_header ah;
    uintptr_t ext = 0;

    dev.sector_size = 512;
    dev.read = ntfs_fixture_read;
    dev.active = 1;
    vol.dev = &dev;
    vol.bytes_per_sector = 512;
    vol.frs_size = 1024;
    ntfs_attr_list_record(rec, &hdr);
    TEST_ASSERT(ntfs_attr_find(rec, &hdr, NTFS_ATTR_ATTRIBUTE_LIST, &ah) == rec + 0x38,
                "fixture holds a parseable attribute list");

    g_ntfs_fixture_reads = 0;
    TEST_ASSERT(ntfs_attr_find_ext(&vol, rec, &hdr, NTFS_ATTR_DATA, &ah, NULL, NULL) == NULL,
                "find_ext: base miss without ext_record is not found");
    TEST_ASSERT(ntfs_attr_find_named_ext(&vol, rec, &hdr, NTFS_ATTR_INDEX_ROOT, "$I30", &ah,
                                         NULL, NULL) == NULL,
                "find_named_ext: base miss without ext_record is not found");
    TEST_ASSERT_EQ(g_ntfs_fixture_reads, 0u, "no extension record is read without ext_record");

    TEST_ASSERT(ntfs_attr_find_ext(&vol, rec, &hdr, NTFS_ATTR_ATTRIBUTE_LIST, &ah,
                                   NULL, NULL) == rec + 0x38,
                "find_ext: base hit needs no ext_record");

    /* Control: with an owner the same two lookups go to the device. */
    TEST_ASSERT(ntfs_attr_find_ext(&vol, rec, &hdr, NTFS_ATTR_DATA, &ah, &ext, &ehdr) == NULL,
                "find_ext: unreadable extension record is not found");
    TEST_ASSERT_EQ(g_ntfs_fixture_reads, 1u, "find_ext with ext_record reads the extension record");
    TEST_ASSERT(ntfs_attr_find_named_ext(&vol, rec, &hdr, NTFS_ATTR_INDEX_ROOT, "$I30", &ah,
                                         &ext, &ehdr) == NULL,
                "find_named_ext: unreadable extension record is not found");
    TEST_ASSERT_EQ(g_ntfs_fixture_reads, 2u,
                   "find_named_ext with ext_record reads the extension record");
    TEST_ASSERT(ext == 0, "a failed extension read hands back no frame");
}

/* ---- A one-record volume: inode 0 is a directory ---- */
static uint8_t g_ntfs_dir_rec[1024];

static int ntfs_dir_fixture_read(uint64_t lba, uint32_t count, void *buf, void *ctx)
{
    (void)ctx;
    if (lba + count > 2u)
        return -1;
    for (uint32_t i = 0; i < count * 512u; i++)
        ((uint8_t *)buf)[i] = g_ntfs_dir_rec[lba * 512u + i];
    return 0;
}

static void ntfs_put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void ntfs_put32(uint8_t *p, uint32_t v)
{
    ntfs_put16(p, (uint16_t)v);
    ntfs_put16(p + 2, (uint16_t)(v >> 16));
}

/* Record 0: a directory with one resident $INDEX_ROOT "$I30" holding only the
 * closing entry, and a node flag that says whether child blocks exist. There
 * is no $INDEX_ALLOCATION, so a node that says it has children has lost them. */
static void ntfs_dir_record(uint8_t node_flags)
{
    static const char name[4] = { '$', 'I', '3', '0' };
    uint8_t *r = g_ntfs_dir_rec, *a = r + 0x38, *c, *n, *e;

    for (uint32_t i = 0; i < sizeof(g_ntfs_dir_rec); i++)
        r[i] = 0u;
    ntfs_put32(r + 0x00, NTFS_MAGIC_FILE);
    ntfs_put16(r + 0x04, 0x30);                      /* USA offset */
    ntfs_put16(r + 0x06, 3);                         /* USN + 2 sectors */
    ntfs_put16(r + 0x14, 0x38);                      /* first attribute */
    ntfs_put16(r + 0x16, NTFS_MFT_FLAG_IN_USE | NTFS_MFT_FLAG_DIRECTORY);
    ntfs_put32(r + 0x18, 0x98);                      /* used */
    ntfs_put32(r + 0x1C, 1024);                      /* allocated */

    ntfs_put32(a + 0x00, NTFS_ATTR_INDEX_ROOT);
    ntfs_put32(a + 0x04, 0x58);                      /* attribute length */
    a[0x09] = 4;                                     /* name length */
    ntfs_put16(a + 0x0A, 0x18);                      /* name offset */
    ntfs_put32(a + 0x10, 0x38);                      /* content length */
    ntfs_put16(a + 0x14, 0x20);                      /* content offset */
    for (uint32_t i = 0; i < 4u; i++)
        a[0x18 + 2u * i] = (uint8_t)name[i];
    c = a + 0x20;
    ntfs_put32(c + 0x00, 0x30);                      /* indexes $FILE_NAME */
    ntfs_put32(c + 0x04, 1);                         /* filename collation */
    ntfs_put32(c + 0x08, 4096);                      /* child block size */
    c[0x0C] = 1;
    n = c + 0x10;                                    /* node header */
    ntfs_put32(n + 0x00, 0x10);                      /* entries offset */
    ntfs_put32(n + 0x04, 0x28);                      /* entries end */
    ntfs_put32(n + 0x08, 0x28);
    n[0x0C] = node_flags;
    e = n + 0x10;                                    /* the closing entry */
    ntfs_put16(e + 0x08, 0x18);
    e[0x0C] = (uint8_t)(NTFS_INDEX_ENTRY_LAST | (node_flags ? NTFS_INDEX_ENTRY_SUBNODE : 0));
    ntfs_put32(a + 0x58, 0xFFFFFFFFu);               /* $END */
}

/* Record 0 as above, with one file "a" (MFT record 1, real size 1234) indexed
 * before the closing entry. Record 1 cannot be read: the fixture holds only
 * record 0. */
static void ntfs_dir_record_with_file(void)
{
    uint8_t *a, *n, *e, *k;

    ntfs_dir_record(0x00);
    a = g_ntfs_dir_rec + 0x38;
    n = a + 0x30;
    for (uint32_t i = 0x10; i < 0x100u; i++)
        n[i] = 0u;
    ntfs_put32(g_ntfs_dir_rec + 0x18, 0xF0);         /* used */
    ntfs_put32(a + 0x04, 0xB0);                      /* attribute length */
    ntfs_put32(a + 0x10, 0x90);                      /* content length */
    ntfs_put32(n + 0x04, 0x80);                      /* entries end */
    ntfs_put32(n + 0x08, 0x80);
    e = n + 0x10;                                    /* the file's entry */
    ntfs_put32(e + 0x00, 1);                         /* MFT record 1 */
    ntfs_put16(e + 0x08, 0x58);                      /* entry length */
    ntfs_put16(e + 0x0A, 0x44);                      /* $FILE_NAME length */
    k = e + 0x10;
    ntfs_put32(k + 0x30, 1234);                      /* real size */
    ntfs_put32(k + 0x10, 0x10D94A00u);               /* modified: 1970-01-01 plus 100 s, as FILETIME */
    ntfs_put32(k + 0x14, 0x019DB1DFu);
    k[0x40] = 1;                                     /* name length */
    k[0x41] = 1;                                     /* Win32 name */
    k[0x42] = 'a';
    e += 0x58;                                       /* the closing entry */
    ntfs_put16(e + 0x08, 0x18);
    e[0x0C] = NTFS_INDEX_ENTRY_LAST;
    ntfs_put32(a + 0xB0, 0xFFFFFFFFu);               /* $END */
}

static int ntfs_dir_count_cb(const struct ntfs_dir_entry *entry, void *user_data)
{
    (void)entry;
    (*(uint32_t *)user_data)++;
    return 0;
}

/* A directory whose root says its entries live in child blocks, with nothing
 * that holds them, is a failed walk: it used to read as an empty directory. */
static void test_ntfs_lost_child_blocks_fail_walk(void)
{
    static struct blkdev dev;
    static struct ntfs_volume vol;
    uint32_t seen = 0;

    dev.sector_size = 512;
    dev.read = ntfs_dir_fixture_read;
    dev.active = 1;
    vol.dev = &dev;
    vol.bytes_per_sector = 512;
    vol.frs_size = 1024;

    ntfs_dir_record(0x00);
    TEST_ASSERT_EQ(ntfs_readdir(&vol, 0, ntfs_dir_count_cb, &seen), NTFS_OK,
                   "control: an index that fits its root is walked whole");
    ntfs_dir_record(0x01);
    TEST_ASSERT(ntfs_readdir(&vol, 0, ntfs_dir_count_cb, &seen) != NTFS_OK,
                "an index whose child blocks have no allocation fails the walk");
    TEST_ASSERT_EQ(seen, 0u, "and reports no entry");
}

/* finddir's nodes: one a handle holds, and the directory a held node was found
 * in, keep their slot however many other files are looked up; the pool used to
 * rotate through every slot and hand a held node to another file. */
static void test_ntfs_held_nodes_keep_their_slot(void)
{
    static struct ntfs_volume vol;
    struct vfs_node *dir, *a, *n, *again;
    char name[8] = "f000";

    dir = ntfs_node_publish_test(&vol, 5, NULL, "dir");
    TEST_ASSERT(dir != NULL, "the directory has a node");
    if (!dir) return;
    a = ntfs_node_publish_test(&vol, 100, dir, "a.txt");
    TEST_ASSERT(a != NULL && a != dir, "the file has a node of its own");
    if (!a) return;
    a->ref_count = 1;                                /* as an open handle holds it */

    for (uint32_t i = 0; i < 40u; i++) {
        name[2] = (char)('0' + i / 10u);
        name[3] = (char)('0' + i % 10u);
        n = ntfs_node_publish_test(&vol, 1000u + i, NULL, name);
        TEST_ASSERT(n != a && n != dir, "another file never takes a held node or its directory");
    }
    TEST_ASSERT_EQ(a->inode, 100u, "the held node is still the file");
    TEST_ASSERT_EQ(dir->inode, 5u, "and its directory is still the directory");
    TEST_ASSERT(a->parent == dir, "which the held node still names");
    again = ntfs_node_publish_test(&vol, 100, dir, "a.txt");
    TEST_ASSERT(again == a, "finding the file again gives the node already held");
    a->ref_count = 0;
}

/* A listing reports each entry's size from the index, taking no node from the
 * pool (a full pool stalled the listing), and finddir fails when the child's
 * record cannot be read instead of handing out a node that says size 0. */
static void test_ntfs_listing_metadata_without_nodes(void)
{
    static struct blkdev dev;
    static struct ntfs_volume vol;
    struct vfs_node *held[16], *dir;
    struct vfs_dirent de;
    uint32_t i, nheld = 0;
    char name[8] = "h00";

    dev.sector_size = 512;
    dev.read = ntfs_dir_fixture_read;
    dev.active = 1;
    vol.dev = &dev;
    vol.bytes_per_sector = 512;
    vol.frs_size = 1024;
    ntfs_dir_record_with_file();

    for (i = 0; i < 16u; i++) {                      /* every node the pool has, held */
        name[1] = (char)('0' + i / 10u);
        name[2] = (char)('0' + i % 10u);
        held[nheld] = ntfs_node_publish_test(&vol, 5000u + i, NULL, name);
        if (held[nheld]) held[nheld++]->ref_count = 1;
    }
    dir = ntfs_dir_node_test(&vol, 0);
    memset(&de, 0, sizeof(de));
    TEST_ASSERT_EQ(vfs_readdir_entry(dir, 0, &de), VFS_DIR_ENTRY, "the listing reads its entry with the pool full");
    TEST_ASSERT_EQ(strcmp(de.name, "a"), 0, "named as indexed");
    TEST_ASSERT(de.has_stat && de.st.size == 1234u, "with the size the index records");
    TEST_ASSERT_EQ(de.st.mtime, 100u, "and the time it was last written");
    TEST_ASSERT_EQ(vfs_readdir_entry(dir, 1, &de), VFS_DIR_END, "then the end");
    for (i = 0; i < nheld; i++)
        held[i]->ref_count = 0;
    TEST_ASSERT(vfs_finddir(dir, "a") == NULL, "a child whose record cannot be read is not found");
}

/* NTFS is mounted read-only: an open that would change the file in any way
 * (write, append, create, truncate, delete, delete-on-close) is refused, so
 * it never holds a writer's or a deleter's share slot it cannot use. */
static void test_ntfs_read_only_open_policy(void)
{
    const struct vfs_ops *ops = ntfs_test_file_ops();
    static const uint32_t refused[] = { VFS_O_WRITE, VFS_O_APPEND, VFS_O_TRUNC, VFS_O_SUPERSEDE,
                                        VFS_O_DELETE, VFS_O_DELETE_ON_CLOSE };
    struct vfs_node node;

    memset(&node, 0, sizeof(node));
    TEST_ASSERT(ops && ops->open, "NTFS files have an open policy");
    if (!ops || !ops->open)
        return;
    TEST_ASSERT_EQ(ops->open(&node, VFS_O_READ), 0, "a read-only open is allowed");
    for (uint32_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++)
        TEST_ASSERT_EQ(ops->open(&node, VFS_O_READ | refused[i]), -VFS_OPEN_EROFS,
                       "an open that would change the file is refused as read-only");
}

static int ntfs_t_read_fails(uint64_t lba, uint32_t count, void *buf, void *data)
{
    (void)lba; (void)count; (void)buf; (void)data;
    return -1;
}

/* A read-only NTFS volume of 1000 4 KiB clusters on a device of 8000 sectors,
 * its bitmap held in memory with the first 80 clusters in use. */
static uint8_t s49_ntfs_bitmap[4096];

static void s49_ntfs_vol(struct ntfs_volume *vol, struct blkdev *dev)
{
    memset(vol, 0, sizeof(*vol));
    memset(dev, 0, sizeof(*dev));
    memset(s49_ntfs_bitmap, 0, sizeof(s49_ntfs_bitmap));
    memset(s49_ntfs_bitmap, 0xFF, 10);
    dev->sector_size = 512u;
    dev->sector_count = 8000u;
    dev->read = ntfs_t_read_fails;
    dev->active = 1;
    vol->dev = dev;
    vol->bytes_per_sector = 512u;
    vol->sectors_per_cluster = 8u;
    vol->cluster_size = 4096u;
    vol->frs_size = 1024u;
    vol->total_clusters = 1000u;
    vol->volume_serial = 0x1122334455667788ull;
    vol->bitmap_data = s49_ntfs_bitmap;
    vol->bitmap_size = 125u;
    vol->bitmap_loaded = 1;
}

/* A device whose every byte is its sector's number, noting whether a frame past the first that
 * the read would fill belongs to nobody. It writes one frame, so a short buffer is not overrun. */
static uint32_t s_ntfs_unowned;
static int ntfs_numbered_read(uint64_t lba, uint32_t count, void *buf, void *data)
{
    uint32_t i;

    (void)data;
    if (mm_hhdm_to_phys(buf) != 0)
        for (i = 8u; i < count; i += 8u)
            s_ntfs_unowned += pmm_frame_is_free(mm_hhdm_to_phys(buf) + i * 512u) ? 1u : 0u;
    for (i = 0; i < count && i < 8u; i++)
        memset((uint8_t *)buf + i * 512u, (int)((lba + i) & 0xFFu), 512u);
    return 0;
}

/* A read that ends or starts inside an 8 KiB cluster reads that cluster whole, into a buffer
 * that holds it. */
static void test_ntfs_partial_read_of_large_cluster(void)
{
    static struct ntfs_volume vol;
    static struct blkdev dev;
    static uint8_t out[8192 + 1];
    struct ntfs_data_run run;
    int64_t got_tail, got_inner;

    s49_ntfs_vol(&vol, &dev);
    dev.read = ntfs_numbered_read;
    vol.sectors_per_cluster = 16u;
    vol.cluster_size = 8192u;
    memset(&run, 0, sizeof(run));
    run.lcn = 2u;
    run.length = 4u;
    s_ntfs_unowned = 0;
    got_tail = ntfs_read_data(&vol, &run, 1, 8193u, 0, 8193u, out);
    got_inner = ntfs_read_data(&vol, &run, 1, 32768u, 512u, 100u, out);
    TEST_ASSERT_EQ((uint64_t)got_tail, 8193ull, "a read one byte into the second cluster is whole");
    TEST_ASSERT_EQ(out[8192], 48u, "with that cluster's first byte");
    TEST_ASSERT_EQ((uint64_t)got_inner, 100ull, "a read inside a cluster is whole");
    TEST_ASSERT_EQ(out[0], 33u, "from its own sector");
    TEST_ASSERT_EQ(s_ntfs_unowned, 0u, "each through a buffer of a whole cluster");
}

static void test_ntfs_log_restart_area(void)
{
    static uint8_t page[4096];

    memset(page, 0, sizeof(page));
    ntfs_put32(page + 0x10, 4096u);
    ntfs_put32(page + 0x14, 4096u);
    ntfs_put16(page + 0x18, 0x30u);
    TEST_ASSERT_EQ(ntfs_log_restart_area(page), 0x30, "the area is where the header says");
    ntfs_put32(page + 0x14, 8192u);
    TEST_ASSERT_EQ(ntfs_log_restart_area(page), -1, "a log page past the buffer is refused");
    ntfs_put32(page + 0x14, 4096u);
    ntfs_put32(page + 0x10, 65536u);
    TEST_ASSERT_EQ(ntfs_log_restart_area(page), -1, "so is a restart page past it");
    ntfs_put32(page + 0x10, 4096u);
    ntfs_put16(page + 0x18, 0xFF8u);
    TEST_ASSERT_EQ(ntfs_log_restart_area(page), -1, "an area that runs out of the page");
    ntfs_put16(page + 0x18, 0x10u);
    TEST_ASSERT_EQ(ntfs_log_restart_area(page), -1, "and one inside the header");
}

/* A non-resident attribute of one run: `len_bytes` bytes of `length`, at cluster `lcn`. */
static void ntfs_t_run_attr(uint8_t *a, uint64_t start_vcn, uint8_t len_bytes, uint64_t length, uint8_t lcn)
{
    uint32_t i;

    memset(a, 0, 0x60);
    ntfs_put32(a, 0x80u);
    ntfs_put32(a + 0x04, 0x60u);
    a[0x08] = 1;
    ntfs_put32(a + 0x10, (uint32_t)start_vcn);
    ntfs_put32(a + 0x14, (uint32_t)(start_vcn >> 32));
    ntfs_put32(a + 0x18, (uint32_t)(start_vcn + length - 1u));
    ntfs_put32(a + 0x1C, (uint32_t)((start_vcn + length - 1u) >> 32));
    ntfs_put16(a + 0x20, 0x40u);
    a[0x40] = (uint8_t)(0x10u | len_bytes);
    for (i = 0; i < len_bytes; i++)
        a[0x41 + i] = (uint8_t)(length >> (i * 8u));
    a[0x41 + len_bytes] = lcn;
}

/* A run no volume can have once kept a reader going round for ever: its bytes came to zero. */
static void test_ntfs_damaged_run_is_refused(void)
{
    static uint8_t a[0x60];
    struct ntfs_data_run runs[4];

    ntfs_t_run_attr(a, 0, 1, 4, 2);
    TEST_ASSERT_EQ(ntfs_decode_data_runs(a, runs, 4, NULL), 1, "a sound run is read");
    TEST_ASSERT_EQ(runs[0].length, 4ull, "with its length");
    ntfs_t_run_attr(a, 0, 8, 1ull << 52, 2);
    TEST_ASSERT_EQ(ntfs_decode_data_runs(a, runs, 4, NULL), -1, "a run of more bytes than 64 bits hold is refused");
    ntfs_t_run_attr(a, 0, 1, 0, 2);
    TEST_ASSERT_EQ(ntfs_decode_data_runs(a, runs, 4, NULL), -1, "so is one of no clusters");
    ntfs_t_run_attr(a, 1ull << 63, 1, 4, 2);
    TEST_ASSERT_EQ(ntfs_decode_data_runs(a, runs, 4, NULL), -1, "one that starts past any volume");
    ntfs_t_run_attr(a, 0, 1, 4, 0x80u);
    TEST_ASSERT_EQ(ntfs_decode_data_runs(a, runs, 4, NULL), -1, "one before the volume's start");
    ntfs_t_run_attr(a, 0, 1, 4, 2);
    ntfs_put32(a + 0x04, 0x42u);
    TEST_ASSERT_EQ(ntfs_decode_data_runs(a, runs, 4, NULL), -1, "and one cut short by its attribute's end");
    ntfs_put32(a + 0x04, 0x43u);
    TEST_ASSERT_EQ(ntfs_decode_data_runs(a, runs, 4, NULL), -1, "a list with no end mark is refused");
    ntfs_t_run_attr(a, 0, 1, 4, 2);
    a[0x43] = 0x19;
    TEST_ASSERT_EQ(ntfs_decode_data_runs(a, runs, 4, NULL), -1, "so is a sound run with damage after it");
    a[0x43] = 0;
    ntfs_put32(a + 0x18, 5);
    TEST_ASSERT_EQ(ntfs_decode_data_runs(a, runs, 4, NULL), -1, "one that covers less than it says");
    a[0x43] = 0x11;
    a[0x44] = 2;
    a[0x45] = 9;
    TEST_ASSERT_EQ(ntfs_decode_data_runs(a, runs, 2, NULL), 2, "two runs fit room for two");
    TEST_ASSERT_EQ(ntfs_decode_data_runs(a, runs, 1, NULL), -1, "and are refused with room for one");
}

/* A disk in memory: 4 clusters of file data after 4 of file records, all 0xAA at first. */
static uint8_t s_ntfs_disk[12 * 4096];
static uint32_t s_ntfs_reads_left = 0xFFFFFFFFu;      /* reads until the disk stops answering */
static uint32_t s_ntfs_tear_read;                     /* the read, counted from 1, that comes back torn */
static struct ntfs_volume *s_ntfs_race;               /* its record 5 is written during a read */
static int ntfs_t_disk_read(uint64_t lba, uint32_t count, void *buf, void *data)
{
    (void)data;
    if (lba + count > sizeof(s_ntfs_disk) / 512u)
        return -1;
    if (s_ntfs_reads_left == 0)
        return -1;
    s_ntfs_reads_left--;
    memcpy(buf, s_ntfs_disk + lba * 512u, count * 512u);
    if (s_ntfs_tear_read != 0 && --s_ntfs_tear_read == 0)
        ((uint8_t *)buf)[1022] ^= 0xFFu;
    if (s_ntfs_race)
        ntfs_cache_invalidate(s_ntfs_race, 5);
    return 0;
}
static uint32_t s_ntfs_writes_left = 0xFFFFFFFFu;     /* sectors until the power goes */
static int ntfs_t_disk_write(uint64_t lba, uint32_t count, const void *buf, void *data)
{
    (void)data;
    if (lba + count > sizeof(s_ntfs_disk) / 512u)
        return -1;
    if (count > s_ntfs_writes_left) {
        memcpy(s_ntfs_disk + lba * 512u, buf, s_ntfs_writes_left * 512u);
        s_ntfs_writes_left = 0;
        return -1;
    }
    s_ntfs_writes_left -= count;
    memcpy(s_ntfs_disk + lba * 512u, buf, count * 512u);
    return 0;
}

/* How many of n bytes are not v. */
static uint32_t ntfs_t_others(const uint8_t *b, uint8_t v, uint32_t n)
{
    uint32_t i, k = 0;

    for (i = 0; i < n; i++)
        k += b[i] != v ? 1u : 0u;
    return k;
}

/* A file of 16000 bytes in two runs, 100 of them written: the rest reads as zeros, before and
 * after a write past it, which no byte is lost of though it lies in both runs. */
static void test_ntfs_unwritten_part_reads_zero(void)
{
    static struct ntfs_volume vol;
    static struct blkdev dev;
    static uint8_t rec[1024], out[16384], in[6000];
    struct ntfs_data_run mft;
    struct ntfs_mft_header hdr;
    uint8_t *r = s_ntfs_disk + 5u * 1024u, *a = r + 0x38;
    int64_t got;

    s49_ntfs_vol(&vol, &dev);
    dev.read = ntfs_t_disk_read;
    dev.write = ntfs_t_disk_write;
    vol.frs_size = 1024u;
    vol.mft_data_run_count = 1;
    memset(&mft, 0, sizeof(mft));
    mft.length = 4u;
    vol.mft_data_runs = &mft;
    memset(s_ntfs_disk, 0xAA, sizeof(s_ntfs_disk));
    memset(r, 0, 1024);
    memcpy(r, "FILE", 4);
    ntfs_put16(r + 0x04, 0x30);
    ntfs_put16(r + 0x06, 3);
    ntfs_put16(r + 0x14, 0x38);
    ntfs_put16(r + 0x16, 1);
    ntfs_put32(r + 0x18, 0x38 + 0x68);
    ntfs_put32(r + 0x1C, 1024);
    ntfs_t_run_attr(a, 0, 1, 2, 6);
    a[0x43] = 0x11;                                   /* then two clusters before them */
    a[0x44] = 2;
    a[0x45] = 0xFE;
    ntfs_put32(a + 0x18, 3);
    ntfs_put32(a + 0x28, 16384);
    ntfs_put32(a + 0x30, 16000);
    ntfs_put32(a + 0x38, 100);
    ntfs_put32(a + 0x60, 0xFFFFFFFFu);

    TEST_ASSERT_EQ(ntfs_read_mft_record(&vol, 5, rec, &hdr), NTFS_OK, "the record reads");
    memset(out, 0x55, sizeof(out));
    got = ntfs_read_file_data(rec, &hdr, &vol, 0, sizeof(out), out);
    TEST_ASSERT_EQ((uint64_t)got, 16000ull, "the file is read to its size");
    TEST_ASSERT_EQ(ntfs_t_others(out, 0xAA, 100), 0u, "what was written is the disk's");
    TEST_ASSERT_EQ(ntfs_t_others(out + 100, 0, 15900), 0u, "the rest is zeros");
    TEST_ASSERT_EQ(ntfs_t_others(out + 16000, 0x55, 384), 0u, "and nothing past the size is touched");
    got = ntfs_read_file_data(rec, &hdr, &vol, 9000, 50, out);
    TEST_ASSERT_EQ((uint64_t)got, 50ull, "a read wholly past what was written is whole");
    TEST_ASSERT_EQ(ntfs_t_others(out, 0, 50), 0u, "and zeros");

    memset(in, 0x77, sizeof(in));
    TEST_ASSERT_EQ(ntfs_write_data(&vol, 5, 5000, sizeof(in), in), NTFS_OK, "a write past it succeeds");
    TEST_ASSERT_EQ(ntfs_read_mft_record(&vol, 5, rec, &hdr), NTFS_OK, "the record reads again");
    got = ntfs_read_file_data(rec, &hdr, &vol, 0, sizeof(out), out);
    TEST_ASSERT_EQ((uint64_t)got, 16000ull, "the file keeps its size");
    TEST_ASSERT_EQ(ntfs_t_others(out, 0xAA, 100), 0u, "its start is as it was");
    TEST_ASSERT_EQ(ntfs_t_others(out + 100, 0, 4900), 0u, "the gap is zeros");
    TEST_ASSERT_EQ(ntfs_t_others(out + 5000, 0x77, 6000), 0u, "every byte written is read back");
    TEST_ASSERT_EQ(ntfs_t_others(out + 11000, 0, 5000), 0u, "and what follows is still zeros");
    TEST_ASSERT_EQ(ntfs_truncate(&vol, 5, 16384), NTFS_OK, "a file grows inside its last cluster");
    TEST_ASSERT_EQ(ntfs_read_mft_record(&vol, 5, rec, &hdr), NTFS_OK, "and reads once more");
    got = ntfs_read_file_data(rec, &hdr, &vol, 0, sizeof(out), out);
    TEST_ASSERT_EQ((uint64_t)got, 16384ull, "at its new size");
    TEST_ASSERT_EQ(ntfs_t_others(out + 11000, 0, 5384), 0u, "with zeros to the end");
}

/* Closing the journal puts its last LSN in both restart pages, and leaves damaged ones as they are. */
static void test_ntfs_journal_close(void)
{
    static struct ntfs_volume vol;
    static struct blkdev dev;
    static uint8_t page[4096];
    struct ntfs_data_run run;
    uint8_t *disk = s_ntfs_disk + 4u * 4096u;
    uint32_t round, i;

    for (round = 0; round < 4; round++) {
        s49_ntfs_vol(&vol, &dev);
        dev.read = ntfs_t_disk_read;
        dev.write = ntfs_t_disk_write;
        vol.log_runs = kmalloc(sizeof(*vol.log_runs));
        TEST_ASSERT(vol.log_runs != NULL, "the run is allocated");
        if (!vol.log_runs)
            return;
        memset(vol.log_runs, 0, sizeof(*vol.log_runs));
        vol.log_runs->lcn = 4u;
        vol.log_runs->length = 2u;
        vol.log_run_count = 1;
        run = *vol.log_runs;
        vol.log_size = 8192u;
        vol.log_page_size = 4096u;
        vol.log_current_lsn = 0x1122334455667788ull;
        vol.journal_loaded = 1;

        memset(page, 0, sizeof(page));
        memcpy(page, "RSTR", 4);
        ntfs_put16(page + 0x04, 0x1E);
        ntfs_put16(page + 0x06, 9);
        ntfs_put32(page + 0x10, 4096u);
        ntfs_put32(page + 0x14, round == 1 ? 8192u : 4096u);
        ntfs_put16(page + 0x18, 0x30u);
        ntfs_put16(page + 0x38, 1);                   /* one client, 0x40 after the area's start */
        ntfs_put16(page + 0x46, 0x40u);
        TEST_ASSERT_EQ(ntfs_regenerate_fixup(page, 4096u, 512u), NTFS_OK, "the page is made");
        if (round == 2)
            page[1022] ^= 0xFFu;                      /* a sector of an older write */
        memcpy(disk, page, 4096);
        memset(disk + 4096, 0, 4096);
        if (round == 3) {                             /* only the second is whole */
            memcpy(disk + 4096, page, 4096);
            disk[1022] ^= 0xFFu;
        }
        ntfs_journal_shutdown(&vol);
        if (round == 1 || round == 2) {
            for (i = 0; i < 4096u && disk[i] == page[i]; i++)
                ;
            TEST_ASSERT_EQ(i, 4096u, "a damaged page is left as it is");
            TEST_ASSERT_EQ(ntfs_t_others(disk + 4096, 0, 4096), 0u, "and is not copied to the second");
            continue;
        }
        for (i = 0; i < 2; i++) {
            memcpy(page, disk + i * 4096u, 4096);
            TEST_ASSERT_EQ(ntfs_apply_fixup(page, 4096u, 512u), NTFS_OK, "a restart page is sound");
            TEST_ASSERT_EQ(*(uint64_t *)(page + 0x30), 0x1122334455667788ull, "and has the last LSN");
            TEST_ASSERT_EQ(*(uint64_t *)(page + 0x70), 0ull, "and its client's own is kept");
        }
        vol.log_runs = &run;
        vol.log_run_count = 1;
        TEST_ASSERT_EQ(ntfs_log_set_restart(&vol, 0x99u, 1), NTFS_OK, "the log is forgotten up to an LSN");
        memcpy(page, disk, 4096);
        TEST_ASSERT_EQ(ntfs_apply_fixup(page, 4096u, 512u), NTFS_OK, "the page is still sound");
        TEST_ASSERT_EQ(*(uint64_t *)(page + 0x70), 0x99ull, "the oldest that recovery needs is that one");
        TEST_ASSERT_EQ(*(uint64_t *)(page + 0x78), 0x99ull, "and so is where it starts");
    }
}

/* The parts of a file record and of its clusters that only a damaged or a fragmented volume shows. */
static void test_ntfs_damage_is_an_error(void)
{
    static struct ntfs_volume vol;
    static struct blkdev dev;
    static uint8_t rec[1024], out[4096];
    struct ntfs_data_run mft, runs[3];
    struct ntfs_mft_header hdr;
    uint8_t *r = s_ntfs_disk + 5u * 1024u, *a = r + 0x38;

    s49_ntfs_vol(&vol, &dev);
    dev.read = ntfs_t_disk_read;
    dev.write = ntfs_t_disk_write;
    memset(s_ntfs_disk, 0x31, sizeof(s_ntfs_disk));
    memset(r, 0, 1024);
    memcpy(r, "FILE", 4);
    ntfs_put16(r + 0x04, 0x30);
    ntfs_put16(r + 0x06, 3);
    ntfs_put16(r + 0x14, 0x38);
    ntfs_put16(r + 0x16, 1);
    ntfs_put32(r + 0x18, 0x38 + 0x68);
    ntfs_put32(r + 0x1C, 1024);
    ntfs_t_run_attr(a, 0, 1, 1, 6);
    ntfs_put32(a + 0x30, 8192);
    ntfs_put32(a + 0x38, 8192);
    ntfs_put32(a + 0x60, 0xFFFFFFFFu);

    TEST_ASSERT_EQ(ntfs_read_mft_record_raw(&vol, 5, rec, &hdr), NTFS_OK, "one of the first records needs no map");
    memcpy(s_ntfs_disk + 16u * 1024u, r, 1024);
    TEST_ASSERT_EQ(ntfs_read_mft_record_raw(&vol, 16, rec, &hdr), NTFS_ERR_IO, "a later one is not guessed at");
    memset(&mft, 0, sizeof(mft));
    mft.length = 4u;
    vol.mft_data_runs = &mft;
    vol.mft_data_run_count = 1;

    TEST_ASSERT_EQ(ntfs_read_mft_record(&vol, 5, rec, &hdr), NTFS_OK, "the record reads");
    TEST_ASSERT_EQ(ntfs_read_file_data(rec, &hdr, &vol, 0, 4096, out), 4096, "the part with a cluster reads");
    TEST_ASSERT_EQ(ntfs_read_file_data(rec, &hdr, &vol, 4096, 4096, out), -1, "the part with none is an error");
    hdr.used_size = 0x38 + 0x44;
    TEST_ASSERT(ntfs_attr_find(rec, &hdr, NTFS_ATTR_DATA, NULL) == NULL, "an attribute past the used part is refused");
    ntfs_put32(r + 0x18, 1025);
    TEST_ASSERT_EQ(ntfs_read_mft_record(&vol, 5, rec, &hdr), NTFS_ERR_BAD_RECORD, "so is a used part past the record");

    /* A compressed unit in clusters 5 and 7: one block, stored as it is, that crosses them. */
    memset(s_ntfs_disk + 5u * 4096u, 0x77, 4096);
    ntfs_put16(s_ntfs_disk + 5u * 4096u, 0x3FFF);
    memset(s_ntfs_disk + 7u * 4096u, 0, 4096);
    s_ntfs_disk[7u * 4096u] = s_ntfs_disk[7u * 4096u + 1u] = 0x77;
    memset(runs, 0, sizeof(runs));
    runs[0].lcn = 5;
    runs[0].length = 1;
    runs[1].vcn_start = 1;
    runs[1].lcn = 7;
    runs[1].length = 1;
    runs[2].vcn_start = 2;
    runs[2].lcn = NTFS_LCN_SPARSE;
    runs[2].length = 14;
    TEST_ASSERT_EQ(ntfs_read_compressed_data(&vol, runs, 3, 65536, 4, 0, 4096, out), 4096, "a compressed block reads");
    TEST_ASSERT_EQ(ntfs_t_others(out, 0x77, 4096), 0u, "each part from its own cluster");
    TEST_ASSERT_EQ(ntfs_read_compressed_data(&vol, runs, 3, 131072, 4, 65536, 4096, out), -1,
                   "a unit that no run names is damage, not zeros");

    memset(out, 0x55, sizeof(out));
    TEST_ASSERT_EQ(ntfs_write_clusters(&vol, runs + 1, 1, 4096, 100, out), NTFS_OK, "later runs take a write");
    TEST_ASSERT_EQ(ntfs_t_others(s_ntfs_disk + 7u * 4096u, 0x55, 100), 0u, "in the cluster they name");
    TEST_ASSERT(ntfs_write_clusters(&vol, runs + 1, 1, 0, 100, out) != NTFS_OK, "and none before their start");
}

static void ntfs_t_restart_page(uint8_t *page, uint8_t lsn)
{
    memset(page, 0, 4096);
    memcpy(page, "RSTR", 4);
    ntfs_put16(page + 0x04, 0x1E);
    ntfs_put16(page + 0x06, 9);
    ntfs_put32(page + 0x10, 4096u);
    ntfs_put32(page + 0x14, 4096u);
    ntfs_put16(page + 0x18, 0x30u);
    page[0x30] = lsn;
    TEST_ASSERT_EQ(ntfs_regenerate_fixup(page, 4096u, 512u), NTFS_OK, "a restart page is made");
}

/* The restart pages through a power cut, a page in two places, and a log that recovery cannot read. */
static void test_ntfs_restart_survives_a_cut(void)
{
    static struct ntfs_volume vol;
    static struct blkdev dev;
    static uint8_t page[4096], image[8192];
    struct ntfs_data_run runs[2];
    uint8_t *disk = s_ntfs_disk + 4u * 4096u;
    uint32_t cut, torn, whole, i;

    s49_ntfs_vol(&vol, &dev);
    dev.read = ntfs_t_disk_read;
    dev.write = ntfs_t_disk_write;
    memset(runs, 0, sizeof(runs));
    runs[0].lcn = 4;
    runs[0].length = 2;
    vol.log_runs = runs;
    vol.log_run_count = 1;
    vol.log_size = 8192;
    vol.log_page_size = 4096;
    vol.log_data_start = 8192;

    for (torn = 0; torn < 3; torn++)                  /* neither, the first, the second */
        for (cut = 0; cut <= 16u; cut++) {
            ntfs_t_restart_page(image, 7);
            memcpy(image + 4096, image, 4096);
            if (torn != 0)
                image[(torn - 1u) * 4096u + 1022u] ^= 0xFFu;
            memcpy(disk, image, 8192);
            s_ntfs_writes_left = cut;
            (void)ntfs_log_set_restart(&vol, 9, 0);
            s_ntfs_writes_left = 0xFFFFFFFFu;
            for (i = 0, whole = 0; i < 2; i++) {
                memcpy(page, disk + i * 4096u, 4096);
                whole += ntfs_apply_fixup(page, 4096u, 512u) == NTFS_OK;
            }
            if (whole == 0)
                break;
        }
    TEST_ASSERT_EQ(torn * 100u + cut, 317u, "a whole restart page is left wherever the power goes");

    /* The first page in two places, with somebody else's cluster between them. */
    memset(s_ntfs_disk, 0xAA, sizeof(s_ntfs_disk));
    vol.cluster_size = 1024;
    vol.sectors_per_cluster = 2;
    runs[0].lcn = 16;
    runs[0].length = 1;
    runs[1].vcn_start = 1;
    runs[1].lcn = 20;
    runs[1].length = 7;
    vol.log_run_count = 2;
    ntfs_t_restart_page(page, 7);
    memcpy(disk, page, 1024);
    memcpy(disk + 4096, page + 1024, 3072);
    TEST_ASSERT_EQ(ntfs_log_set_restart(&vol, 9, 0), NTFS_OK, "a page in two places is updated");
    TEST_ASSERT_EQ(ntfs_t_others(disk + 1024, 0xAA, 3072), 0u, "and nothing between them");
    memcpy(page, disk, 1024);
    memcpy(page + 1024, disk + 4096, 3072);
    TEST_ASSERT_EQ(ntfs_apply_fixup(page, 4096u, 512u), NTFS_OK, "it is whole");
    TEST_ASSERT_EQ(page[0x30], 9u, "with the new LSN");

    ntfs_t_restart_page(page, 7);
    ntfs_put16(page + 0x18, 0x28u);
    TEST_ASSERT_EQ(ntfs_log_restart_area(page), -1, "a restart area over the fixups is refused");
    ntfs_put16(page + 0x18, 0x30u);
    ntfs_put16(page + 0x38, 1);
    ntfs_put16(page + 0x46, 0xFF0u);
    TEST_ASSERT_EQ(ntfs_log_restart_area(page), -1, "so is one whose client lies past the page");

    /* Both copies sound, and the second read of the better one torn. */
    vol.log_run_count = 1;
    runs[0].length = 8;
    for (i = 0; i < 2; i++)
        ntfs_t_restart_page(disk + i * 4096u, 7);
    memcpy(image, disk, 8192);
    s_ntfs_tear_read = 3;
    TEST_ASSERT_EQ(ntfs_log_set_restart(&vol, 9, 0), NTFS_ERR_BAD_MAGIC, "a torn second read is not used");
    s_ntfs_tear_read = 0;
    TEST_ASSERT(__builtin_memcmp(image, disk, 8192) == 0, "and changes neither copy");
    memset(disk, 0xFF, 4);
    memset(disk + 4096, 0xFF, 4);
    TEST_ASSERT_EQ(ntfs_log_set_restart(&vol, 9, 0), NTFS_ERR_BAD_MAGIC, "two lost signatures are not an empty log");

    memset(s_ntfs_disk, 0xFF, sizeof(s_ntfs_disk));
    TEST_ASSERT_EQ(ntfs_log_set_restart(&vol, 9, 0), NTFS_ERR_NOT_FOUND, "an emptied log has no restart page");
    dev.read = ntfs_t_read_fails;
    TEST_ASSERT_EQ(ntfs_log_set_restart(&vol, 9, 0), NTFS_ERR_IO, "which is not what an unreadable one says");

    vol.journal_loaded = 1;
    vol.volume_dirty = 1;
    TEST_KLOG_SUPPRESS("ntfs");
    TEST_ASSERT_EQ(ntfs_recovery_replay(&vol), NTFS_ERR_BAD_MAGIC, "a log with no room for records is not scanned");
    vol.log_size = 12288;
    TEST_ASSERT_EQ(ntfs_recovery_replay(&vol), NTFS_ERR_IO, "recovery from an unreadable log fails");
    TEST_ASSERT_EQ(vol.volume_dirty, 1, "and the volume stays dirty");
}

static uint32_t ntfs_t_le32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* A 1 KiB file record at `r`, in use, with its attributes up to `used`. */
static void ntfs_t_record(uint8_t *r, uint32_t used)
{
    memcpy(r, "FILE", 4);
    ntfs_put16(r + 0x04, 0x30);
    ntfs_put16(r + 0x06, 3);
    ntfs_put16(r + 0x14, 0x38);
    ntfs_put16(r + 0x16, 1);
    ntfs_put32(r + 0x18, used);
    ntfs_put32(r + 0x1C, 1024);
    TEST_ASSERT_EQ(ntfs_regenerate_fixup(r, 1024u, 512u), NTFS_OK, "a file record is made");
}

/* The record cache, and reads without it. */
static void test_ntfs_record_cache(void)
{
    static struct ntfs_volume vol;
    static struct blkdev dev;
    static uint8_t rec[1024];
    struct ntfs_mft_header hdr;
    uint8_t *r = s_ntfs_disk + 5u * 1024u;
    uint64_t misses;
    int i;

    s49_ntfs_vol(&vol, &dev);
    dev.read = ntfs_t_disk_read;
    dev.write = ntfs_t_disk_write;
    memset(s_ntfs_disk, 0, sizeof(s_ntfs_disk));
    for (i = 0; i < 2; i++) {
        memset(r + i * 1024, 0x50 + i, 1024);
        ntfs_t_record(r + i * 1024, 0x200);
    }
    TEST_ASSERT_EQ(ntfs_read_mft_record(&vol, 5, rec, &hdr), NTFS_OK, "a record reads with no cache");
    TEST_ASSERT_EQ(ntfs_t_others(rec + 0x40, 0x50, 0x3C0), 0u, "with the ends of its sectors put back");
    r[1022] ^= 0xFFu;
    TEST_ASSERT_EQ(ntfs_read_mft_record(&vol, 5, rec, &hdr), NTFS_ERR_FIXUP, "a torn one is refused with no cache");
    r[1022] ^= 0xFFu;

    TEST_ASSERT_EQ(ntfs_cache_init(&vol, 1), NTFS_OK, "a cache of one record");
    s_ntfs_race = &vol;
    TEST_ASSERT_EQ(ntfs_read_mft_record(&vol, 5, rec, &hdr), NTFS_OK, "a read during a write succeeds");
    s_ntfs_race = NULL;
    misses = vol.mft_cache_misses;
    TEST_ASSERT_EQ(ntfs_read_mft_record(&vol, 5, rec, &hdr), NTFS_OK, "the next read succeeds");
    TEST_ASSERT_EQ(vol.mft_cache_misses, misses + 1u, "and goes to the disk: the old copy was not kept");
    TEST_ASSERT_EQ(ntfs_read_mft_record(&vol, 5, rec, &hdr), NTFS_OK, "one more read succeeds");
    TEST_ASSERT_EQ(vol.mft_cache_misses, misses + 1u, "from the cache");

    ntfs_cache_free(&vol);
}

/* The MFT's own map: which are used, how it grows, and that a refused volume leaves nothing behind. */
static void test_ntfs_mft_map(void)
{
    struct ntfs_volume *vol = kmalloc(sizeof(*vol));
    static struct blkdev dev;
    uint8_t *a = s_ntfs_disk + 0x38;
    struct ntfs_data_run bits;
    uint64_t lba = 0, before, inode;
    uint32_t round;

    TEST_ASSERT(vol != NULL, "a volume is allocated");
    if (!vol)
        return;
    TEST_KLOG_SUPPRESS("ntfs");
    memset(&bits, 0, sizeof(bits));
    bits.lcn = 95;                                    /* the volume's own bitmap, in the last cluster */
    bits.length = 1;
    for (round = 0; round < 5; round++) {
        s49_ntfs_vol(vol, &dev);
        dev.read = ntfs_t_disk_read;
        dev.write = ntfs_t_disk_write;
        vol->cluster_size = 512;
        vol->sectors_per_cluster = 1;
        vol->total_clusters = 96;
        vol->total_sectors = 96;
        vol->bitmap_size = 12;
        vol->bitmap_runs = &bits;
        vol->bitmap_run_count = 1;
        memset(s49_ntfs_bitmap, 0, sizeof(s49_ntfs_bitmap));
        memset(s49_ntfs_bitmap, 0xFF, 7);             /* 56 of the 96 clusters are in use */
        memset(s_ntfs_disk, 0, sizeof(s_ntfs_disk));
        memset(s_ntfs_disk + 50u * 512u, 0xFF, 3);    /* the bits of 24 records, all taken */

        /* 24 records in clusters 0 to 47, or a map that starts at cluster 1, or one with a hole. */
        ntfs_t_run_attr(a, round == 0 ? 1 : 0, 1, 48, round == 0 ? 1 : 0);
        ntfs_put32(a + 0x04, round == 3 ? 0x44 : 0x48);
        ntfs_put32(a + 0x28, 48u * 512u);
        ntfs_put32(a + 0x30, 48u * 512u);
        ntfs_put32(a + 0x38, 48u * 512u);
        if (round == 1) {
            a[0x40] = 0x01;
            a[0x42] = 0;
        } else if (round != 0) {
            a[0x42] = 0;
        }
        a += ntfs_t_le32(a + 0x04);
        ntfs_t_run_attr(a, 0, 1, 1, 50);
        a[0] = 0xB0;
        ntfs_put32(a + 0x30, 3);
        ntfs_put32(a + 0x38, 3);
        ntfs_put32(a + ntfs_t_le32(a + 0x04), 0xFFFFFFFFu);
        ntfs_t_record(s_ntfs_disk, (uint32_t)(a - s_ntfs_disk) + ntfs_t_le32(a + 0x04) + 8u);
        a = s_ntfs_disk + 0x38;

        if (round < 2) {
            TEST_ASSERT(ntfs_mft_alloc_load(vol) != NTFS_OK, "a map that is not the MFT's start is refused");
            TEST_ASSERT_EQ(vol->mft_data_run_count, 0, "and is not used");
            continue;
        }
        TEST_ASSERT_EQ(ntfs_mft_alloc_load(vol), NTFS_OK, "a sound map loads");
        TEST_ASSERT_EQ(ntfs_mft_inode_to_lba(vol, 23, &lba), 0, "its last record is found");
        TEST_ASSERT_EQ(lba, 46ull, "in its place");
        TEST_ASSERT(ntfs_mft_inode_to_lba(vol, 24, &lba) != 0, "and none after it");
        s_ntfs_writes_left = round == 4 ? 18u : 0xFFFFFFFFu; /* the new records are written, the map is not */
        inode = ntfs_alloc_mft_record(vol, 0);
        s_ntfs_writes_left = 0xFFFFFFFFu;
        TEST_ASSERT_EQ(inode, round == 2 ? 24ull : 0ull, "a new record only when the new map is on the disk");
        TEST_ASSERT_EQ(vol->mft_total_records, round == 2 ? 32ull : 24ull, "the count follows the map");
        TEST_ASSERT_EQ(ntfs_mft_inode_to_lba(vol, 24, &lba) == 0, round == 2, "and so does the place of record 24");
        TEST_ASSERT_EQ(s49_ntfs_bitmap[7], round == 3 ? 0u : 0xFFu, "clusters the disk may name stay taken");
        kfree(vol->mft_data_runs);
        kfree(vol->mft_bitmap_runs);
        vol->mft_data_runs = NULL;
        vol->mft_bitmap_runs = NULL;
        vol->mft_data_run_count = 0;
        if (round == 2) {
            TEST_ASSERT_EQ(ntfs_mft_alloc_load(vol), NTFS_OK, "the grown map loads from the disk");
            TEST_ASSERT_EQ(vol->mft_total_records, 32ull, "with every record");
            kfree(vol->mft_data_runs);
            kfree(vol->mft_bitmap_runs);
        }
    }

    s49_ntfs_vol(vol, &dev);
    TEST_ASSERT_EQ(ntfs_cache_init(vol, 4), NTFS_OK, "a cache");
    vol->mft_data_runs = kmalloc(64);
    vol->mft_bitmap_runs = kmalloc(64);
    vol->bitmap_runs = kmalloc(64);
    vol->log_runs = kmalloc(64);
    before = pmm_get_free_frames();
    vol->bitmap_data_pages = 40;
    vol->bitmap_data = mm_phys_to_hhdm(pmm_alloc_contiguous(40));
    vol->upcase_table = mm_phys_to_hhdm(pmm_alloc_contiguous(32));
    ntfs_volume_free(vol);
    TEST_ASSERT(pmm_get_free_frames() + 8u > before, "a volume given up gives back its 72 pages");
}

/* Recovery of one change to file record 5: its log page, the change and what became of it. */
static void test_ntfs_recovery_all_or_dirty(void)
{
    static struct ntfs_volume vol;
    static struct blkdev dev;
    static uint8_t rec[1024], before[1024];
    struct ntfs_data_run mft, log;
    struct ntfs_mft_header hdr;
    uint8_t *page = s_ntfs_disk + 6u * 4096u, *r = page + 0x40, *c = r + 0x50 + 0x190, *v = s_ntfs_disk + 3u * 1024u;
    uint32_t round, reads;
    int want, rc;

    TEST_KLOG_SUPPRESS("ntfs");
    for (round = 0; round < 6; round++) {
        s49_ntfs_vol(&vol, &dev);
        dev.read = ntfs_t_disk_read;
        dev.write = ntfs_t_disk_write;
        memset(&mft, 0, sizeof(mft));
        mft.length = 4;
        log = mft;
        log.lcn = 4;
        log.length = 3;
        vol.mft_data_runs = &mft;
        vol.mft_data_run_count = 1;
        vol.log_runs = &log;
        vol.log_run_count = 1;
        vol.log_size = 12288;
        vol.log_page_size = 4096;
        vol.log_data_start = 8192;
        vol.log_current_lsn = 9;
        vol.journal_loaded = 1;
        vol.volume_dirty = 1;

        memset(s_ntfs_disk, 0, sizeof(s_ntfs_disk));
        ntfs_t_restart_page(s_ntfs_disk + 4u * 4096u, 7);
        ntfs_t_restart_page(s_ntfs_disk + 5u * 4096u, 7);
        v[0x38] = 0x70;                               /* the volume's record says it is dirty */
        ntfs_put32(v + 0x3C, 0x28);
        ntfs_put32(v + 0x48, 12);
        ntfs_put16(v + 0x4C, 0x18);
        ntfs_put16(v + 0x5A, 1);
        ntfs_put32(v + 0x60, 0xFFFFFFFFu);
        ntfs_t_record(v, 0x68);
        ntfs_put32(s_ntfs_disk + 5u * 1024u + 0x38, 0xFFFFFFFFu);
        ntfs_t_record(s_ntfs_disk + 5u * 1024u, 0x40);

        memcpy(page, "RCRD", 4);
        ntfs_put16(page + 0x04, 0x28);
        ntfs_put16(page + 0x06, 9);
        r[0] = 8;                                     /* 400 bytes at 0x80 of record 5, over a sector's end */
        ntfs_put32(r + 0x18, 0x190);
        ntfs_put16(r + 0x1E, 1);
        r[0x20] = 1;
        ntfs_put16(r + 0x28, round == 4 ? 0x13 : 0x07);
        ntfs_put16(r + 0x2A, 0x07);
        ntfs_put16(r + 0x2C, 0x50);
        ntfs_put16(r + 0x2E, 0x190);
        ntfs_put16(r + 0x30, 0x50);
        ntfs_put16(r + 0x32, 0x190);
        ntfs_put16(r + 0x38, 0x80);
        r[0x48] = 5;
        memset(r + 0x50, 0x66, 0x190);
        if (round != 1) {                             /* round 1: never committed, so it is undone */
            c[0] = 9;
            ntfs_put16(c + 0x1E, 1);
            c[0x20] = 1;
        }
        TEST_ASSERT_EQ(ntfs_regenerate_fixup(page, 4096u, 512u), NTFS_OK, "the log page is made");
        if (round == 2)
            page[1022] ^= 0xFFu;
        memcpy(before, s_ntfs_disk + 4u * 4096u, 1024);

        reads = round == 3 ? 1u : 0xFFFFFFFFu;        /* the scan reads its page, the change cannot */
        s_ntfs_reads_left = reads;
        s_ntfs_writes_left = round == 5 ? 0u : 0xFFFFFFFFu;
        rc = ntfs_recovery_replay(&vol);
        s_ntfs_reads_left = 0xFFFFFFFFu;
        s_ntfs_writes_left = 0xFFFFFFFFu;
        want = round < 2 ? NTFS_OK : round == 2 ? NTFS_ERR_FIXUP : round == 4 ? NTFS_ERR_BAD_RECORD : NTFS_ERR_IO;
        TEST_ASSERT_EQ(rc, want, "recovery succeeds only when all of it did");
        TEST_ASSERT_EQ(vol.volume_dirty, round < 2 ? 0 : 1, "and only then is the volume clean");
        TEST_ASSERT_EQ(ntfs_read_mft_record(&vol, 3, rec, &hdr), NTFS_OK, "the volume's record is whole");
        TEST_ASSERT_EQ(rec[0x5A], round < 2 ? 0u : 1u, "and says the same");
        TEST_ASSERT_EQ(rec[0x1FE] | rec[0x1FF], 0u, "with its own bytes at the end of a sector");
        TEST_ASSERT_EQ(__builtin_memcmp(before, s_ntfs_disk + 4u * 4096u, 1024) != 0, round < 2,
                       "the log is reset only then");
        if (round < 2) {
            TEST_ASSERT_EQ(ntfs_read_mft_record(&vol, 5, rec, &hdr), NTFS_OK, "the changed record is whole");
            TEST_ASSERT_EQ(ntfs_t_others(rec + 0x80, 0x66, 0x190), 0u, "with every logged byte");
        }
    }
}

/* What a read-only NTFS volume says of itself: its serial, flags and name.
 * Its bitmap counts 920 free clusters whole, but the sizes are refused until
 * the loader proves that bitmap is the volume's (05-storage-filesystems TODO-02). */
static void test_ntfs_volume_info_counts_whole(void)
{
    static struct ntfs_volume vol;
    static struct blkdev dev;
    struct vfs_volume_info vi;

    s49_ntfs_vol(&vol, &dev);
    TEST_ASSERT_EQ(ntfs_get_free_space(&vol), 920ull, "the bitmap counts 920 free clusters");
    TEST_ASSERT_EQ(vol.free_exact, 1u, "a count of the whole bitmap");
    TEST_ASSERT_EQ(ntfs_volume_info(&vol, &vi, VFS_VOLINFO_SIZE), -1, "the sizes are not yet given");
    TEST_ASSERT_EQ(ntfs_volume_info(&vol, &vi, 0), 0, "the volume's identity is");
    TEST_ASSERT_EQ(vi.serial, 0x55667788u, "the serial's low half, as NT reports it");
    TEST_ASSERT(vi.fs_flags & VFS_FS_READ_ONLY, "a read-only volume");
    TEST_ASSERT_EQ(vi.max_component, 255u, "a name is 255 characters at most");
    TEST_ASSERT(__builtin_memcmp(vi.fs_name, "NTFS", 5) == 0, "named NTFS");

    /* 1003 clusters: the last byte holds three, the five above them padding
     * that reads free here and is not counted. */
    vol.total_clusters = 1003u;
    vol.bitmap_size = 126u;
    s49_ntfs_bitmap[125] = 0x02u;
    TEST_ASSERT_EQ(ntfs_get_free_space(&vol), 922ull, "the last byte counts its three clusters only");
}

/* A bitmap the runs fill only in part (124 of 125 bytes held) has no count:
 * not at the scan, and not at the mount-time recount, which once took the
 * bytes it had as the whole. The buffer the load reads into is whole clusters. */
static void test_ntfs_short_bitmap_has_no_count(void)
{
    static struct ntfs_volume vol;
    static struct blkdev dev;

    s49_ntfs_vol(&vol, &dev);
    vol.bitmap_size = 124u;
    vol.free_clusters = 500u;   /* a prefix a partial scan once left */
    TEST_ASSERT_EQ(ntfs_get_free_space(&vol), 0ull, "a scan short of the volume gives no count");
    TEST_ASSERT_EQ(vol.free_exact, 0u, "and is no count");
    (void)ntfs_load_sysfiles(&vol);
    TEST_ASSERT_EQ(vol.free_exact, 0u, "nor is the mount-time recount");
    vol.bitmap_data = (uint8_t *)0;
    vol.upcase_table = (uint16_t *)0;

    TEST_ASSERT_EQ(ntfs_bitmap_buffer_bytes(125u, 8192u), 8192ull, "a bitmap in one 8 KiB cluster takes the cluster");
    TEST_ASSERT_EQ(ntfs_bitmap_buffer_bytes(8193u, 8192u), 16384ull, "a byte more takes two");
    TEST_ASSERT_EQ(ntfs_bitmap_buffer_bytes(4096u, 4096u), 4096ull, "an exact cluster takes one");
    TEST_ASSERT_EQ(ntfs_bitmap_buffer_bytes(0u, 4096u), 0ull, "an empty bitmap is no size");
    TEST_ASSERT_EQ(ntfs_bitmap_buffer_bytes(125u, 0u), 0ull, "nor is a cluster of no bytes");
    TEST_ASSERT_EQ(ntfs_bitmap_buffer_bytes(NTFS_BITMAP_MAX_BYTES + 1u, 4096u), 0ull,
                   "nor a bitmap past 2^32 clusters");
}

void test_register_ntfs_parse(void)
{
    test_suite_register_cat("ntfs: volume facts only from a whole count", test_ntfs_volume_info_counts_whole,
                            TEST_CAT_FS);
    test_suite_register_cat("ntfs: a short bitmap has no count", test_ntfs_short_bitmap_has_no_count,
                            TEST_CAT_FS);
    test_suite_register_cat("ntfs: a read-only volume refuses every changing open",
                            test_ntfs_read_only_open_policy, TEST_CAT_FS);
    test_suite_register_cat("ntfs: lost child blocks fail the walk",
                            test_ntfs_lost_child_blocks_fail_walk, TEST_CAT_FS);
    test_suite_register_cat("ntfs: held nodes keep their slot",
                            test_ntfs_held_nodes_keep_their_slot, TEST_CAT_FS);
    test_suite_register_cat("ntfs: a listing needs no node per entry",
                            test_ntfs_listing_metadata_without_nodes, TEST_CAT_FS);
    test_suite_register_cat("ntfs: extension lookup without an owner",
                            test_ntfs_attr_find_ext_without_owner, TEST_CAT_FS);
    test_suite_register_cat("ntfs: a partial read of a large cluster",
                            test_ntfs_partial_read_of_large_cluster, TEST_CAT_FS);
    test_suite_register_cat("ntfs: a restart page fits its buffer", test_ntfs_log_restart_area, TEST_CAT_FS);
    test_suite_register_cat("ntfs: closing the journal keeps damage", test_ntfs_journal_close, TEST_CAT_FS);
    test_suite_register_cat("ntfs: damage is an error, not an end", test_ntfs_damage_is_an_error, TEST_CAT_FS);
    test_suite_register_cat("ntfs: a restart page survives a cut", test_ntfs_restart_survives_a_cut, TEST_CAT_FS);
    test_suite_register_cat("ntfs: the record cache keeps records apart", test_ntfs_record_cache, TEST_CAT_FS);
    test_suite_register_cat("ntfs: the MFT map is whole or unused", test_ntfs_mft_map, TEST_CAT_FS);
    test_suite_register_cat("ntfs: recovery is whole or stays dirty", test_ntfs_recovery_all_or_dirty, TEST_CAT_FS);
    test_suite_register_cat("ntfs: a damaged run is refused", test_ntfs_damaged_run_is_refused, TEST_CAT_FS);
    test_suite_register_cat("ntfs: an unwritten part reads as zeros",
        test_ntfs_unwritten_part_reads_zero, TEST_CAT_FS);
    test_suite_register_cat("ntfs: index entry short stream",
                            test_ntfs_index_entry_short_stream, TEST_CAT_FS);
    test_suite_register_cat("ntfs: index entry sentinel",
                            test_ntfs_index_entry_sentinel, TEST_CAT_FS);
}

#endif /* KERNEL_TESTS */
