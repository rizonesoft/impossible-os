/* ============================================================================
 * ixfs-disk.c -- Reads a raw disk or image, with GPT parsing
 *
 * The image is opened for reading: nothing here can change it.
 * ============================================================================ */

#define _GNU_SOURCE             /* O_DIRECT */
#include "ixfs-disk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#define SECTOR_SIZE 512
#define DIRECT_ALIGN 4096        /* what every device takes as the place, length and memory of a direct read */
#define DIRECT_MAX (2 * DIRECT_ALIGN)   /* a block that starts inside a page */

/* --- GPT structures --- */

#define GPT_HEADER_LBA     1
#define GPT_ENTRY_LBA      2
#define GPT_ENTRY_SIZE     128
#define GPT_SIGNATURE      0x5452415020494645ULL  /* "EFI PART" */

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
    return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

/* Parse GPT and find partition by 1-based index.
 * Returns 0 on success, fills start_lba and sector_count. */
static int gpt_find_partition(FILE *fp, int partition_index,
                              uint64_t *start_lba, uint64_t *sector_count)
{
    uint8_t hdr[SECTOR_SIZE];
    uint8_t entry[GPT_ENTRY_SIZE];
    uint32_t num_entries, entry_size;
    uint64_t entry_lba;
    int found = 0;
    int idx = 0;

    /* Read GPT header at LBA 1 */
    if (fseeko(fp, (off_t)(GPT_HEADER_LBA * SECTOR_SIZE), SEEK_SET) != 0)
        return -1;
    if (fread(hdr, SECTOR_SIZE, 1, fp) != 1)
        return -1;

    /* Verify GPT signature */
    if (read_le64(hdr) != GPT_SIGNATURE) {
        fprintf(stderr, "disk: no GPT signature found\n");
        return -1;
    }

    entry_lba  = read_le64(hdr + 72);
    num_entries = read_le32(hdr + 80);
    entry_size  = read_le32(hdr + 84);

    if (entry_size < GPT_ENTRY_SIZE)
        entry_size = GPT_ENTRY_SIZE;

    /* Seek to partition entry array */
    if (fseeko(fp, (off_t)(entry_lba * SECTOR_SIZE), SEEK_SET) != 0)
        return -1;

    for (uint32_t i = 0; i < num_entries; i++) {
        /* Read entry (may be larger than 128 bytes, but we only need first 128) */
        if (fread(entry, GPT_ENTRY_SIZE, 1, fp) != 1)
            break;

        /* Skip padding if entry_size > 128 */
        if (entry_size > GPT_ENTRY_SIZE) {
            if (fseeko(fp, (off_t)(entry_size - GPT_ENTRY_SIZE), SEEK_CUR) != 0)
                break;
        }

        /* Check if entry is used (type GUID not all zeros) */
        int all_zero = 1;
        for (int j = 0; j < 16; j++) {
            if (entry[j] != 0) { all_zero = 0; break; }
        }
        if (all_zero)
            continue;

        idx++;  /* 1-based partition counter */

        if (idx == partition_index) {
            uint64_t first = read_le64(entry + 32);
            uint64_t last  = read_le64(entry + 40);
            *start_lba = first;
            *sector_count = last - first + 1;
            found = 1;
            break;
        }
    }

    if (!found) {
        fprintf(stderr, "disk: partition %d not found (found %d partitions)\n",
                partition_index, idx);
        return -1;
    }

    return 0;
}

/* --- Public API --- */

/* The image already open, once more for direct reads: opened by its path, it could be another image by now.
 * -1 in direct_fd when its file system has none (EINVAL). Any other failure leaves the image closed. */
static ixfs_disk_ctx_t *with_direct(ixfs_disk_ctx_t *disk)
{
    char path[32];

    snprintf(path, sizeof(path), "/proc/self/fd/%d", fileno(disk->fp));
    disk->direct_fd = open(path, O_RDONLY | O_DIRECT | O_CLOEXEC);
    if (disk->direct_fd >= 0 || errno == EINVAL)
        return disk;
    perror("disk: cannot open the image for direct reads");
    disk_close(disk);
    return NULL;
}

ixfs_disk_ctx_t *disk_open(const char *path, int partition_index)
{
    FILE *fp;
    uint64_t start_lba, sector_count;
    ixfs_disk_ctx_t *disk;

    fp = fopen(path, "rb");
    if (!fp)
        return NULL;

    if (partition_index == 0) {
        /* Partition index 0: treat entire file as raw IXFS volume (no GPT) */
        fseeko(fp, 0, SEEK_END);
        uint64_t file_size = (uint64_t)ftello(fp);
        fseeko(fp, 0, SEEK_SET);

        disk = calloc(1, sizeof(ixfs_disk_ctx_t));
        if (!disk) { fclose(fp); return NULL; }

        disk->fp = fp;
        disk->part_offset = 0;
        disk->part_size = file_size;
        return with_direct(disk);
    }

    if (gpt_find_partition(fp, partition_index, &start_lba, &sector_count) != 0) {
        fclose(fp);
        return NULL;
    }

    disk = calloc(1, sizeof(ixfs_disk_ctx_t));
    if (!disk) {
        fclose(fp);
        return NULL;
    }

    disk->fp = fp;
    disk->part_offset = start_lba * SECTOR_SIZE;
    disk->part_size = sector_count * SECTOR_SIZE;
    return with_direct(disk);
}

/* pread, not stdio: a buffer of ours would answer a second read of the same bytes. */
int disk_read(ixfs_disk_ctx_t *disk, uint64_t offset, uint64_t len, void *buf)
{
    uint8_t *to = buf;

    offset += disk->part_offset;
    while (len > 0) {
        const ssize_t got = pread(fileno(disk->fp), to, (size_t)len, (off_t)offset);

        if (got <= 0)
            return -1;
        to += got;
        offset += (uint64_t)got;
        len -= (uint64_t)got;
    }
    return 0;
}

int disk_read_device(ixfs_disk_ctx_t *disk, uint64_t offset, uint64_t len, void *buf)
{
    /* The bytes asked for and no more, so a bad sector beside them is not read; the pages around them only where
     * the device takes nothing smaller. */
    static const uint64_t units[] = { SECTOR_SIZE, DIRECT_ALIGN };
    _Alignas(DIRECT_ALIGN) uint8_t pages[DIRECT_MAX];
    const uint64_t at = disk->part_offset + offset;

    for (size_t i = 0; disk->direct_fd >= 0 && i < sizeof(units) / sizeof(units[0]); i++) {
        const uint64_t from = at / units[i] * units[i];
        const uint64_t span = (at + len - from + units[i] - 1) / units[i] * units[i];
        ssize_t got;

        if (span > sizeof(pages))
            break;
        got = pread(disk->direct_fd, pages, (size_t)span, (off_t)from);
        if (got > 0 && (uint64_t)got >= at + len - from) {
            memcpy(buf, pages + (at - from), (size_t)len);
            return 0;
        }
        if (got >= 0 || errno != EINVAL)        /* EINVAL: not in this unit; anything else is the device's */
            return -1;
    }
    return disk_read(disk, offset, len, buf);
}

void disk_close(ixfs_disk_ctx_t *disk)
{
    if (!disk)
        return;
    if (disk->direct_fd >= 0)
        close(disk->direct_fd);
    if (disk->fp)
        fclose(disk->fp);
    free(disk);
}
