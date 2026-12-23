/* ============================================================================
 * test_ixfs_writes.c -- What a change does that the host tool must refuse
 *
 * Usage: test_ixfs_writes <version 2 image> <case>
 * Exits 0 when the change is refused and nothing in memory has moved. The caller
 * (scripts/tests/test_ixfs_host_tools.py) compares the image.
 * ============================================================================ */

#include "ixfs-core.h"
#include "ixfs-disk.h"
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "line %d: %s\n", __LINE__, #cond); return 1; } } while (0)

/* Take every free block. */
static void fill(ixfs_vol_t *vol)
{
    while (ixfs_alloc_block(vol) != 0)
        ;
}

static int run(ixfs_vol_t *vol, const char *what)
{
    struct ixfs_inode root, was, file;
    uint32_t inodes, ino;
    uint64_t blocks;
    char name[16];

    CHECK(ixfs_read_inode(vol, vol->sb.s_root_inode, &root) == 0);
    ino = ixfs_lookup(vol, &root, "before.txt");
    CHECK(ino != 0 && ino != IXFS_LOOKUP_ERROR && ixfs_read_inode(vol, ino, &file) == 0);

    if (strcmp(what, "no-bitmap") == 0) {
        /* The bitmap cannot be read: it is past the end of the volume. */
        const uint32_t start = vol->sb.s_bitmap_start;

        vol->sb.s_bitmap_start = (uint32_t)vol->sb.s_total_blocks;
        CHECK(ixfs_load_bitmap(vol) != 0);
        vol->sb.s_bitmap_start = start;
        inodes = vol->sb.s_free_inodes;
        CHECK(ixfs_delete(vol, vol->sb.s_root_inode, &root, "before.txt") == -1);
        CHECK(ixfs_create(vol, vol->sb.s_root_inode, &root, "new.txt", IXFS_S_FILE) == 0);
        CHECK(ixfs_rename(vol, vol->sb.s_root_inode, &root, "before.txt", "new.txt") == -1);
        CHECK(ixfs_write_data(vol, ino, &file, 0, "new", 3) == -1);
        CHECK(ixfs_write_inode(vol, ino, &root) == -1);
        CHECK(vol->sb.s_free_inodes == inodes && !vol->dirty);
        return 0;
    }

    CHECK(ixfs_load_bitmap(vol) == 0);
    if (strcmp(what, "no-such-inode") == 0) {
        CHECK(ixfs_write_inode(vol, vol->sb.s_total_inodes, &root) == -1);
        return 0;
    }
    if (strcmp(what, "full-parent") == 0) {
        /* Entries up to the end of the folder's block: the next one needs another block. */
        while (root.i_size % IXFS_BLOCK_SIZE != 0) {
            snprintf(name, sizeof(name), "f%u", (unsigned)(root.i_size / sizeof(struct ixfs_dir_entry)));
            CHECK(ixfs_create(vol, vol->sb.s_root_inode, &root, name, IXFS_S_FILE) != 0);
        }
    }
    fill(vol);
    was = root;
    inodes = vol->sb.s_free_inodes;
    if (strcmp(what, "full-parent") == 0) {
        /* One block free: enough for the new folder itself, not for its name. */
        ixfs_free_block(vol, (uint32_t)vol->sb.s_total_blocks - 1u);
    }
    blocks = vol->sb.s_free_blocks;
    CHECK(ixfs_create(vol, vol->sb.s_root_inode, &root, "new", IXFS_S_DIR) == 0);
    CHECK(vol->sb.s_free_inodes == inodes && vol->sb.s_free_blocks == blocks);
    CHECK(memcmp(&root, &was, sizeof(root)) == 0 && !vol->failed);
    CHECK(ixfs_lookup(vol, &root, "new") == 0);
    for (ino = 2; ino < vol->sb.s_total_inodes; ino++) {
        CHECK(ixfs_read_inode(vol, ino, &file) == 0);
        inodes -= file.i_mode == 0 && file.i_links == 0;
    }
    CHECK(inodes == 0);                 /* as many free on the disk as the count says */
    return 0;
}

int main(int argc, char **argv)
{
    ixfs_disk_ctx_t *disk;
    ixfs_vol_t *vol;
    int rc;

    if (argc != 3 || !(disk = disk_open(argv[1], 0)))
        return 2;
    vol = ixfs_open(disk);
    if (!vol)
        return 2;
    rc = run(vol, argv[2]);
    if (strcmp(argv[2], "no-bitmap") != 0 && strcmp(argv[2], "no-such-inode") != 0)
        vol->dirty = 0;                 /* the filled bitmap is this test's, not a change */
    ixfs_close(vol);
    disk_close(disk);
    return rc;
}
