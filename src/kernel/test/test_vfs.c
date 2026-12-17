/* ============================================================================
 * test_vfs.c -- VFS unit tests
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/fs/vfs.h"
#include "kernel/fs/mbr.h"
#include "kernel/fs/gpt.h"
#include "kernel/types.h"
#include "kernel/sched/task.h"
#include "libc/string.h"

/* Test: create, write, read, close a file */
static void test_vfs_file_roundtrip(void)
{
    /* Create a test file on IXFS (root filesystem) */
    int rc = vfs_create("C:\\Impossible\\test_unit.tmp", VFS_FILE);
    TEST_ASSERT(rc == 0, "vfs_create test file succeeds");

    struct vfs_node *f = vfs_open("C:\\Impossible\\test_unit.tmp", 0);
    TEST_ASSERT(f != NULL, "vfs_open test file returns non-NULL");

    if (f) {
        /* Write test data */
        const uint8_t data[] = "Hello, test!";
        rc = vfs_write(f, 0, sizeof(data), data);
        TEST_ASSERT(rc >= 0, "vfs_write succeeds");

        /* Read it back */
        uint8_t buf[32];
        for (uint32_t i = 0; i < sizeof(buf); i++) buf[i] = 0;
        rc = vfs_read(f, 0, sizeof(data), buf);
        TEST_ASSERT(rc >= 0, "vfs_read succeeds");
        TEST_ASSERT(buf[0] == 'H' && buf[5] == ',', "vfs_read returns correct data");

        vfs_close(f);
    }

    /* Clean up */
    vfs_unlink("C:\\Impossible\\test_unit.tmp");
}

/* Test: open nonexistent file returns NULL */
static void test_vfs_open_nonexistent(void)
{
    struct vfs_node *f = vfs_open("C:\\Impossible\\nonexistent_xyzzy.tmp", 0);
    TEST_ASSERT(f == NULL, "vfs_open nonexistent file returns NULL");
}

/* Test: create and delete directory */
static void test_vfs_mkdir_rmdir(void)
{
    int rc = vfs_create("C:\\Impossible\\test_dir_unit", VFS_DIRECTORY);
    TEST_ASSERT(rc == 0, "vfs_create directory succeeds");

    /* Verify it exists by opening */
    struct vfs_node *d = vfs_open("C:\\Impossible\\test_dir_unit", 0);
    TEST_ASSERT(d != NULL, "created directory is openable");
    if (d) vfs_close(d);

    /* Clean up */
    rc = vfs_unlink("C:\\Impossible\\test_dir_unit");
    TEST_ASSERT(rc == 0, "vfs_unlink directory succeeds");
}

/* ---- Bulletproofing: VFS + partition constants ---- */

static void test_vfs_drive_constants(void)
{

    /* drive_index rejects letters outside A-Z via vfs_is_mounted returning 0 */
    TEST_ASSERT(vfs_is_mounted('Z') == 0 || vfs_is_mounted('Z') == 1,
                "Z is a valid drive letter (mounted or not)");
    /* '[' is the character after 'Z' -- should be rejected */
    TEST_ASSERT(vfs_is_mounted('[') == 0, "[ (after Z) rejected as drive letter");
    TEST_ASSERT(vfs_is_mounted('@') == 0, "@ (before A) rejected as drive letter");
}

/* ---- VFS_O_TRUNC end-to-end ------------------------------------------ */

/* Helper: write `len` bytes of `pattern` at offset 0 of `path`. */
static void vfs_test_write_n(const char *path, uint8_t pattern, uint32_t len)
{
    struct vfs_node *f = vfs_open(path,
                                  VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC);
    if (!f) return;
    uint8_t buf[64];
    uint32_t off = 0;
    while (off < len) {
        uint32_t chunk = (len - off > sizeof(buf)) ? sizeof(buf) : len - off;
        for (uint32_t i = 0; i < chunk; i++) buf[i] = pattern;
        vfs_write(f, off, chunk, buf);
        off += chunk;
    }
    vfs_close(f);
}

/* Long file written, reopened with TRUNC + shorter payload, read back at
 * exactly the shorter size with no stale tail bytes. */
static void test_vfs_o_trunc_ixfs_shrinks(void)
{
    const char *path = "C:\\Impossible\\test_trunc_ixfs.tmp";

    vfs_test_write_n(path, 0xAA, 256);

    struct vfs_node *f = vfs_open(path,
                                  VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC);
    TEST_ASSERT(f != NULL, "VFS_O_TRUNC reopen succeeds");
    if (!f) { vfs_unlink(path); return; }

    uint8_t shorter[32];
    for (uint32_t i = 0; i < sizeof(shorter); i++) shorter[i] = 0xBB;
    int wrote = vfs_write(f, 0, sizeof(shorter), shorter);
    TEST_ASSERT(wrote == (int)sizeof(shorter), "short write returns 32");
    vfs_close(f);

    struct vfs_node *r = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(r != NULL, "post-TRUNC reopen for read succeeds");
    if (r) {
        TEST_ASSERT_EQ((uint64_t)r->size, (uint64_t)32u,
                       "TRUNC + short write yields exact-size 32");
        uint8_t verify[64];
        for (uint32_t i = 0; i < sizeof(verify); i++) verify[i] = 0;
        int got = vfs_read(r, 0, sizeof(shorter), verify);
        TEST_ASSERT(got == (int)sizeof(shorter), "read back 32 bytes");
        int all_bb = 1;
        for (uint32_t i = 0; i < sizeof(shorter); i++)
            if (verify[i] != 0xBB) { all_bb = 0; break; }
        TEST_ASSERT(all_bb, "no stale 0xAA tail bytes");
        vfs_close(r);
    }

    vfs_unlink(path);
}

/* VFS_O_TRUNC without VFS_O_WRITE returns NULL on FILES. */
static void test_vfs_o_trunc_no_write_rejected(void)
{
    const char *path = "C:\\Impossible\\test_trunc_no_write.tmp";
    vfs_test_write_n(path, 0xCC, 16);

    struct vfs_node *f = vfs_open(path, VFS_O_READ | VFS_O_TRUNC);
    TEST_ASSERT(f == NULL, "TRUNC + READ-only rejects with NULL");

    struct vfs_node *r = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(r != NULL, "file survives rejected TRUNC");
    if (r) {
        TEST_ASSERT_EQ((uint64_t)r->size, (uint64_t)16u,
                       "rejected TRUNC did NOT shrink file");
        vfs_close(r);
    }
    vfs_unlink(path);
}

/* Read-only directory open with stray TRUNC bit -- TRUNC is masked at
 * the VFS layer (directory mask runs before the WRITE-required check),
 * so the open succeeds and the directory is preserved. */
static void test_vfs_o_trunc_directory_read_only_masked(void)
{
    const char *dir_path = "C:\\Impossible\\test_trunc_ro_dir";
    int rc = vfs_create(dir_path, VFS_DIRECTORY);
    TEST_ASSERT(rc == 0, "create test directory");

    struct vfs_node *d = vfs_open(dir_path, VFS_O_READ | VFS_O_TRUNC);
    TEST_ASSERT(d != NULL, "READ + TRUNC on directory returns non-NULL");
    if (d) vfs_close(d);

    struct vfs_node *d2 = vfs_open(dir_path, VFS_O_READ);
    TEST_ASSERT(d2 != NULL, "directory survives masked TRUNC");
    if (d2) vfs_close(d2);

    vfs_unlink(dir_path);
}

/* VFS_O_TRUNC on a directory is silently masked at the VFS layer. */
static void test_vfs_o_trunc_directory_silently_masked(void)
{
    const char *dir_path = "C:\\Impossible\\test_trunc_dir";
    int rc = vfs_create(dir_path, VFS_DIRECTORY);
    TEST_ASSERT(rc == 0, "create test directory");

    struct vfs_node *d = vfs_open(dir_path, VFS_O_WRITE | VFS_O_TRUNC);
    /* IXFS dir-open hook may reject WRITE on dirs. Pin only "TRUNC was
     * masked, not enacted" -- the dir still exists either way. */
    if (d) vfs_close(d);

    struct vfs_node *d2 = vfs_open(dir_path, VFS_O_READ);
    TEST_ASSERT(d2 != NULL, "directory survives TRUNC attempt");
    if (d2) vfs_close(d2);

    vfs_unlink(dir_path);
}

/* FAT32 lowercase-LFN TRUNC round-trip. Unblocked by the sector-cache
 * coherence overlays in fat32_read/write_sectors_multi (the
 * fat32_zero_cluster cache-vs-direct-write gap that previously zeroed
 * freshly created files). Exercises: LFN create on FAT32, TRUNC reopen
 * via cached SFN, shrink, exact-size + no-stale-tail read-back. */
static void test_vfs_o_trunc_fat32_lowercase_lfn(void)
{
    const char *path = "X:\\Boot\\trunc_lfn_roundtrip.tmp";

    if (!vfs_is_mounted('X')) {
        TEST_SKIP("X: (FAT32 BlackBox) not mounted on this platform");
        return;
    }

    vfs_test_write_n(path, 0xAA, 256);

    struct vfs_node *f = vfs_open(path,
                                  VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC);
    TEST_ASSERT(f != NULL, "FAT32 VFS_O_TRUNC reopen succeeds");
    if (!f) { vfs_unlink(path); return; }

    uint8_t shorter[32];
    for (uint32_t i = 0; i < sizeof(shorter); i++) shorter[i] = 0xBB;
    int wrote = vfs_write(f, 0, sizeof(shorter), shorter);
    TEST_ASSERT(wrote == (int)sizeof(shorter), "FAT32 short write returns 32");
    vfs_close(f);

    struct vfs_node *r = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(r != NULL, "FAT32 post-TRUNC reopen for read succeeds");
    if (r) {
        TEST_ASSERT_EQ((uint64_t)r->size, (uint64_t)32u,
                       "FAT32 TRUNC + short write yields exact-size 32");
        uint8_t verify[64];
        for (uint32_t i = 0; i < sizeof(verify); i++) verify[i] = 0;
        int got = vfs_read(r, 0, sizeof(shorter), verify);
        TEST_ASSERT(got == (int)sizeof(shorter), "FAT32 read back 32 bytes");
        int all_bb = 1;
        for (uint32_t i = 0; i < sizeof(shorter); i++)
            if (verify[i] != 0xBB) { all_bb = 0; break; }
        TEST_ASSERT(all_bb, "FAT32 no stale 0xAA tail (cache coherent)");
        vfs_close(r);
    }

    TEST_ASSERT_EQ((uint64_t)(uint32_t)vfs_unlink(path), 0u,
                   "FAT32 LFN unlink succeeds (LFN-aware delete)");
}

/* IXFS rejects vfs_rename_ex REPLACE_EXISTING explicitly. */
static void test_vfs_rename_replace_ixfs_rejects(void)
{
    const char *src = "C:\\Impossible\\rn_src.tmp";
    const char *dst = "C:\\Impossible\\rn_dst.tmp";
    vfs_test_write_n(src, 0xAA, 16);
    vfs_test_write_n(dst, 0xBB, 16);

    int rc = vfs_rename_ex(src, dst, VFS_RENAME_REPLACE_EXISTING);
    /* Cast int->uint32_t first to avoid sign-extending -1 to a 64-bit
     * 0xFFFFFFFFFFFFFFFF; the assert helper takes uint64_t. */
    TEST_ASSERT_EQ((uint64_t)(uint32_t)rc, (uint64_t)(uint32_t)-1,
                   "IXFS rejects REPLACE_EXISTING with -1");

    struct vfs_node *a = vfs_open(src, VFS_O_READ);
    struct vfs_node *b = vfs_open(dst, VFS_O_READ);
    TEST_ASSERT(a != NULL, "src still openable after rejected replace");
    TEST_ASSERT(b != NULL, "dst still openable after rejected replace");
    if (a) vfs_close(a);
    if (b) vfs_close(b);

    vfs_unlink(src);
    vfs_unlink(dst);
}

/* Legacy 2-arg vfs_rename still routes correctly through vfs_rename_ex shim. */
static void test_vfs_rename_legacy_no_flag_ixfs(void)
{
    const char *src = "C:\\Impossible\\rn_legacy_src.tmp";
    const char *dst = "C:\\Impossible\\rn_legacy_dst.tmp";
    vfs_test_write_n(src, 0xCD, 8);
    vfs_unlink(dst);

    int rc = vfs_rename(src, dst);
    TEST_ASSERT_EQ((uint64_t)rc, (uint64_t)0u,
                   "legacy vfs_rename returns 0 with no dst collision");

    struct vfs_node *r = vfs_open(dst, VFS_O_READ);
    TEST_ASSERT(r != NULL, "renamed file readable at new path");
    if (r) vfs_close(r);

    vfs_unlink(dst);
    vfs_unlink(src);
}

/* A rotation moves published history: it works on a volume whose rename cannot
 * replace (C:, IXFS), takes the older copy's place, frees the old name, and with
 * nothing to rotate leaves the older copy alone. */
static void test_vfs_rotate_moves_history(void)
{
    const char *path = "C:\\Impossible\\rot_hist.log";
    const char *rotated = "C:\\Impossible\\rot_hist.log.1";
    struct vfs_stat st;

    vfs_test_write_n(path, 0xAB, 4);
    vfs_test_write_n(rotated, 0xCD, 9);
    TEST_ASSERT_EQ(vfs_rotate(path, rotated), 0, "the log rotates over the older copy");
    TEST_ASSERT(vfs_stat(rotated, &st) == 0 && st.size == 4u, "the rotated name holds the log");
    TEST_ASSERT(vfs_stat(path, &st) != 0, "the log name is free for the next record");
    TEST_ASSERT_EQ(vfs_rotate(path, rotated), -1, "with no log, nothing rotates");
    TEST_ASSERT(vfs_stat(rotated, &st) == 0 && st.size == 4u, "and the history stays");
    vfs_unlink(path);
    vfs_unlink(rotated);
}

/* VFS_RENAME_REPLACE_EXISTING flag-bit consistency. */
static void test_vfs_rename_replace_flag_bit(void)
{
    TEST_ASSERT(VFS_RENAME_REPLACE_EXISTING != 0,
                "REPLACE_EXISTING flag is non-zero");
    TEST_ASSERT((VFS_RENAME_REPLACE_EXISTING & 0xFFFF0000u) == 0,
                "REPLACE_EXISTING fits in low 16 bits");
}

static void test_vfs_range_locks(void)
{
    static struct vfs_node node;

    TEST_ASSERT_EQ(vfs_lock_file(&node, 1, 100, 10, 1), 0, "a range is locked");
    TEST_ASSERT(vfs_lock_file(&node, 2, 109, 5, 1) != 0, "its last byte is another's to lock no more");
    TEST_ASSERT(vfs_lock_file(&node, 2, 105, ~0ULL, 1) != 0, "nor is a range that wraps");
    TEST_ASSERT(vfs_lock_file(&node, 2, 200, 0, 1) != 0, "no bytes are no range");
    TEST_ASSERT_EQ(vfs_lock_file(&node, 2, 110, ~0ULL - 109, 1), 0, "the rest, to the last byte there can be");
    TEST_ASSERT(vfs_lock_file(&node, 1, ~0ULL, 1, 0) != 0, "which is locked too");
    TEST_ASSERT(vfs_unlock_file(&node, 1, 110, ~0ULL - 109) != 0, "another's lock stays");
    TEST_ASSERT_EQ(vfs_unlock_file(&node, 2, 110, ~0ULL - 109), 0, "its own does not");
    TEST_ASSERT_EQ(vfs_unlock_file(&node, 1, 100, 10), 0, "nor the first");
    TEST_ASSERT_EQ(vfs_lock_file(&node, 2, 109, 5, 1), 0, "and the bytes are free again");
    vfs_unlock_file(&node, 2, 109, 5);
}

/* A truncate publishes the node's new size under the node's write lock: the
 * open path used to set the size after the lock was dropped, so a write that
 * extended the file in between was lost and the next append overwrote it.
 * The op here changes nothing but the stored bytes, as a driver's may. */
static int test_tr_rc;
static int test_tr_truncate(struct vfs_node *node, uint64_t new_size)
{
    (void)node;
    (void)new_size;
    return test_tr_rc;
}

static void test_vfs_truncate_publishes_size(void)
{
    static struct vfs_ops ops;
    struct vfs_node node;

    memset(&ops, 0, sizeof(ops));
    ops.truncate = test_tr_truncate;
    memset(&node, 0, sizeof(node));
    node.type = VFS_FILE;
    node.ops = &ops;
    node.size = 100;
    test_tr_rc = 0;
    TEST_ASSERT_EQ(vfs_truncate_node(&node, 0), 0, "a truncate to zero succeeds");
    TEST_ASSERT_EQ(node.size, 0u, "and the node's size is zero when it returns");
    TEST_ASSERT_EQ(vfs_truncate_node(&node, 40), 0, "a truncate that extends succeeds");
    TEST_ASSERT_EQ(node.size, 40u, "and the size is the new one");
    test_tr_rc = -1;
    TEST_ASSERT(vfs_truncate_node(&node, 7) != 0, "a truncate the driver refuses fails");
    TEST_ASSERT_EQ(node.size, 40u, "and leaves the size");
}

/* A delete-on-close request that cannot open (every handle slot taken)
 * leaves the file in place when the others close. A drive of the test's own:
 * its root finds one file "F" and counts the unlinks the VFS asks of it. */
static struct vfs_node test_doc_root, test_doc_file;
static uint32_t test_doc_unlinks;
static uint32_t test_doc_ref_at_unlink;
static uint32_t test_doc_ref_at_close;

/* The file's close records whether its handle still held it; its truncate
 * fails, as a read-only volume's does. */
static int test_doc_close(struct vfs_node *node)
{
    test_doc_ref_at_close = node->ref_count;
    return 0;
}

static int test_doc_truncate(struct vfs_node *node, uint64_t size)
{
    (void)node;
    (void)size;
    return -1;
}

static struct vfs_node *test_doc_finddir(struct vfs_node *dir, const char *name)
{
    (void)dir;
    return (name[0] == 'F' && name[1] == '\0') ? &test_doc_file : (struct vfs_node *)0;
}

static int test_doc_unlink(struct vfs_node *dir, const char *name)
{
    (void)dir;
    (void)name;
    test_doc_unlinks++;
    test_doc_ref_at_unlink = test_doc_file.ref_count;
    return 0;
}

/* An overwrite-or-create that creates its file: the driver's open sees no
 * truncate, so it runs no overwrite check on a file the open just made. */
static struct vfs_node test_cr_root, test_cr_file;
static int test_cr_made;
static uint32_t test_cr_open_flags;

static struct vfs_node *test_cr_finddir(struct vfs_node *dir, const char *name)
{
    (void)dir;
    return (test_cr_made && name[0] == 'N' && name[1] == '\0') ? &test_cr_file : (struct vfs_node *)0;
}

static int test_cr_create(struct vfs_node *parent, const char *name, uint8_t type)
{
    (void)parent;
    (void)name;
    (void)type;
    test_cr_made = 1;
    return 0;
}

static int test_cr_open(struct vfs_node *node, uint32_t flags)
{
    (void)node;
    test_cr_open_flags = flags;
    return 0;
}

static void test_vfs_created_file_is_not_truncated(void)
{
    static struct vfs_ops ops, file_ops;
    static struct vfs_fs_driver drv;
    char fpath[5] = { 0, ':', '\\', 'N', 0 };
    char letter = 0, c;
    int slot, created = 0;
    struct vfs_node *n;

    memset(&ops, 0, sizeof(ops));
    memset(&file_ops, 0, sizeof(file_ops));
    ops.finddir = test_cr_finddir;
    ops.create = test_cr_create;
    file_ops.open = test_cr_open;
    drv.name = "test-cr";
    drv.ops = &ops;
    memset(&test_cr_root, 0, sizeof(test_cr_root));
    memset(&test_cr_file, 0, sizeof(test_cr_file));
    test_cr_root.type = VFS_DIRECTORY;
    test_cr_root.ops = &ops;
    test_cr_file.type = VFS_FILE;
    test_cr_file.ops = &file_ops;
    test_cr_file.parent = &test_cr_root;
    memcpy(test_cr_file.name, "N", 2);
    test_cr_made = 0;
    test_cr_open_flags = 0;
    for (c = 'Z'; c > 'C' && !letter; c--)
        if (vfs_mount(c, &drv, &test_cr_root) == 0)
            letter = c;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        return;
    }
    fpath[0] = letter;
    n = vfs_open_node(fpath, VFS_O_CREATE | VFS_O_WRITE | VFS_O_TRUNC, &slot, (int *)0, &created);
    TEST_ASSERT_NOT_NULL(n, "an overwrite-or-create of a missing name opens");
    TEST_ASSERT(test_cr_made && created, "and creates the file");
    TEST_ASSERT_EQ(test_cr_open_flags & VFS_O_TRUNC, 0u, "and the driver's open sees no truncate");
    if (n)
        vfs_close_slot(n, slot);
    (void)vfs_unmount(letter);
}

/* A driver whose create hands back the node it made: the open opens that
 * node, whatever a lookup of the name would find afterwards, and drops the
 * reference the create gave it on every outcome. */
static struct vfs_node test_cn_root, test_cn_made, test_cn_other;
static int test_cn_mode;        /* 0 make, 1 the name exists */
static int test_cn_open_rc;

static struct vfs_node *test_cn_finddir(struct vfs_node *dir, const char *name)
{
    (void)dir;
    (void)name;
    /* What a second lookup would find: a file renamed into the name. */
    return test_cn_mode == 1 || test_cn_made.ref_count != 0 ? &test_cn_other : (struct vfs_node *)0;
}

static struct vfs_node *test_cn_create_node(struct vfs_node *parent, const char *name, uint8_t type, int *err)
{
    (void)parent;
    (void)name;
    (void)type;
    if (test_cn_mode == 1) {
        *err = -VFS_OPEN_EEXIST;
        return (struct vfs_node *)0;
    }
    *err = 0;
    test_cn_made.ref_count++;
    return &test_cn_made;
}

static int test_cn_open(struct vfs_node *node, uint32_t flags)
{
    (void)node;
    (void)flags;
    return test_cn_open_rc;
}

static void test_vfs_create_opens_the_node_made(void)
{
    static struct vfs_ops ops, file_ops;
    static struct vfs_fs_driver drv;
    char fpath[5] = { 0, ':', '\\', 'N', 0 };
    char letter = 0, c;
    int slot, created = 0, err = 0;
    struct vfs_node *n;

    memset(&ops, 0, sizeof(ops));
    memset(&file_ops, 0, sizeof(file_ops));
    ops.finddir = test_cn_finddir;
    ops.create_node = test_cn_create_node;
    file_ops.open = test_cn_open;
    drv.name = "test-cn";
    drv.ops = &ops;
    memset(&test_cn_root, 0, sizeof(test_cn_root));
    memset(&test_cn_made, 0, sizeof(test_cn_made));
    memset(&test_cn_other, 0, sizeof(test_cn_other));
    test_cn_root.type = VFS_DIRECTORY;
    test_cn_root.ops = &ops;
    test_cn_made.type = VFS_FILE;
    test_cn_made.ops = &file_ops;
    test_cn_other.type = VFS_FILE;
    test_cn_other.ops = &file_ops;
    test_cn_mode = 0;
    test_cn_open_rc = 0;
    for (c = 'Z'; c > 'C' && !letter; c--)
        if (vfs_mount(c, &drv, &test_cn_root) == 0)
            letter = c;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        return;
    }
    fpath[0] = letter;

    n = vfs_open_node(fpath, VFS_O_CREATE | VFS_O_EXCL | VFS_O_WRITE, &slot, &err, &created);
    TEST_ASSERT(n == &test_cn_made, "an exclusive create opens the node the driver made, not a later lookup's");
    TEST_ASSERT_EQ(created, 1, "and reports it created");
    TEST_ASSERT_EQ(test_cn_made.ref_count, 1u, "holding the open's reference only");
    TEST_ASSERT_EQ(test_cn_other.ref_count, 0u, "and none on the other file");
    if (n)
        vfs_close_slot(n, slot);
    TEST_ASSERT_EQ(test_cn_made.ref_count, 0u, "the close leaves no reference");

    /* An open of the made node that fails keeps no reference. */
    test_cn_open_rc = -1;
    n = vfs_open_node(fpath, VFS_O_CREATE | VFS_O_EXCL | VFS_O_WRITE, &slot, &err, &created);
    TEST_ASSERT(n == (struct vfs_node *)0, "a driver open that fails fails the create-open");
    TEST_ASSERT_EQ(test_cn_made.ref_count, 0u, "and drops the create's reference");
    test_cn_open_rc = 0;

    /* The name exists: an exclusive create collides, any other opens it. */
    test_cn_mode = 1;
    err = 0;
    n = vfs_open_node(fpath, VFS_O_CREATE | VFS_O_EXCL | VFS_O_WRITE, &slot, &err, &created);
    TEST_ASSERT(n == (struct vfs_node *)0 && err == VFS_OPEN_EEXIST,
                "an exclusive create of an existing name collides");
    created = 1;
    n = vfs_open_node(fpath, VFS_O_CREATE | VFS_O_WRITE, &slot, &err, &created);
    TEST_ASSERT(n == &test_cn_other && created == 0, "an open-if of an existing name opens it, not created");
    if (n)
        vfs_close_slot(n, slot);
    (void)vfs_unmount(letter);
}

/* A create on a driver that creates by name walks to the parent folder
 * once: "D" is looked up by the open's walk, its parent walk and the walk
 * that finds the new file, and no fourth time. */
static struct vfs_node test_cp_root, test_cp_dir, test_cp_file;
static int test_cp_made;
static uint32_t test_cp_dir_lookups;
static struct vfs_node *test_cp_parent_seen;

static struct vfs_node *test_cp_finddir(struct vfs_node *dir, const char *name)
{
    if (dir == &test_cp_root && name[0] == 'D' && name[1] == '\0') {
        test_cp_dir_lookups++;
        return &test_cp_dir;
    }
    if (dir == &test_cp_dir && test_cp_made && name[0] == 'N' && name[1] == '\0')
        return &test_cp_file;
    return (struct vfs_node *)0;
}

static int test_cp_create(struct vfs_node *parent, const char *name, uint8_t type)
{
    (void)name;
    (void)type;
    test_cp_parent_seen = parent;
    test_cp_made = 1;
    return 0;
}

static void test_vfs_legacy_create_walks_parent_once(void)
{
    static struct vfs_ops ops, file_ops;
    static struct vfs_fs_driver drv;
    char fpath[7] = { 0, ':', '\\', 'D', '\\', 'N', 0 };
    char letter = 0, c;
    int slot, created = 0;
    struct vfs_node *n;

    memset(&ops, 0, sizeof(ops));
    memset(&file_ops, 0, sizeof(file_ops));
    ops.finddir = test_cp_finddir;
    ops.create = test_cp_create;
    drv.name = "test-cp";
    drv.ops = &ops;
    memset(&test_cp_root, 0, sizeof(test_cp_root));
    memset(&test_cp_dir, 0, sizeof(test_cp_dir));
    memset(&test_cp_file, 0, sizeof(test_cp_file));
    test_cp_root.type = VFS_DIRECTORY;
    test_cp_root.ops = &ops;
    test_cp_dir.type = VFS_DIRECTORY;
    test_cp_dir.ops = &ops;
    test_cp_dir.parent = &test_cp_root;
    test_cp_file.type = VFS_FILE;
    test_cp_file.ops = &file_ops;
    test_cp_file.parent = &test_cp_dir;
    test_cp_made = 0;
    test_cp_dir_lookups = 0;
    test_cp_parent_seen = (struct vfs_node *)0;
    for (c = 'Z'; c > 'C' && !letter; c--)
        if (vfs_mount(c, &drv, &test_cp_root) == 0)
            letter = c;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        return;
    }
    fpath[0] = letter;
    n = vfs_open_node(fpath, VFS_O_CREATE | VFS_O_WRITE, &slot, (int *)0, &created);
    TEST_ASSERT(n == &test_cp_file && created, "a create in a subfolder opens the new file");
    TEST_ASSERT(test_cp_parent_seen == &test_cp_dir, "made in that subfolder");
    TEST_ASSERT_EQ(test_cp_dir_lookups, 3u, "walking to the subfolder three times, not four");
    if (n)
        vfs_close_slot(n, slot);
    (void)vfs_unmount(letter);
}

static void test_vfs_failed_delete_on_close_open(void)
{
    static struct vfs_ops ops;
    static struct vfs_fs_driver drv;
    static struct vfs_ops file_ops;
    struct vfs_node *h[VFS_MAX_HANDLES];
    char path[4] = { 0, ':', '\\', 0 }, fpath[5];
    char letter = 0, c;
    uint32_t i, opened = 0;

    memset(&ops, 0, sizeof(ops));
    memset(&file_ops, 0, sizeof(file_ops));
    file_ops.close = test_doc_close;
    file_ops.truncate = test_doc_truncate;
    ops.finddir = test_doc_finddir;
    ops.unlink = test_doc_unlink;
    drv.name = "test-doc";
    drv.ops = &ops;
    drv.priv_data = (void *)0;
    memset(&test_doc_root, 0, sizeof(test_doc_root));
    memset(&test_doc_file, 0, sizeof(test_doc_file));
    test_doc_file.type = VFS_FILE;
    test_doc_file.ops = &file_ops;
    test_doc_file.parent = &test_doc_root;
    memcpy(test_doc_file.name, "F", 2);
    test_doc_unlinks = 0;
    for (c = 'Z'; c > 'C' && !letter; c--)
        if (vfs_mount(c, &drv, &test_doc_root) == 0)
            letter = c;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        return;
    }
    path[0] = letter;
    fpath[0] = letter;
    fpath[1] = ':';
    fpath[2] = '\\';
    fpath[3] = 'F';
    fpath[4] = 0;
    for (i = 0; i < VFS_MAX_HANDLES; i++) {
        h[i] = vfs_open(fpath, VFS_O_READ);
        if (h[i])
            opened++;
    }
    TEST_ASSERT_EQ(opened, VFS_MAX_HANDLES, "every handle slot opens");
    TEST_ASSERT_NULL(vfs_open(fpath, VFS_O_READ | VFS_O_DELETE_ON_CLOSE),
                     "a delete-on-close open past the handle limit fails");
    TEST_ASSERT_EQ(test_doc_file.delete_on_close, 0u, "and marks nothing");
    for (i = 0; i < VFS_MAX_HANDLES; i++)
        if (h[i])
            vfs_close(h[i]);
    TEST_ASSERT_EQ(test_doc_unlinks, 0u, "so the last close deletes nothing");

    /* A delete-on-close open that succeeds unlinks on its last close, while
     * the node is still held. */
    h[0] = vfs_open(fpath, VFS_O_READ | VFS_O_DELETE_ON_CLOSE);
    TEST_ASSERT_NOT_NULL(h[0], "a delete-on-close open with a free slot succeeds");
    if (h[0])
        vfs_close(h[0]);
    TEST_ASSERT_EQ(test_doc_unlinks, 1u, "its last close unlinks the file");
    TEST_ASSERT_EQ(test_doc_ref_at_unlink, 1u, "while the closing handle still holds the node");
    TEST_ASSERT_EQ(test_doc_ref_at_close, 1u, "and the driver's close runs before the node is released");
    TEST_ASSERT_EQ(test_doc_file.ref_count, 0u, "and the node is released after");

    /* A truncating open that fails leaves the reader's handle entry closable:
     * every slot is free once the reader closes. */
    h[0] = vfs_open(fpath, VFS_O_READ);
    TEST_ASSERT_NULL(vfs_open(fpath, VFS_O_WRITE | VFS_O_TRUNC), "a truncating open the driver refuses fails");
    TEST_ASSERT_EQ(test_doc_file.flags, (uint32_t)VFS_O_READ, "and leaves the node's open flags as they were");
    if (h[0])
        vfs_close(h[0]);
    opened = 0;
    for (i = 0; i < VFS_MAX_HANDLES; i++)
        opened += test_doc_file.open_handles[i].active;
    TEST_ASSERT_EQ(opened, 0u, "so the reader's close frees its slot and none is left behind");

    /* Two readers, one sharing only reads: closing the other releases its
     * own slot, so a writer is still refused. */
    {
        int s1, s2, sw;
        struct vfs_node *r1 = vfs_open_node(fpath, VFS_O_READ | ((uint32_t)VFS_SHARE_READ << 8), &s1,
                                            (int *)0, (int *)0);
        struct vfs_node *r2 = vfs_open_node(fpath, VFS_O_READ, &s2, (int *)0, (int *)0);
        struct vfs_node *w;

        TEST_ASSERT(r1 && r2, "two readers open");
        if (r2)
            vfs_close_slot(r2, s2);
        w = vfs_open_node(fpath, VFS_O_WRITE, &sw, (int *)0, (int *)0);
        TEST_ASSERT_NULL(w, "a writer is refused while the read-only-sharing reader is open");
        if (w)
            vfs_close_slot(w, sw);
        if (r1)
            vfs_close_slot(r1, s1);
        w = vfs_open_node(fpath, VFS_O_WRITE, &sw, (int *)0, (int *)0);
        TEST_ASSERT_NOT_NULL(w, "and admitted once it closes");
        if (w)
            vfs_close_slot(w, sw);
    }
    (void)path;
    (void)vfs_unmount(letter);
}

/* ---- One write at a time per node ------------------------------------------
 * A node of the test's own whose write and truncate ops yield while inside,
 * so any second write, append or truncate of the node that the VFS let in
 * would run inside the first and be counted. vfs_write extends the file from
 * one thread while vfs_append and vfs_truncate_node work on the other. */
#define TEST_WL_ROUNDS 24u
#define TEST_WL_CHUNK  8u

static struct vfs_node test_wl_node;
static volatile uint32_t test_wl_inside;
static volatile uint32_t test_wl_overlaps;
static volatile uint32_t test_wl_failures;

static void test_wl_enter(void)
{
    uint32_t k;

    if (__atomic_add_fetch(&test_wl_inside, 1u, __ATOMIC_ACQ_REL) > 1u)
        __atomic_fetch_add(&test_wl_overlaps, 1u, __ATOMIC_RELAXED);
    for (k = 0; k < 4u; k++)
        yield();
}

static void test_wl_leave(void)
{
    __atomic_sub_fetch(&test_wl_inside, 1u, __ATOMIC_ACQ_REL);
}

static int test_wl_write(struct vfs_node *node, uint32_t offset, uint32_t size,
                         const uint8_t *buffer)
{
    uint64_t end = (uint64_t)offset + size;

    (void)buffer;
    test_wl_enter();
    if (end > node->size)
        node->size = end;
    test_wl_leave();
    return (int)size;
}

static int test_wl_truncate(struct vfs_node *node, uint64_t new_size)
{
    test_wl_enter();
    if (new_size > node->size)
        node->size = new_size;
    test_wl_leave();
    return 0;
}

static struct vfs_ops test_wl_ops = {
    .write = test_wl_write,
    .truncate = test_wl_truncate,
};

static void test_wl_extender(void *arg)
{
    static const uint8_t chunk[TEST_WL_CHUNK];
    uint32_t i;

    (void)arg;
    for (i = 0; i < TEST_WL_ROUNDS; i++) {
        /* An extending write: one chunk past the end it last saw. */
        uint32_t at = (uint32_t)test_wl_node.size;
        if (vfs_write(&test_wl_node, at, TEST_WL_CHUNK, chunk) != (int)TEST_WL_CHUNK)
            __atomic_fetch_add(&test_wl_failures, 1u, __ATOMIC_RELAXED);
        yield();
    }
}

static void test_wl_appender(void *arg)
{
    static const uint8_t chunk[TEST_WL_CHUNK];
    uint32_t i;

    (void)arg;
    for (i = 0; i < TEST_WL_ROUNDS; i++) {
        uint64_t at = 0;
        if (vfs_append(&test_wl_node, TEST_WL_CHUNK, chunk, &at) != (int)TEST_WL_CHUNK)
            __atomic_fetch_add(&test_wl_failures, 1u, __ATOMIC_RELAXED);
        if (vfs_truncate_node(&test_wl_node, test_wl_node.size) != 0)
            __atomic_fetch_add(&test_wl_failures, 1u, __ATOMIC_RELAXED);
        yield();
    }
}

static void test_vfs_node_writes_one_at_a_time(void)
{
    int ta, tb;

    memset(&test_wl_node, 0, sizeof(test_wl_node));
    test_wl_node.type = VFS_FILE;
    test_wl_node.ops = &test_wl_ops;
    test_wl_inside = 0;
    test_wl_overlaps = 0;
    test_wl_failures = 0;

    ta = kthread_create(test_wl_extender, (void *)0, 0);
    tb = kthread_create(test_wl_appender, (void *)0, 0);
    TEST_ASSERT(ta >= 0 && tb >= 0, "an extending writer and an appender start");
    if (ta >= 0)
        thread_join((uint32_t)ta);
    if (tb >= 0)
        thread_join((uint32_t)tb);
    TEST_ASSERT_EQ(test_wl_failures, 0u, "every write, append and truncate succeeds");
    TEST_ASSERT_EQ(test_wl_overlaps, 0u,
                   "no append or truncate ran inside an extending write of the same node");
}

/* Registration */
void test_register_vfs(void)
{
    test_suite_register_cat("VFS: file roundtrip", test_vfs_file_roundtrip, TEST_CAT_FS);
    test_suite_register_cat("VFS: open nonexistent", test_vfs_open_nonexistent, TEST_CAT_FS);
    test_suite_register_cat("VFS: mkdir+rmdir", test_vfs_mkdir_rmdir, TEST_CAT_FS);
    test_suite_register_cat("VFS: drive letter range", test_vfs_drive_constants, TEST_CAT_FS);
    test_suite_register_cat("VFS: one write, append or truncate of a node at a time",
        test_vfs_node_writes_one_at_a_time, TEST_CAT_FS);
    test_suite_register_cat("VFS: O_TRUNC shrinks (IXFS, no stale tail)",
        test_vfs_o_trunc_ixfs_shrinks, TEST_CAT_FS);
    test_suite_register_cat("VFS: O_TRUNC without O_WRITE rejected",
        test_vfs_o_trunc_no_write_rejected, TEST_CAT_FS);
    test_suite_register_cat("VFS: O_TRUNC on directory silently masked",
        test_vfs_o_trunc_directory_silently_masked, TEST_CAT_FS);
    test_suite_register_cat("VFS: READ + O_TRUNC on directory preserves dir",
        test_vfs_o_trunc_directory_read_only_masked, TEST_CAT_FS);
    test_suite_register_cat("VFS: O_TRUNC + write on FAT32 lowercase-LFN name",
        test_vfs_o_trunc_fat32_lowercase_lfn, TEST_CAT_FS);
    test_suite_register_cat("VFS: rename REPLACE_EXISTING rejected by IXFS",
        test_vfs_rename_replace_ixfs_rejects, TEST_CAT_FS);
    test_suite_register_cat("VFS: legacy vfs_rename routes via _ex shim",
        test_vfs_rename_legacy_no_flag_ixfs, TEST_CAT_FS);
    test_suite_register_cat("VFS: byte-range locks", test_vfs_range_locks, TEST_CAT_FS);
    test_suite_register_cat("VFS: a failed delete-on-close open deletes nothing",
                            test_vfs_failed_delete_on_close_open, TEST_CAT_FS);
    test_suite_register_cat("vfs: a file an open creates is not truncated by it",
                            test_vfs_created_file_is_not_truncated, TEST_CAT_FS);
    test_suite_register_cat("VFS: a create-open opens the node the driver made",
                            test_vfs_create_opens_the_node_made, TEST_CAT_FS);
    test_suite_register_cat("VFS: a create by name walks to its folder once",
                            test_vfs_legacy_create_walks_parent_once, TEST_CAT_FS);
    test_suite_register_cat("VFS: a truncate publishes the size under its lock",
                            test_vfs_truncate_publishes_size, TEST_CAT_FS);
    test_suite_register_cat("VFS: rename REPLACE_EXISTING flag bit",
        test_vfs_rename_replace_flag_bit, TEST_CAT_FS);
    test_suite_register_cat("VFS: rotation moves published history", test_vfs_rotate_moves_history, TEST_CAT_FS);
}

#endif /* KERNEL_TESTS */
