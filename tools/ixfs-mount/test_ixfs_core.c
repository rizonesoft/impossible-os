/* ============================================================================
 * test_ixfs_core.c -- Smoke test for the shared IXFS parser + disk I/O layer
 *
 * Usage: test_ixfs_core <disk-image> <partition-index>
 * Example: test_ixfs_core build/system-disk.img 2
 * ============================================================================ */

#include "ixfs-core.h"
#include "ixfs-disk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Callback: print each directory entry */
static int print_entry(const struct ixfs_dir_entry *de,
                       const struct ixfs_inode *inode, void *ctx)
{
    (void)ctx;
    const char *type = (inode->i_mode & IXFS_S_DIR) ? "DIR " : "FILE";
    printf("  %s  %6llu  %s\n", type,
           (unsigned long long)inode->i_size, de->d_name);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <disk-image> <partition-index> [path of a file, read in one request]\n", argv[0]);
        return 1;
    }

    const char *image_path = argv[1];
    int part_idx = atoi(argv[2]);

    /* Open disk image via GPT parser */
    ixfs_disk_ctx_t *disk = disk_open(image_path, part_idx);
    if (!disk)
        return 1;

    printf("Disk: partition %d at offset %llu (%llu bytes)\n",
           part_idx,
           (unsigned long long)disk->part_offset,
           (unsigned long long)disk->part_size);

    /* Open IXFS volume */
    ixfs_vol_t *vol = ixfs_open(disk);
    if (!vol) {
        disk_close(disk);
        return 1;
    }

    printf("IXFS: \"%s\" v%u, %llu blocks (%llu free)\n",
           vol->sb.s_volume_name,
           vol->sb.s_version,
           (unsigned long long)vol->sb.s_total_blocks,
           (unsigned long long)vol->sb.s_free_blocks);

    /* Read root directory */
    struct ixfs_inode root;
    if (ixfs_read_inode(vol, vol->sb.s_root_inode, &root) != 0) {
        fprintf(stderr, "Failed to read root inode\n");
        ixfs_close(vol);
        disk_close(disk);
        return 1;
    }

    printf("Last commit: %u\n", vol->sb.s_journal_seq);
    printf("\nROOT directory (inode %u):\n", vol->sb.s_root_inode);
    int bad = ixfs_readdir(vol, &root, print_entry, NULL) != 0;

    /* Lookup test */
    printf("\nLookup test: ");
    uint32_t ino = ixfs_lookup(vol, &root, "Impossible");
    if (ino == IXFS_LOOKUP_ERROR) {
        bad = 1;
    } else if (ino != 0) {
        struct ixfs_inode dir_inode;
        if (ixfs_read_inode(vol, ino, &dir_inode) == 0 &&
            (dir_inode.i_mode & IXFS_S_DIR)) {
            printf("Impossible/ found (inode %u)\n", ino);

            printf("\nImpossible/ contents:\n");
            bad |= ixfs_readdir(vol, &dir_inode, print_entry, NULL) != 0;
        }
    } else {
        printf("Impossible/ not found in root\n");
    }

    if (argc > 3) {
        struct ixfs_inode file;
        const uint32_t at = ixfs_resolve(vol, argv[3]);
        uint8_t *data = NULL;
        int64_t got = -1;

        if (at != 0 && at != IXFS_LOOKUP_ERROR && ixfs_read_inode(vol, at, &file) == 0 &&
            (data = malloc((size_t)file.i_size + 1u)) != NULL)
            got = ixfs_read_data(vol, &file, 0, data, file.i_size);
        printf("%s: read %lld\n", strrchr(argv[3], '/') ? strrchr(argv[3], '/') + 1 : argv[3], (long long)got);
        bad |= got < 0;
        free(data);
    }

    ixfs_close(vol);
    disk_close(disk);
    if (bad) {
        fprintf(stderr, "Part of the volume could not be read\n");
        return 1;
    }
    printf("\nAll tests passed.\n");
    return 0;
}
