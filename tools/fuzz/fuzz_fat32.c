/* libFuzzer harness: FAT32 boot sector, FSInfo and directory entries.
 *
 * Input layout: 512 bytes of boot sector, 512 bytes of FSInfo, then directory
 * entries, 32 bytes each, walked the way fat32_read_dir walks a cluster. All
 * of it is on-disk bytes a removable drive supplies. The code under test is
 * the driver's own decoding (src/kernel/fs/fat32/fat32_parse.c). Contract: no
 * input makes it read outside the buffer, an accepted BPB has the geometry
 * the cluster math relies on, and every name it produces is terminated, is valid
 * UTF-8, compares equal to itself and, where it came from a long name, is written back
 * as the characters it was read from.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "fat32_internal.h"
#include "kernel/nt/nls_cp.h"
#include "registry.h"

/* nls_cp.c reads the machine's code pages from the registry, which a host has none of. */
long RegOpenKeyEx(HKEY key, const char *sub, uint32_t options, uint32_t access, HKEY *out)
{
    (void)key; (void)sub; (void)options; (void)access; (void)out;
    return -1;
}

long RegCreateKeyEx(HKEY key, const char *sub, uint32_t reserved, const char *cls, uint32_t options,
                    uint32_t access, void *security, HKEY *out, uint32_t *disposition)
{
    (void)key; (void)sub; (void)reserved; (void)cls; (void)options;
    (void)access; (void)security; (void)out; (void)disposition;
    return -1;
}

long RegCloseKey(HKEY key) { (void)key; return -1; }
long RegGetDword(HKEY key, const char *name, uint32_t *value) { (void)key; (void)name; (void)value; return -1; }
long RegSetDword(HKEY key, const char *name, uint32_t value) { (void)key; (void)name; (void)value; return -1; }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    struct fat32_bpb bpb;
    char label[12];
    fat32_lfn_run_t run;
    uint32_t free_count, next_free;

    if (size < 512)
        return 0;
    fat32_validate_set_quiet(1);
    memset(&bpb, 0, sizeof(bpb));

    if (fat32_parse_boot_sector(data, (uint64_t)data[0] << 12, &bpb, label) == 0) {
        if (bpb.sectors_per_cluster == 0 ||
            bpb.first_data_sector >= bpb.total_sectors ||
            bpb.root_cluster < 2 || strlen(label) > 11)
            abort();
        if (size >= 1024 &&
            fat32_parse_fsinfo(data + 512, &bpb, &free_count, &next_free) &&
            next_free < 2)
            abort();
    }

    fat32_lfn_run_reset(&run);
    for (size_t off = 1024; off + 32 <= size; off += 32) {
        const struct fat32_dir_entry *de = (const struct fat32_dir_entry *)(data + off);
        char name[FAT32_MAX_NAME];

        if (de->name[0] == 0x00)
            break;
        if (de->name[0] == 0xE5) { run.slots.active = 0; continue; }
        if (de->attr == FAT32_ATTR_LFN) {
            fat32_lfn_run_feed(&run, (const struct fat32_lfn_entry *)de);
            continue;
        }
        if (de->attr & FAT32_ATTR_VOLUME_ID) { run.slots.active = 0; continue; }
        int is_long = fat32_dirent_name(&run, de, name);
        if (memchr(name, '\0', sizeof(name)) == NULL)
            abort();
        for (uint32_t i = 0, len = (uint32_t)strlen(name); i < len; ) {
            uint32_t scalar;
            int used = nls_cp_utf8_next((const uint8_t *)name, len, i, &scalar);

            if (used == 0)
                abort();
            i += (uint32_t)used;
        }
        if (!fat32_strcasecmp(name, name))
            abort();
        if (is_long) {
            uint16_t units[FAT32_LFN_MAX_UNITS];
            int n = fat32_name_to_units(name, units);

            if (n <= 0 || memcmp(units, run.units, (size_t)n * 2u) != 0)
                abort();
        }
    }
    return 0;
}
