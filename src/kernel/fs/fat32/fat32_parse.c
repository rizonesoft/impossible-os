/* ============================================================================
 * fat32_parse.c -- FAT32 on-disk structure decoding
 *
 * Every decision the driver makes from bytes on the disk before it trusts
 * them: the boot sector and BPB, the FSInfo sector, 8.3 names and long-name
 * runs. It holds no volume state and does no I/O, so tools/fuzz builds it for
 * the host and drives it under AddressSanitizer with nothing but klog and the
 * kernel's own Unicode conversion and fold (nls_cp.c, nt_rtlstr.c).
 * ============================================================================ */

#include "fat32_internal.h"
#include "kernel/le_bytes.h"
#include "kernel/nt/nls_cp.h"
#include "kernel/nt/nt_rtlstr.h"

/* ---- Names ---- */

void fat32_strcpy(char *dst, const char *src, uint32_t max)
{
    uint32_t i;
    for (i = 0; i < max - 1 && src[i]; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

/* 1 when two names are the same without regard to case, 0 when they differ. A name
 * that is not UTF-8 equals nothing. */
int fat32_strcasecmp(const char *a, const char *b)
{
    for (;;) {
        uint32_t ca = 0, cb = 0;
        int ra = nls_utf8_fold_next(&a, &ca);
        int rb = nls_utf8_fold_next(&b, &cb);

        if (ra < 0 || rb < 0 || ra != rb || ca != cb)
            return 0;
        if (ra == 0)
            return 1;
    }
}

/* The UTF-16 units `name` takes on the disk, in `units` (NULL only counts them).
 * Returns their number, or -1 for a name that is empty, is not valid UTF-8 or is longer
 * than a long name holds. */
int fat32_name_to_units(const char *name, uint16_t *units)
{
    uint32_t len = 0;
    int n;

    while (name[len] && len < FAT32_MAX_NAME)
        len++;
    if (len == 0 || len >= FAT32_MAX_NAME)
        return -1;
    n = nls_cp_utf8_to_utf16((const uint8_t *)name, len, units,
                             FAT32_LFN_MAX_UNITS, NLS_CP_STRICT);
    return (n > 0 && n <= FAT32_LFN_MAX_UNITS) ? n : -1;
}

/* Whether a file can go by `name`: valid UTF-8 that fits a long name and a directory
 * listing, with no character Windows and Linux refuse in one, nor U+FFFF, which fills the
 * unused part of a long-name slot. A trailing dot or space is refused because both drop
 * it: "FOO." would be "FOO". A name to be written and one read from the disk are held to
 * this one rule, so every long name a listing shows can be typed back. */
int fat32_name_storable(const char *name)
{
    static const char refused[] = "\"*/:<>?\\|";
    uint32_t n;
    int k;

    if (fat32_name_to_units(name, (uint16_t *)0) < 0)
        return 0;
    for (n = 0; name[n]; n++) {
        if ((uint8_t)name[n] < 0x20)
            return 0;
        if ((uint8_t)name[n] == 0xEF && (uint8_t)name[n + 1u] == 0xBF && (uint8_t)name[n + 2u] == 0xBF)
            return 0;
        for (k = 0; refused[k]; k++)
            if (name[n] == refused[k])
                return 0;
    }
    return name[n - 1u] != '.' && name[n - 1u] != ' ';
}

uint8_t fat32_lfn_checksum(const uint8_t sfn[11])
{
    uint8_t sum = 0;
    int i;
    for (i = 0; i < 11; i++)
        sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + sfn[i]);
    return sum;
}

/* The n OEM bytes of one 8.3 field (a name part, the extension or the label)
 * as UTF-8 at out[j], in code page cp. An ASCII byte is itself, in lower case
 * for a listing name; one no path can carry shows as '_'. Each run of bytes
 * past ASCII is decoded whole, so a multi-byte OEM code page (UTF-8 among
 * them) keeps its characters, and a byte it cannot read is U+FFFD. A field is
 * at most 11 bytes, each at most one UTF-16 unit and three UTF-8 bytes, so the
 * result fits FAT32_SFN_STR. Returns the new j. */
static int sfn_field_to_str(const uint8_t *raw, int n, uint32_t cp, char *out, int j, int lower)
{
    int i = 0;

    while (i < n) {
        uint8_t b = raw[i];

        if (b < 0x80) {
            if (lower && b >= 'A' && b <= 'Z')
                b = (uint8_t)(b + 32);
            out[j++] = (b < 0x20 || b == '/' || b == '\\') ? '_' : (char)b;
            i++;
        } else {
            uint16_t units[11];
            int run = i, u, w;

            while (run < n && raw[run] >= 0x80)
                run++;
            u = nls_cp_to_utf16(cp, raw + i, (uint32_t)(run - i), units, 11u, NLS_CP_REPLACE);
            if (u < 0) {
                units[0] = NLS_CP_REPL_U16;
                u = 1;
            }
            w = nls_cp_utf16_to_utf8(units, (uint32_t)u, (uint8_t *)out + j,
                                     (uint32_t)(FAT32_SFN_STR - 1 - j), NLS_CP_REPLACE);
            if (w > 0)
                j += w;
            i = run;
        }
    }
    return j;
}

void fat32_short_name_to_str_cp(const uint8_t *raw, uint32_t cp, int lower, char *out)
{
    uint8_t base_raw[8];
    int base = 8, ext = 3, i, j = 0;

    while (base > 0 && raw[base - 1] == ' ')
        base--;
    while (ext > 0 && raw[8 + ext - 1] == ' ')
        ext--;
    for (i = 0; i < base; i++)
        base_raw[i] = (i == 0 && raw[0] == 0x05) ? 0xE5 : raw[i];
    j = sfn_field_to_str(base_raw, base, cp, out, j, lower);
    if (base == 0)
        out[j++] = '_';
    if (ext > 0) {
        out[j++] = '.';
        j = sfn_field_to_str(raw + 8, ext, cp, out, j, lower);
    }
    out[j] = '\0';
}

/* The 8.3 name in FAT32_SFN_STR bytes: in lower case as a listing shows a file with
 * no long name, or as stored, in the system's OEM code page. A first byte of 0x05
 * stands for 0xE5, which on the disk marks a deleted entry. A name part of nothing
 * but spaces, which no writer makes, shows as '_': never empty, "." or "..". */
void fat32_short_name_to_str(const uint8_t *raw, char *out)
{
    fat32_short_name_to_str_cp(raw, NLS_CP_OEMCP, 1, out);
}

void fat32_short_name_stored(const uint8_t *raw, char *out)
{
    fat32_short_name_to_str_cp(raw, NLS_CP_OEMCP, 0, out);
}

void fat32_label_to_str_cp(const char *label, uint32_t cp, char *out)
{
    int n = 0, j;

    while (n < 11 && label[n])
        n++;
    j = sfn_field_to_str((const uint8_t *)label, n, cp, out, 0, 0);
    out[j] = '\0';
}

/* The volume label's OEM bytes (up to 11, NUL-ended) as UTF-8 in FAT32_SFN_STR
 * bytes, case kept, in the system's OEM code page. */
void fat32_label_to_str(const char *label, char *out)
{
    fat32_label_to_str_cp(label, NLS_CP_OEMCP, out);
}

int fat32_label_from_field(const uint8_t *raw, char *label)
{
    int i, ended = 0;

    label[0] = '\0';
    for (i = 0; i < 11; i++) {
        if (raw[i] == 0)
            ended = 1;
        else if (ended ? raw[i] != ' ' : raw[i] < 0x20)
            return 0;
    }
    for (i = 0; i < 11; i++)
        label[i] = raw[i] ? (char)raw[i] : ' ';
    label[11] = '\0';
    for (i = 10; i >= 0 && label[i] == ' '; i--)
        label[i] = '\0';
    return 1;
}

/* ---- BPB strict validation (Microsoft FAT spec S3) ---- */

/* Suppresses LOG_ERROR diagnostics inside fat32_validate_bpb when set.
 * Negative-test code in test_ixfs.c constructs deliberately-malformed
 * BPBs and verifies the validator rejects them; the validator's klog
 * was rendering as [FAIL] in the boot log even though the test was
 * passing. Test code wraps validate calls with set(1) / set(0). */
static int s_validate_quiet = 0;

void fat32_validate_set_quiet(int q) { s_validate_quiet = q ? 1 : 0; }

#define FAT32_BPB_FAIL(fmt, ...) do { \
    if (!s_validate_quiet) \
        klog(LOG_ERROR, "fat32", fmt, ##__VA_ARGS__); \
} while (0)

/* The highest cluster the volume can use: the last data cluster, capped below
 * the values FAT32 reserves. Every walk, count, allocation and repair is bound
 * by it, so none of them disagrees on how many clusters there are. The BPB's
 * first_data_sector must not exceed its total_sectors (fat32_bpb_check). */
uint32_t fat32_bpb_last_cluster(const struct fat32_bpb *bpb)
{
    uint32_t last = (bpb->total_sectors - bpb->first_data_sector) / bpb->sectors_per_cluster + 1u;

    return last > FAT32_MAX_DATA_CLUSTER ? FAT32_MAX_DATA_CLUSTER : last;
}

int fat32_bpb_check(const struct fat32_bpb *bpb, const uint8_t *boot)
{
    uint8_t jmp  = boot[0];
    uint16_t bps = bpb->bytes_per_sector;
    uint8_t spc  = bpb->sectors_per_cluster;
    uint8_t nf   = bpb->num_fats;
    uint16_t rec = le16_at(boot + 17);  /* RootEntCnt */
    uint32_t rc  = bpb->root_cluster;
    uint32_t ts  = bpb->total_sectors;

    /* jmpBoot[0] must be 0xEB (short jump) or 0xE9 (near jump) */
    if (jmp != 0xEB && jmp != 0xE9) {
        FAT32_BPB_FAIL("BPB validation failed: bad jmpBoot 0x%02X",
             (uint64_t)jmp);
        return -1;
    }

    /* BytsPerSec: the FAT spec allows 512, 1024, 2048 and 4096, but this driver
     * addresses the volume in 512-byte sectors throughout (cluster math, the
     * FAT entry count per sector, FSInfo), so any other size would be misread.
     * Refuse it until those paths take the volume's own sector size. */
    if (bps != 512) {
        FAT32_BPB_FAIL("BPB validation failed: BytsPerSec %u (only 512 is supported)",
             (uint64_t)bps);
        return -1;
    }

    /* SecPerClus must be a power of two, 1-128 */
    if (spc == 0 || (spc & (spc - 1)) != 0 || spc > 128) {
        FAT32_BPB_FAIL("BPB validation failed: bad SecPerClus %u",
             (uint64_t)spc);
        return -1;
    }

    /* NumFATs must be 1 or 2 */
    if (nf != 1 && nf != 2) {
        FAT32_BPB_FAIL("BPB validation failed: bad NumFATs %u",
             (uint64_t)nf);
        return -1;
    }

    /* RootEntCnt must be 0 for FAT32 */
    if (rec != 0) {
        FAT32_BPB_FAIL("BPB validation failed: RootEntCnt %u (must be 0)",
             (uint64_t)rec);
        return -1;
    }

    /* RootClus must be >= 2 */
    if (rc < 2) {
        FAT32_BPB_FAIL("BPB validation failed: RootClus %u (must be >= 2)",
             (uint64_t)rc);
        return -1;
    }

    /* TotSec32 must be > 0 */
    if (ts == 0) {
        FAT32_BPB_FAIL("BPB validation failed: TotSec32 is 0");
        return -1;
    }

    /* Geometry trust-boundary checks: reserved_sectors, fat_size_sectors,
     * and num_fats are attacker-controlled raw-disk fields that the
     * fat32_init code uses to compute first_data_sector (= reserved +
     * num_fats * fat_size). Without these guards, a forged BPB can wrap
     * u32 arithmetic so first_data_sector underflows total_sectors,
     * driving cluster scans, free-count math, and fsck across bogus FAT
     * ranges. Validate the inputs AND the computed result. */
    uint32_t resv = bpb->reserved_sectors;
    uint32_t fsz  = bpb->fat_size_sectors;

    if (resv == 0) {
        FAT32_BPB_FAIL("BPB validation failed: reserved_sectors is 0");
        return -1;
    }
    if (fsz == 0) {
        FAT32_BPB_FAIL("BPB validation failed: fat_size_sectors is 0");
        return -1;
    }

    /* Compute first_data_sector in u64 to detect u32 wrap. */
    uint64_t fds = (uint64_t)resv + ((uint64_t)nf * (uint64_t)fsz);
    if (fds > (uint64_t)0xFFFFFFFFu) {
        FAT32_BPB_FAIL(
             "BPB validation failed: first_data_sector wraps u32 (resv=%u num_fats=%u fat_sz=%u)",
             (uint64_t)resv, (uint64_t)nf, (uint64_t)fsz);
        return -1;
    }
    if ((uint32_t)fds >= ts) {
        FAT32_BPB_FAIL(
             "BPB validation failed: first_data_sector %u >= total_sectors %u",
             (uint64_t)(uint32_t)fds, (uint64_t)ts);
        return -1;
    }

    /* root_cluster must be addressable: (total - first_data) / spc + 1
     * gives the maximum cluster index. FAT32 spec caps the FAT entry
     * value at 0x0FFFFFEF; root_cluster above that is a forged BPB. */
    uint32_t data_sectors = ts - (uint32_t)fds;
    uint32_t max_cluster  = (data_sectors / spc) + 1u;   /* as fat32_bpb_last_cluster, from checked values */
    if (max_cluster > FAT32_MAX_DATA_CLUSTER)
        max_cluster = FAT32_MAX_DATA_CLUSTER;
    if (rc > max_cluster) {
        FAT32_BPB_FAIL(
             "BPB validation failed: RootClus %u > max_cluster %u",
             (uint64_t)rc, (uint64_t)max_cluster);
        return -1;
    }

    /* Every data cluster needs a FAT entry. With a short FAT, a cluster's
     * "entry" falls past the table into whatever follows it, and the walks and
     * the allocator would read unrelated bytes as chain links. */
    if ((uint64_t)fsz * FAT32_ENTRIES_PER_SECTOR <
        (uint64_t)(data_sectors / spc) + 2u) {
        FAT32_BPB_FAIL(
             "BPB validation failed: FAT of %u sectors cannot map %u clusters",
             (uint64_t)fsz, (uint64_t)(data_sectors / spc));
        return -1;
    }

    return 0;
}

/* ---- Directory entries ---- */

/* What one 32-byte entry of a directory is. Every walk of a directory asks here, so a
 * listing, a lookup, a repair and a delete never disagree about which entries are files. */
int fat32_dirent_kind(const struct fat32_dir_entry *de)
{
    if (de->name[0] == 0x00)
        return FAT32_DE_END;
    if (de->name[0] == 0xE5)
        return FAT32_DE_FREE;
    if (de->attr == FAT32_ATTR_LFN)
        return FAT32_DE_SLOT;
    if (de->attr & FAT32_ATTR_VOLUME_ID)
        return FAT32_DE_LABEL;
    if (__builtin_memcmp(de->name, ".          ", 11) == 0 ||
        __builtin_memcmp(de->name, "..         ", 11) == 0)
        return FAT32_DE_DOT;
    return FAT32_DE_FILE;
}

/* ---- Long-name runs ---- */

/* The kind of the next entry of a walk that follows long names: whatever is neither a
 * slot nor a file breaks the run before it. */
int fat32_dirent_step(struct fat32_lfn_slots *s, const struct fat32_dir_entry *de)
{
    int kind = fat32_dirent_kind(de);

    if (kind != FAT32_DE_SLOT && kind != FAT32_DE_FILE)
        s->active = 0;
    return kind;
}

/* One slot met while a directory is walked in order. A run starts at a slot carrying
 * LFN_LAST_ENTRY and must then count down 1 at a time under one checksum; any break
 * drops it, so a run left behind by a deletion or an interrupted rename never names
 * the next file. Returns the slot's place in the name (0 for the first 13
 * characters), or -1 when it is no part of a run. */
int fat32_lfn_slots_feed(struct fat32_lfn_slots *s, const struct fat32_lfn_entry *lfn)
{
    int seq = lfn->seq & ~LFN_LAST_ENTRY;   /* the reserved bits stay: set, no slot of a name */

    if (lfn->seq & LFN_LAST_ENTRY) {
        s->active = 1;
        s->checksum = lfn->checksum;
        s->next_seq = seq;
    }
    if (!s->active)
        return -1;
    if (seq != s->next_seq || lfn->checksum != s->checksum ||
        seq < 1 || seq > FAT32_LFN_MAX_ENTRIES) {
        s->active = 0;
        return -1;
    }
    s->next_seq = seq - 1;
    return seq - 1;
}

/* The short entry that ends a run. 1 when the slots before it are its own: they
 * counted down to the first and carry the checksum this short name produces (the rule
 * Windows and Linux apply). Whether they spell a name is another question
 * (fat32_lfn_run_name). The run is consumed either way. */
int fat32_lfn_slots_bind(struct fat32_lfn_slots *s, const uint8_t sfn[11])
{
    int bound = s->active && s->next_seq == 0 && fat32_lfn_checksum(sfn) == s->checksum;

    s->active = 0;
    return bound;
}

void fat32_lfn_run_reset(fat32_lfn_run_t *r)
{
    int k;

    for (k = 0; k < FAT32_LFN_RUN_UNITS; k++)
        r->units[k] = 0;
    r->slots.active = 0;
    r->slots.checksum = 0;
    r->slots.next_seq = 0;
}

void fat32_lfn_run_feed(fat32_lfn_run_t *r, const struct fat32_lfn_entry *lfn)
{
    int slot, i;

    if (lfn->seq & LFN_LAST_ENTRY)
        fat32_lfn_run_reset(r);
    slot = fat32_lfn_slots_feed(&r->slots, lfn);
    if (slot < 0)
        return;
    for (i = 0; i < FAT32_LFN_CHARS; i++)
        r->units[slot * FAT32_LFN_CHARS + i] = (i < 5) ? lfn->name1[i]
                                             : (i < 11) ? lfn->name2[i - 5]
                                             : lfn->name3[i - 11];
}

/* The name a run spells, as UTF-8. Returns 0, with `out` not to be used, for one no file
 * may go by: empty, longer than a name may be (255 units, or 255 bytes of UTF-8), not
 * valid UTF-16, or not storable. Such a file goes by its 8.3 name. */
int fat32_lfn_run_name(const fat32_lfn_run_t *r, char out[FAT32_MAX_NAME])
{
    uint32_t n = 0;
    int len;

    while (n < FAT32_LFN_RUN_UNITS && r->units[n] != 0)
        n++;
    if (n == 0 || n > FAT32_LFN_MAX_UNITS)
        return 0;
    len = nls_cp_utf16_to_utf8(r->units, n, (uint8_t *)out, FAT32_MAX_NAME - 1, NLS_CP_STRICT);
    if (len <= 0)
        return 0;
    out[len] = '\0';
    return fat32_name_storable(out);
}

/* The name a listing shows for a short entry: the long name of the run before it when
 * that run is the entry's own and spells a usable name, else the 8.3 name. Returns 1
 * when the long name was used. */
int fat32_dirent_name(fat32_lfn_run_t *r, const struct fat32_dir_entry *de,
                      char out[FAT32_MAX_NAME])
{
    if (fat32_lfn_slots_bind(&r->slots, de->name) && fat32_lfn_run_name(r, out))
        return 1;
    fat32_short_name_to_str(de->name, out);
    return 0;
}

/* ---- Boot sector and FSInfo ---- */

int fat32_parse_boot_sector(const uint8_t *boot, uint64_t dev_sectors,
                            struct fat32_bpb *bpb, char label[12])
{
    uint32_t backup;

    if (boot[510] != 0x55 || boot[511] != 0xAA) {
        FAT32_BPB_FAIL("FAT32: invalid boot signature");
        return -1;
    }

    /* Every multibyte BPB field sits at an odd or unaligned offset, so each is
     * assembled from bytes rather than read through a cast pointer. */
    bpb->bytes_per_sector    = le16_at(boot + 11);
    bpb->sectors_per_cluster = boot[13];
    bpb->reserved_sectors    = le16_at(boot + 14);
    bpb->num_fats            = boot[16];
    bpb->fat_size_sectors    = le32_at(boot + 36);
    bpb->root_cluster        = le32_at(boot + 44);
    bpb->fs_info_sector      = le16_at(boot + 48);

    /* The driver writes the FSInfo sector, so a field that points into the backup
     * boot sector and its two followers is taken for no FSInfo at all. */
    backup = le16_at(boot + 50);
    if (backup != 0 && bpb->fs_info_sector >= backup && bpb->fs_info_sector - backup < 3u)
        bpb->fs_info_sector = 0;

    bpb->total_sectors = le16_at(boot + 19);
    if (bpb->total_sectors == 0)
        bpb->total_sectors = le32_at(boot + 32);

    if (dev_sectors > 0 && bpb->total_sectors > dev_sectors)
        bpb->total_sectors = (uint32_t)dev_sectors;

    /* A wrapped sum is caught by fat32_bpb_check, which recomputes it in 64
     * bits before anything uses this value. */
    bpb->first_fat_sector  = bpb->reserved_sectors;
    bpb->first_data_sector = bpb->reserved_sectors +
                             (uint32_t)bpb->num_fats * bpb->fat_size_sectors;

    /* BS_VolID, offset 67, is the volume's serial only where the extended
     * boot signature (offset 66) says the three fields after it are there. */
    bpb->volume_id = (boot[66] == 0x29) ? le32_at(boot + 67) : 0u;

    /* BS_VolLab, offset 71, 11 bytes, space-padded: there only with the same
     * signature, and "NO NAME" is the formatter's word for no label. A
     * damaged field is no label, never the part before its first NUL. */
    label[0] = '\0';
    if (boot[66] == 0x29 && fat32_label_from_field(boot + 71, label) &&
        __builtin_memcmp(label, "NO NAME", 8) == 0)
        label[0] = '\0';   /* compared trimmed, so NUL padding is padding too */

    return fat32_bpb_check(bpb, boot);
}

int fat32_parse_fsinfo(const uint8_t *fsi, const struct fat32_bpb *bpb,
                       uint32_t *free_count, uint32_t *next_free)
{
    uint32_t clusters;

    if (le32_at(fsi + 0) != FSINFO_LEAD_SIG ||
        le32_at(fsi + 484) != FSINFO_STRUCT_SIG ||
        le32_at(fsi + 508) != FSINFO_TRAIL_SIG)
        return 0;

    *free_count = le32_at(fsi + 488);
    *next_free  = le32_at(fsi + 492);

    /* A hint outside the data clusters is ignored, not trusted. bpb has passed
     * fat32_bpb_check, so first_data_sector < total_sectors. */
    clusters = fat32_bpb_last_cluster(bpb) - 1u;
    if (*next_free < 2 || *next_free >= clusters + 2u)
        *next_free = 2;
    /* More free clusters than the volume has is a forged count: unknown, so
     * the driver rescans rather than reporting it. */
    if (*free_count != FSINFO_UNKNOWN && *free_count > clusters)
        *free_count = FSINFO_UNKNOWN;
    return 1;
}
