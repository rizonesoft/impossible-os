/* ============================================================================
 * fat32_dir.c -- Directory operations
 *
 * 8.3 short name generation, directory reading (with LFN support),
 * directory entry manipulation (find free slot, write entry),
 * directory size updates, and FAT datetime conversion.
 * ============================================================================ */

#include "fat32_internal.h"
#include "kernel/csprng.h"
#include "kernel/nt/nls_cp.h"

/* ---- 8.3 short name generation (stateless) ---- */

/* Characters a long name may hold and an 8.3 name may not. */
static int sfn_replaces(char c)
{
    return c == '+' || c == ',' || c == ';' || c == '=' || c == '[' || c == ']';
}

/* The 8.3 byte for the next character of *p, which moves past it: 0 for one an 8.3 name
 * leaves out, '_' for one it has no byte for. */
static uint8_t sfn_next_byte(const char **p)
{
    char c = **p;
    uint32_t scalar;
    int used;

    if ((uint8_t)c >= 0x80) {
        used = nls_cp_utf8_next((const uint8_t *)*p, NLS_CP_UTF8_MAX_CHAR, 0, &scalar);
        *p += used ? used : 1;
        return '_';
    }
    (*p)++;
    if (c == ' ' || c == '.')
        return 0;
    if (sfn_replaces(c))
        return '_';
    return (uint8_t)((c >= 'a' && c <= 'z') ? c - 32 : c);
}

/* The 8.3 form of `name` before any numeric tail. */
static void fat32_make_short_name(const char *name, uint8_t *short_name)
{
    const char *p, *dot = (const char *)0;
    int i, j = 0;

    for (i = 0; i < 11; i++)
        short_name[i] = ' ';
    for (p = name; *p; p++)
        if (*p == '.')
            dot = p;

    for (p = name; *p && p != dot && j < 8; ) {
        uint8_t b = sfn_next_byte(&p);

        if (b)
            short_name[j++] = b;
    }
    for (p = dot ? dot + 1 : "", j = 8; *p && j < 11; ) {
        uint8_t b = sfn_next_byte(&p);

        if (b)
            short_name[j++] = b;
    }
}

/* ---- LFN helpers ---- */

int fat32_lfn_slot_count(const char *name)
{
    int units = fat32_name_to_units(name, (uint16_t *)0);

    return units < 0 ? -1 : (units + FAT32_LFN_CHARS - 1) / FAT32_LFN_CHARS;
}

int fat32_needs_lfn(const char *name)
{
    int i, len = 0, dot_pos = -1, dot_count = 0;

    for (i = 0; name[i]; i++) {
        len++;
        if (name[i] == '.') { dot_pos = i; dot_count++; }
        /* Non-ASCII or special chars require LFN */
        if ((uint8_t)name[i] > 127) return 1;
        /* Lowercase requires LFN (8.3 is uppercase only) */
        if (name[i] >= 'a' && name[i] <= 'z') return 1;
        /* Spaces in name require LFN, as do the characters 8.3 has no byte for */
        if (name[i] == ' ' || sfn_replaces(name[i])) return 1;
    }

    /* More than one dot requires LFN, and so does a dot with nothing before it */
    if (dot_count > 1 || dot_pos == 0) return 1;

    /* Name part > 8 chars or extension > 3 chars */
    if (dot_pos < 0) {
        if (len > 8) return 1;
    } else {
        if (dot_pos > 8) return 1;
        if (len - dot_pos - 1 > 3) return 1;
    }

    return 0;
}

/* Lay a numeric tail over the base: it follows a short base directly and cuts
 * a long one to fit, because FAT forbids a space inside the name part. */
static void sfn_apply_tail(uint8_t *sfn, int base_len, int tail)
{
    int digits = (tail >= 10) ? 2 : 1;
    int pos = base_len;
    int k;

    if (pos > 7 - digits)
        pos = 7 - digits;
    for (k = 0; k < 8; k++)
        if (k >= pos)
            sfn[k] = ' ';
    sfn[pos++] = '~';
    if (digits == 2)
        sfn[pos++] = (uint8_t)('0' + (tail / 10));
    sfn[pos] = (uint8_t)('0' + (tail % 10));
}

/* Names of the shape BASE~N.EXT that one new file could take, and which N are taken. */
struct sfn_family {
    uint8_t base[11];
    int     base_len;
    int     max_tail;
    uint8_t used[FAT32_SFN_MAX_TAIL + 1];
};

/* What a walk of a directory finds about the 8.3 names a new file could take. Too large
 * for a kernel stack. */
struct sfn_claims {
    uint8_t exact[11];            /* the name's own 8.3 form, for a name that needs no tail */
    int     exact_taken;
    struct sfn_family family[2];  /* tails over the name's start, then over a hash of it */
    fat32_lfn_run_t run;
    char    name[FAT32_MAX_NAME];
};

/* `raw` is the name of a live file: no new file may take it. */
static void sfn_claim(struct sfn_claims *c, const uint8_t raw[11])
{
    uint8_t cand[11];
    int end = 8, p, t = 0, f, k;

    if (__builtin_memcmp(raw, c->exact, 11) == 0)
        c->exact_taken = 1;
    /* The tail is the LAST '~' and the digits after it, read from the right: a base
     * may hold a literal '~' of its own ("A~BCDE~1"). */
    while (end > 0 && raw[end - 1] == ' ')
        end--;
    p = end;
    while (p > 0 && raw[p - 1] >= '0' && raw[p - 1] <= '9')
        p--;
    if (p == end || end - p > 2 || p == 0 || raw[p - 1] != '~')
        return;
    for (k = p; k < end; k++)
        t = t * 10 + (raw[k] - '0');
    for (f = 0; f < 2; f++) {
        struct sfn_family *fam = &c->family[f];

        if (t < 1 || t > fam->max_tail)
            continue;
        __builtin_memcpy(cand, fam->base, 11);
        sfn_apply_tail(cand, fam->base_len, t);
        if (__builtin_memcmp(cand, raw, 11) == 0)
            fam->used[t] = 1;
    }
}

/* 1, with `raw` filled, when a long name is also what some 8.3 name shows as ("foo~1.txt"):
 * a new file given that 8.3 name could not be opened by it. */
static int sfn_shaped(const char *name, uint8_t raw[11])
{
    char shown[FAT32_SFN_STR];

    fat32_make_short_name(name, raw);
    fat32_short_name_to_str(raw, shown);
    return fat32_strcasecmp(shown, name);
}

/* Claim every name the directory holds, in one walk: each file's 8.3 name, what that name
 * shows as where the disk spells it another way (a byte no writer uses shows as '_', a
 * lower case letter as itself), and its long name where that has the 8.3 shape, but for the
 * long name of `renamed`, which that file is about to give up (NULL for none). 0 after a
 * complete walk, -1 when the directory could not be read to its end, when no name is known
 * free: a wrong "free" puts a duplicate short name on the disk. */
static int sfn_scan_claims(struct fat32_volume *vol, uint32_t dir_cluster,
                           const struct fat32_dirent_loc *renamed, struct sfn_claims *c)
{
    uint32_t bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    uint32_t cur_cluster = dir_cluster;
    struct fat32_chain_walk walk = FAT32_CHAIN_WALK_INIT;
    uint8_t *cluster_buf;
    int result = -1;

    cluster_buf = (uint8_t *)kmalloc(bytes_per_cluster);
    if (!cluster_buf)
        return -1;
    fat32_lfn_run_reset(&c->run);

    while (cur_cluster >= 2 && cur_cluster < FAT32_EOC) {
        uint32_t i;

        if (fat32_chain_visit(vol, cur_cluster, &walk) != 0 ||
            fat32_read_dir_sectors(vol, cluster_to_sector(vol, cur_cluster),
                                     vol->bpb.sectors_per_cluster, cluster_buf) != 0)
            goto out;

        for (i = 0; i < bytes_per_cluster; i += 32) {
            const struct fat32_dir_entry *de = (const struct fat32_dir_entry *)&cluster_buf[i];
            int kind = fat32_dirent_step(&c->run.slots, de);
            uint8_t raw[11];

            if (kind == FAT32_DE_END) { result = 0; goto out; }
            if (kind == FAT32_DE_SLOT)
                fat32_lfn_run_feed(&c->run, (const struct fat32_lfn_entry *)de);
            if (kind != FAT32_DE_FILE)
                continue;
            sfn_claim(c, de->name);
            fat32_short_name_to_str(de->name, c->name);
            if (sfn_shaped(c->name, raw))
                sfn_claim(c, raw);
            if (fat32_dirent_name(&c->run, de, c->name) &&
                !(renamed && renamed->cluster == cur_cluster && renamed->byte_offset == i) &&
                sfn_shaped(c->name, raw))
                sfn_claim(c, raw);
        }

        if (fat32_next_cluster_checked(vol, cur_cluster, &cur_cluster) != 0)
            goto out;
    }
    result = 0;

out:
    kfree(cluster_buf);
    return result;
}

/* The base of the second family: the first two characters and four hex digits of a hash of
 * the whole name, as Windows does. Names in a script 8.3 has no bytes for all start with
 * the same underscores, so a directory of them would soon use up the first family. */
static void sfn_hash_base(const char *name, struct sfn_family *fam)
{
    uint32_t h = 2166136261u;
    int i;

    for (; *name; name++)
        h = (h ^ (uint8_t)*name) * 16777619u;
    h ^= h >> 16;
    if (fam->base_len > 2)
        fam->base_len = 2;
    for (i = 12; i >= 0; i -= 4)
        fam->base[fam->base_len++] = (uint8_t)"0123456789ABCDEF"[(h >> i) & 0xFu];
    for (i = fam->base_len; i < 8; i++)
        fam->base[i] = ' ';
}

int fat32_generate_sfn(struct fat32_volume *vol, uint32_t dir_cluster, const char *name,
                       const struct fat32_dirent_loc *renamed, uint8_t *sfn)
{
    struct sfn_claims *c;
    int f, tail, result = -1;

    if (!fat32_name_storable(name))
        return -1;
    c = (struct sfn_claims *)kmalloc(sizeof(*c));
    if (!c)
        return -1;
    __builtin_memset(c, 0, sizeof(*c));

    /* A name that needs no long name is its own 8.3 name, with no tail to vary: taken
     * means refused. */
    fat32_make_short_name(name, sfn);
    if (!fat32_needs_lfn(name)) {
        __builtin_memcpy(c->exact, sfn, 11);
        if (sfn_scan_claims(vol, dir_cluster, renamed, c) == 0 && !c->exact_taken)
            result = 0;
        goto out;
    }

    for (f = 0; f < 2; f++) {
        struct sfn_family *fam = &c->family[f];

        __builtin_memcpy(fam->base, sfn, 11);
        while (fam->base_len < 8 && sfn[fam->base_len] != ' ')
            fam->base_len++;
        fam->max_tail = f == 0 ? FAT32_SFN_MAX_TAIL : 9;
    }
    sfn_hash_base(name, &c->family[1]);
    if (sfn_scan_claims(vol, dir_cluster, renamed, c) != 0)
        goto out;
    for (f = 0; f < 2 && result != 0; f++) {
        for (tail = 1; tail <= c->family[f].max_tail; tail++) {
            if (!c->family[f].used[tail]) {
                __builtin_memcpy(sfn, c->family[f].base, 11);
                sfn_apply_tail(sfn, c->family[f].base_len, tail);
                result = 0;
                break;
            }
        }
    }

out:
    kfree(c);
    return result;
}

/* Bytes that were cleared so that no reader takes them for entries are on the device before
 * anything makes their place reachable: an entry over the directory's end, a link to a new
 * cluster, the entry of a new directory. The device may store its writes in any order, and a
 * power cut between the two would bring old entries back. The mark outlives a sync that
 * failed, so the next user of the space asks again. */
static int fat32_dir_clears_stored(struct fat32_volume *vol)
{
    if (!vol->clears_unstored)
        return 0;
    if (fat32_device_order(vol) != 0)
        return -1;
    vol->clears_unstored = 0;
    return 0;
}

/* Clear `cluster` from byte `from` to its end, on the disk rather than in the
 * cache, skipping the write when it is already clear. */
static int dir_scrub_cluster(struct fat32_volume *vol, uint32_t cluster,
                             uint8_t *cluster_buf, uint32_t from)
{
    uint32_t bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    uint32_t i;
    int dirty = 0;

    for (i = from; i < bytes_per_cluster; i++) {
        if (cluster_buf[i] != 0) {
            cluster_buf[i] = 0;
            dirty = 1;
        }
    }
    if (!dirty)
        return 0;
    vol->clears_unstored = 1;
    return fat32_write_sectors_multi(vol, cluster_to_sector(vol, cluster),
                                     vol->bpb.sectors_per_cluster, cluster_buf);
}

static int dir_set_first_byte(struct fat32_volume *vol, uint32_t cluster,
                              uint32_t byte_offset, uint8_t first)
{
    uint32_t sector = cluster_to_sector(vol, cluster) + byte_offset / 512u;
    uint8_t buf[512];

    if (fat32_read_sector(vol, sector, buf) != 0)
        return -1;
    buf[byte_offset % 512u] = first;
    return fat32_write_dir_sector(vol, sector, buf);
}

static int dir_mark_deleted(struct fat32_volume *vol, uint32_t cluster,
                            uint32_t byte_offset)
{
    return dir_set_first_byte(vol, cluster, byte_offset, 0xE5);
}

/* Read-only walk of a directory chain: 0 when it reaches a clean end through
 * valid data clusters, -1 on a cycle, an out-of-range, reserved, BAD or free link,
 * or a FAT read failure. A chain longer than the volume has clusters must repeat
 * one. */
static int dir_chain_valid(struct fat32_volume *vol, uint32_t cluster)
{
    struct fat32_chain_walk walk = FAT32_CHAIN_WALK_INIT;

    while (cluster < FAT32_EOC) {
        if (fat32_chain_visit(vol, cluster, &walk) != 0)
            return -1;
        if (fat32_next_cluster_checked(vol, cluster, &cluster) != 0)
            return -1;
    }
    return 0;
}

/* Advance a directory cursor one entry, following the cluster chain at a
 * boundary. Directory clusters are not contiguous on disk, so an entry position
 * can never be computed by adding to a sector number. */
static int dir_cursor_next(struct fat32_volume *vol, uint32_t *cluster,
                           uint32_t *byte_offset)
{
    uint32_t next;

    *byte_offset += 32;
    if (*byte_offset < vol->bpb.sectors_per_cluster * 512u)
        return 0;
    if (fat32_next_cluster_checked(vol, *cluster, &next) != 0 ||
        next < 2 || next >= FAT32_EOC)
        return -1;
    *cluster = next;
    *byte_offset = 0;
    return 0;
}

/* Find N contiguous free directory entries. Returns the sector/offset of the
 * FIRST one and the cluster holding it; the run may continue into later
 * clusters of the chain. Extends the directory if needed.
 *
 * The first 0x00 ends the directory, and FAT defines everything after it as
 * free whatever bytes it holds. Those bytes are cleared when the scan reaches
 * them: left alone they would either reset the run, placing a new file beyond
 * the terminator where no reader looks, or come back to life as entries once
 * the terminator is consumed. So a scan past the terminator walks to the end of
 * the chain even when the run is already long enough, and the chain is validated
 * first: scrubbing a cluster reached a second time through a corrupt link would
 * erase the live entries in front of its terminator.
 *
 * A live LFN slot directly before the chosen run is an orphan, because a real run is
 * always followed by its short entry. It is invalidated on the device before the run
 * is returned: a failed cleanup, failed publish or crash can leave one, and a new
 * short entry landing behind it with a matching checksum would inherit its name. */
int fat32_find_free_dir_slots(struct fat32_volume *vol,
                               uint32_t dir_cluster, uint32_t count,
                               uint32_t *out_sector, uint32_t *out_offset,
                               uint32_t *out_cluster)
{
    uint32_t bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    uint8_t *cluster_buf;
    uint32_t cur_cluster = dir_cluster;
    uint32_t run_start_sector = 0, run_start_offset = 0, run_start_cluster = 0;
    uint32_t run_len = 0;
    uint32_t prev_cluster = 0;
    uint32_t lfn_cluster = 0, lfn_offset = 0;       /* LFN slot just passed, if any */
    uint32_t orphan_cluster = 0, orphan_offset = 0; /* the one before the current run */
    uint64_t dir_bytes = 0;                         /* the chain's length so far */
    int past_end = 0;

    if (dir_chain_valid(vol, dir_cluster) != 0) {
        klog(LOG_WARN, "fat32", "directory chain from cluster %u is corrupt; "
             "refusing to allocate entries", (uint64_t)dir_cluster);
        return -1;
    }

    cluster_buf = (uint8_t *)kmalloc(bytes_per_cluster);
    if (!cluster_buf)
        return -1;

    while (cur_cluster >= 2 && cur_cluster < FAT32_EOC) {
        uint32_t sector = cluster_to_sector(vol, cur_cluster);
        uint32_t i;
        int scrubbed = 0;

        if (fat32_read_dir_sectors(vol, sector, vol->bpb.sectors_per_cluster,
                                     cluster_buf) != 0) {
            kfree(cluster_buf);
            return -1;
        }

        for (i = 0; i < bytes_per_cluster; i += 32) {
            if (past_end || cluster_buf[i] == 0x00) {
                past_end = 1;
                if (!scrubbed) {
                    if (dir_scrub_cluster(vol, cur_cluster, cluster_buf, i) != 0) {
                        kfree(cluster_buf);
                        return -1;
                    }
                    scrubbed = 1;
                }
            }
            if (cluster_buf[i] == 0x00 || cluster_buf[i] == 0xE5) {
                if (run_len == 0) {
                    run_start_sector = sector + (i / 512);
                    run_start_offset = i % 512;
                    run_start_cluster = cur_cluster;
                    orphan_cluster = lfn_cluster;
                    orphan_offset = lfn_offset;
                }
                run_len++;
                lfn_cluster = 0;
                if (run_len >= count && !past_end)
                    goto found;
            } else {
                run_len = 0;
                lfn_cluster = (((const struct fat32_dir_entry *)&cluster_buf[i])->attr ==
                               FAT32_ATTR_LFN) ? cur_cluster : 0;
                lfn_offset = i;
            }
        }

        prev_cluster = cur_cluster;
        dir_bytes += bytes_per_cluster;
        if (fat32_next_cluster_checked(vol, cur_cluster, &cur_cluster) != 0) {
            kfree(cluster_buf);
            return -1;
        }
    }

    if (prev_cluster == 0) {
        kfree(cluster_buf);
        return -1;
    }

    /* Extend the directory until the run fits: a long name can need more
     * entries than one small cluster holds. The zeros go through the
     * write-through path before the cached FAT link exists, so the flush that
     * publishes the link cannot overtake them and expose a recycled cluster's
     * old bytes as directory entries, and the device stores them before it
     * gets the link (fat32_dir_clears_stored). */
    while (run_len < count) {
        uint32_t new_cluster;
        uint32_t k;

        /* FAT allows a directory 65,536 entries (2 MiB), as Windows enforces:
         * the directory is full. */
        if (dir_bytes + bytes_per_cluster > (uint64_t)FAT32_DIR_INDEX_NAMES * 32u) {
            klog(LOG_WARN, "fat32", "directory at cluster %u is full (65536 entries)",
                 (uint64_t)dir_cluster);
            kfree(cluster_buf);
            return -1;
        }
        new_cluster = fat32_alloc_cluster(vol);
        if (new_cluster == 0) {
            kfree(cluster_buf);
            return -1;
        }
        for (k = 0; k < bytes_per_cluster; k++)
            cluster_buf[k] = 0;
        vol->clears_unstored = 1;
        if (fat32_write_sectors_multi(vol, cluster_to_sector(vol, new_cluster),
                                      vol->bpb.sectors_per_cluster,
                                      cluster_buf) != 0) {
            fat32_free_chain(vol, new_cluster);
            kfree(cluster_buf);
            return -1;
        }
        /* The cluster is allocated on the device before anything links to it:
         * its FAT sector can be another than the link's, and a directory that
         * runs into a free cluster is one no mount can repair. */
        if (scache_flush(vol) != 0 || fat32_dir_clears_stored(vol) != 0) {
            fat32_free_chain(vol, new_cluster);
            kfree(cluster_buf);
            return -1;
        }
        /* A failed link may still have reached the first FAT copy, so the
         * cluster stays allocated: a lost cluster is what fsck reclaims, while
         * freeing a cluster the chain may reference is a cross-link. The volume
         * is marked for repair, so no clean marker covers the kept cluster. */
        /* A fresh cluster linked at the chain's end: no run any reader
         * holds changes, so fat_gen stays. */
        if (fat32_set_fat_link(vol, prev_cluster, new_cluster) != 0) {
            fat32_ask_repair(vol);
            klog(LOG_WARN, "fat32",
                 "directory extension: link %u -> %u failed; cluster retained",
                 (uint64_t)prev_cluster, (uint64_t)new_cluster);
            kfree(cluster_buf);
            return -1;
        }
        if (run_len == 0) {
            run_start_sector = cluster_to_sector(vol, new_cluster);
            run_start_offset = 0;
            run_start_cluster = new_cluster;
            orphan_cluster = lfn_cluster;
            orphan_offset = lfn_offset;
        }
        run_len += bytes_per_cluster / 32;
        prev_cluster = new_cluster;
        dir_bytes += bytes_per_cluster;
    }

found:
    if (orphan_cluster != 0) {
        vol->clears_unstored = 1;
        if (dir_mark_deleted(vol, orphan_cluster, orphan_offset) != 0 || scache_flush(vol) != 0) {
            kfree(cluster_buf);
            return -1;
        }
    }
    if (fat32_dir_clears_stored(vol) != 0) {
        kfree(cluster_buf);
        return -1;
    }
    *out_sector = run_start_sector;
    *out_offset = run_start_offset;
    *out_cluster = run_start_cluster;
    kfree(cluster_buf);
    return 0;
}

static int dir_cursor_write(struct fat32_volume *vol, uint32_t cluster,
                            uint32_t byte_offset,
                            const struct fat32_dir_entry *entry)
{
    return fat32_write_dir_entry(vol,
                                 cluster_to_sector(vol, cluster) + byte_offset / 512u,
                                 byte_offset % 512u, entry);
}

/* 1 when the name of the directory at `dir_cluster` may be in the cache only, after a create
 * or a delete of it that failed: a file made under it would be lost with it. */
static int dir_name_owed(struct fat32_volume *vol, uint32_t dir_cluster)
{
    uint8_t disk[512];
    int i;
    uint32_t at;

    for (i = 0; i < SCACHE_SLOTS; i++) {
        const scache_entry_t *e = &vol->cache[i];

        if (!e->valid || !e->dirty || !e->dir)
            continue;
        for (at = 0; at < 512u; at += 32u) {
            const struct fat32_dir_entry *de = (const struct fat32_dir_entry *)&e->data[at];
            const struct fat32_dir_entry *there = (const struct fat32_dir_entry *)&disk[at];

            if (de->name[0] == 0x00 || (uint8_t)de->name[0] == 0xE5 || de->name[0] == '.' ||
                de->attr == FAT32_ATTR_LFN || !(de->attr & FAT32_ATTR_DIRECTORY) ||
                (((uint32_t)de->first_cluster_hi << 16) | de->first_cluster_lo) != dir_cluster)
                continue;
            return fat32_read_proved(vol, e->sector, 1u, disk) != 0 ||
                   __builtin_memcmp(there->name, de->name, sizeof(de->name)) != 0 ||
                   there->first_cluster_hi != de->first_cluster_hi ||
                   there->first_cluster_lo != de->first_cluster_lo;
        }
    }
    return 0;
}

/* A slot a deleted file left still holds that file's cluster and size, and a write
 * the power cuts short can land its beginning only. So a new entry is first written
 * whole with its first byte saying deleted, and only that byte changes afterwards:
 * the slot is live with the new contents or it is not live. */
int fat32_dir_stage(struct fat32_volume *vol, uint32_t dir_cluster,
                    const char *name, const struct fat32_dir_entry *de,
                    struct fat32_dirent_loc *loc)
{
    int units_len = fat32_name_to_units(name, (uint16_t *)0);
    int slots = fat32_needs_lfn(name) ? fat32_lfn_slot_count(name) : 0;
    uint16_t *units;
    int result = -1;
    uint8_t checksum = fat32_lfn_checksum(de->name);
    struct fat32_dir_entry dead = *de;
    uint32_t sector, offset, cluster, byte;
    int s;

    /* A name that cannot be encoded would be written and then not read back by any reader. */
    if (units_len < 0)
        return -1;
    units = (uint16_t *)kmalloc(FAT32_LFN_MAX_UNITS * sizeof(*units));
    if (!units)
        return -1;
    (void)fat32_name_to_units(name, units);
    /* Everything before goes out first, so what is unwritten after a failure is this run. */
    if (scache_flush(vol) != 0 || dir_name_owed(vol, dir_cluster) ||
        fat32_find_free_dir_slots(vol, dir_cluster, (uint32_t)slots + 1u,
                                  &sector, &offset, &cluster) != 0)
        goto out;
    byte = (sector - cluster_to_sector(vol, cluster)) * 512u + offset;

    /* Where the entry sits in the directory's chain is not counted here: a
     * delete of it drops its directory's listing and index, and only those
     * (dir_listing_forget). */
    loc->dir = dir_cluster;
    loc->ordinal = FAT32_DIR_ORDINAL_UNKNOWN;
    loc->run_cluster = cluster;
    loc->run_offset = byte;
    loc->run_entries = (uint32_t)slots + 1u;
    loc->de = *de;

    /* Long-name slots, last part of the name first. */
    for (s = slots; s >= 1; s--) {
        struct fat32_lfn_entry lfn;
        uint8_t *p = (uint8_t *)&lfn;
        int ci;

        for (ci = 0; ci < 32; ci++) p[ci] = 0;
        lfn.seq = 0xE5;
        lfn.attr = FAT32_ATTR_LFN;
        lfn.checksum = checksum;
        for (ci = 0; ci < FAT32_LFN_CHARS; ci++) {
            int idx = (s - 1) * FAT32_LFN_CHARS + ci;
            uint16_t ch = idx < units_len ? units[idx]
                        : idx == units_len ? 0x0000 : 0xFFFF;

            if (ci < 5)
                lfn.name1[ci] = ch;
            else if (ci < 11)
                lfn.name2[ci - 5] = ch;
            else
                lfn.name3[ci - 11] = ch;
        }
        if (dir_cursor_write(vol, cluster, byte, (const struct fat32_dir_entry *)&lfn) != 0 ||
            dir_cursor_next(vol, &cluster, &byte) != 0)
            goto failed;
    }
    loc->cluster = cluster;
    loc->byte_offset = byte;
    dead.name[0] = 0xE5;
    if (dir_cursor_write(vol, cluster, byte, &dead) == 0 && scache_flush(vol) == 0) {
        result = 0;
        goto out;
    }
failed:
    (void)scache_flush(vol);    /* dead entries only: said here, not to the next operation */
out:
    kfree(units);
    return result;
}

/* Give a run's slots their sequence numbers back: every other byte of them is as it was
 * written. */
static int dir_mark_run_live(struct fat32_volume *vol, const struct fat32_dirent_loc *loc)
{
    uint32_t cluster = loc->run_cluster;
    uint32_t byte = loc->run_offset;
    uint32_t s;

    for (s = loc->run_entries - 1u; s >= 1u; s--) {
        uint8_t seq = (uint8_t)(s | (s == loc->run_entries - 1u ? LFN_LAST_ENTRY : 0u));

        if (dir_set_first_byte(vol, cluster, byte, seq) != 0 ||
            dir_cursor_next(vol, &cluster, &byte) != 0)
            return -1;
    }
    return 0;
}

int fat32_dir_flush_entry(struct fat32_volume *vol, uint32_t sector, uint32_t offset,
                          const struct fat32_dir_entry *before, const struct fat32_dir_entry *after)
{
    uint8_t buf[512];
    const uint8_t *there = buf + offset;
    int is = scache_flush_watch(vol, sector, buf);

    if (is != SCACHE_IS_READ)
        return is == SCACHE_IS_WRITTEN ? FAT32_ENTRY_LANDED : FAT32_ENTRY_UNKNOWN;
    if (__builtin_memcmp(there, after, sizeof(*after)) == 0)
        return FAT32_ENTRY_LANDED;
    return __builtin_memcmp(there, before, sizeof(*before)) == 0 ? FAT32_ENTRY_NOT_LANDED : FAT32_ENTRY_UNKNOWN;
}

/* fat32_dir_change_entry for a caller that knows the whole name to be on the device. */
static int dir_change_named(struct fat32_volume *vol, uint32_t sector, uint32_t offset,
                            const struct fat32_dir_entry *was, uint8_t *buf)
{
    struct fat32_dir_entry *de = (struct fat32_dir_entry *)&buf[offset];
    int landed;

    if (fat32_write_dir_sector(vol, sector, buf) != 0)
        return FAT32_ENTRY_NOT_LANDED;
    landed = fat32_dir_flush_entry(vol, sector, offset, was, de);
    if (landed != FAT32_ENTRY_LANDED) {
        *de = *was;
        (void)fat32_write_dir_sector(vol, sector, buf);
        scache_told(vol, sector);
    }
    return landed;
}

int fat32_dir_change_entry(struct fat32_volume *vol, uint32_t dir_cluster, uint32_t sector, uint32_t offset,
                           const struct fat32_dir_entry *was, uint8_t *buf)
{
    if (fat32_name_still_owed(vol, dir_cluster, sector, offset, was->name))
        return FAT32_ENTRY_NOT_LANDED;
    return dir_change_named(vol, sector, offset, was, buf);
}

int fat32_dir_flush_loc(struct fat32_volume *vol, const struct fat32_dirent_loc *loc,
                        const struct fat32_dir_entry *before, const struct fat32_dir_entry *after)
{
    return fat32_dir_flush_entry(vol, cluster_to_sector(vol, loc->cluster) + loc->byte_offset / 512u,
                                 loc->byte_offset % 512u, before, after);
}

int fat32_dir_same_sector(const struct fat32_dirent_loc *a, const struct fat32_dirent_loc *b)
{
    return a->cluster == b->cluster && a->byte_offset / 512u == b->byte_offset / 512u;
}

/* The run starts in another sector than its short entry, so the device can have one and not the other. */
static int dir_run_split(const struct fat32_dirent_loc *loc)
{
    return loc->run_cluster != loc->cluster || loc->run_offset / 512u != loc->byte_offset / 512u;
}

int fat32_dir_commit(struct fat32_volume *vol, const struct fat32_dirent_loc *loc, int ordered)
{
    struct fat32_dir_entry dead = loc->de;

    dead.name[0] = 0xE5;
    if (dir_mark_run_live(vol, loc) != 0)
        return FAT32_ENTRY_NOT_LANDED;
    /* The short entry publishes the whole run, so it goes last and alone: landing
     * before a long-name slot, it would leave the file under a bare 8.3 alias. */
    if ((loc->run_entries > 1u && scache_flush(vol) != 0) ||
        (ordered && fat32_device_order(vol) != 0) ||
        dir_set_first_byte(vol, loc->cluster, loc->byte_offset, loc->de.name[0]) != 0)
        return FAT32_ENTRY_NOT_LANDED;
    return fat32_dir_flush_loc(vol, loc, &dead, &loc->de);
}

/* ---- Lookup and removal by name ---- */

/* `name` is longer than any name is shown. A letter and its capital can differ in length, so
 * such a spelling could still fold to an entry's name: no lookup takes it. */
static int dir_name_too_long(const char *name)
{
    uint32_t n = 0;

    while (n < FAT32_MAX_NAME && name[n])
        n++;
    return n == FAT32_MAX_NAME;
}

/* fat32_dir_lookup; with `besides` fat32_dir_name_taken: that entry is passed over and no
 * alias counts; with no `name` fat32_dir_own_loc: the entry at the place of `besides`. */
static int dir_lookup(struct fat32_volume *vol, uint32_t dir_cluster, const char *name,
                      const struct fat32_dirent_loc *besides, struct fat32_dirent_loc *loc)
{
    uint32_t bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    uint8_t *cluster_buf;
    fat32_lfn_run_t lfn_run;
    char shown[FAT32_MAX_NAME];
    struct fat32_dirent_loc run;
    uint32_t cur_cluster = dir_cluster;
    uint32_t ordinal = 0;
    int alias_hit = 0;
    int result = -1;

    /* Dot entries are the directory's structure, never a file to act on by name.
     * Every by-name operation comes through here, so each of them refuses these. */
    if (name && name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))
        return -1;
    if (name && dir_name_too_long(name))
        return -1;

    if (dir_chain_valid(vol, dir_cluster) != 0)
        return -1;

    cluster_buf = (uint8_t *)kmalloc(bytes_per_cluster);
    if (!cluster_buf)
        return -1;
    fat32_lfn_run_reset(&lfn_run);

    while (cur_cluster >= 2 && cur_cluster < FAT32_EOC) {
        uint32_t i;

        if (fat32_read_dir_sectors(vol, cluster_to_sector(vol, cur_cluster),
                                     vol->bpb.sectors_per_cluster,
                                     cluster_buf) != 0)
            goto out;

        for (i = 0; i < bytes_per_cluster; i += 32) {
            const struct fat32_dir_entry *de =
                (const struct fat32_dir_entry *)&cluster_buf[i];
            int bound, kind = fat32_dirent_step(&lfn_run.slots, de);

            if (kind == FAT32_DE_END) {
                result = alias_hit;
                goto out;
            }
            if (kind == FAT32_DE_SLOT) {
                const struct fat32_lfn_entry *lfn =
                    (const struct fat32_lfn_entry *)&cluster_buf[i];

                if (lfn->seq & LFN_LAST_ENTRY) {
                    run.run_cluster = cur_cluster;
                    run.run_offset = i;
                    run.run_entries = (uint32_t)(lfn->seq & ~LFN_LAST_ENTRY) + 1u;
                }
                fat32_lfn_run_feed(&lfn_run, lfn);
            }
            if (kind != FAT32_DE_FILE)
                continue;

            /* The slots before this entry are its own only if they ran down to slot 1
             * and carry the checksum this short name produces. They go with it when it
             * is deleted or renamed, whether or not they spell a usable name. */
            bound = fat32_lfn_slots_bind(&lfn_run.slots, de->name);
            if (!bound) {
                run.run_cluster = cur_cluster;
                run.run_offset = i;
                run.run_entries = 1u;
            }
            run.cluster = cur_cluster;
            run.byte_offset = i;
            run.dir = dir_cluster;
            run.ordinal = ordinal;
            run.de = *de;
            if (besides && besides->cluster == cur_cluster && besides->byte_offset == i && !name) {
                *loc = run;
                result = 1;
                goto out;
            }
            if (!name || (besides && besides->cluster == cur_cluster && besides->byte_offset == i))
                continue;

            /* From here `bound` means: the entry goes by its long name. */
            bound = bound && fat32_lfn_run_name(&lfn_run, shown);
            if (bound && fat32_strcasecmp(shown, name)) {
                *loc = run;
                result = 1;
                goto out;
            }

            fat32_short_name_to_str(de->name, shown);
            if (fat32_strcasecmp(shown, name)) {
                if (!bound) {
                    *loc = run;
                    result = 1;
                    goto out;
                }
                /* The on-disk alias of a long-named file. Keep looking: another
                 * file's real long name takes precedence over an alias. */
                if (!alias_hit && !besides) {
                    *loc = run;
                    alias_hit = 1;
                }
            }
        }

        if (fat32_next_cluster_checked(vol, cur_cluster, &cur_cluster) != 0)
            goto out;
        ordinal++;
    }
    result = alias_hit;

out:
    kfree(cluster_buf);
    if (result == 1 && fat32_entry_misplaced(vol, dir_cluster, ((uint32_t)loc->de.first_cluster_hi << 16) |
                                                                   loc->de.first_cluster_lo))
        result = -1;
    return result;
}

int fat32_dir_lookup(struct fat32_volume *vol, uint32_t dir_cluster,
                     const char *name, struct fat32_dirent_loc *loc)
{
    return dir_lookup(vol, dir_cluster, name, (const struct fat32_dirent_loc *)0, loc);
}

int fat32_dir_name_taken(struct fat32_volume *vol, uint32_t dir_cluster, const char *name,
                         const struct fat32_dirent_loc *besides)
{
    struct fat32_dirent_loc other;

    return dir_lookup(vol, dir_cluster, name, besides, &other);
}

int fat32_dir_entry_name(struct fat32_volume *vol, const struct fat32_dirent_loc *loc,
                         char name[FAT32_MAX_NAME])
{
    uint32_t cluster = loc->run_cluster, byte = loc->run_offset, loaded = 0, s;
    uint8_t sector[512];
    fat32_lfn_run_t run;

    fat32_lfn_run_reset(&run);
    for (s = 1u; s < loc->run_entries; s++) {
        const struct fat32_dir_entry *de = (const struct fat32_dir_entry *)&sector[byte % 512u];
        uint32_t at = cluster_to_sector(vol, cluster) + byte / 512u;

        if (at != loaded && fat32_read_sector(vol, at, sector) != 0)
            return -1;
        loaded = at;
        if (fat32_dirent_step(&run.slots, de) == FAT32_DE_SLOT)
            fat32_lfn_run_feed(&run, (const struct fat32_lfn_entry *)de);
        if (dir_cursor_next(vol, &cluster, &byte) != 0)
            return -1;
    }
    (void)fat32_dirent_name(&run, &loc->de, name);
    return 0;
}

static int dirent_is_file(const uint8_t *buf, uint32_t off, const struct fat32_file *f);

int fat32_dir_own_loc(struct fat32_volume *vol, const struct fat32_file *f, struct fat32_dirent_loc *loc)
{
    struct fat32_dirent_loc at = { 0 };

    at.cluster = f->dirent_cluster;
    at.byte_offset = f->dirent_offset;
    if (dir_lookup(vol, f->dir_cluster, (const char *)0, &at, loc) != 1)
        return -1;
    return dirent_is_file((const uint8_t *)&loc->de, 0, f) ? 0 : -1;
}

/* The remembered cluster before `cluster` in the directory, when its link still says so; or 0. */
static uint32_t dir_before_known(struct fat32_volume *vol, uint32_t dir_cluster, uint32_t cluster)
{
    uint32_t i, next;

    for (i = 0; i < FAT32_DIR_BEFORE; i++)
        if (vol->dir_before[i].cluster == cluster && vol->dir_before[i].dir == dir_cluster)
            return fat32_next_cluster_checked(vol, vol->dir_before[i].before, &next) == 0 &&
                   next == cluster ? vol->dir_before[i].before : 0;
    return 0;
}

static void dir_before_remember(struct fat32_volume *vol, uint32_t dir_cluster, uint32_t cluster, uint32_t before)
{
    uint32_t i;

    for (i = 0; i < FAT32_DIR_BEFORE; i++)
        if (vol->dir_before[i].cluster == cluster && vol->dir_before[i].dir == dir_cluster)
            break;
    if (i == FAT32_DIR_BEFORE)
        i = vol->dir_before_next++ % FAT32_DIR_BEFORE;
    vol->dir_before[i].dir = dir_cluster;
    vol->dir_before[i].cluster = cluster;
    vol->dir_before[i].before = before;
}

/* The cluster before `cluster` in the directory, from its FAT chain; 0 when it is the first, or
 * the chain does not tell. One walk remembers the two before it, which a long name may need. */
static uint32_t dir_cluster_before(struct fat32_volume *vol, uint32_t dir_cluster, uint32_t cluster)
{
    uint32_t left = FAT32_DIR_INDEX_NAMES / (vol->bpb.sectors_per_cluster * 16u);
    uint32_t at = dir_before_known(vol, dir_cluster, cluster), before = 0, next;

    if (at != 0)
        return at;
    for (at = dir_cluster; at != cluster && left != 0; left--) {
        if (fat32_next_cluster_checked(vol, at, &next) != 0 || next < 2 || next >= FAT32_EOC)
            return 0;
        if (next == cluster) {
            if (before != 0)
                dir_before_remember(vol, dir_cluster, at, before);
            dir_before_remember(vol, dir_cluster, cluster, at);
            return at;
        }
        before = at;
        at = next;
    }
    return 0;
}

/* Finds the long-name run of the entry at `loc`, which has the short name `sfn`, from the slots
 * before it. 0 when they do not tell, as a run that is not whole; the directory is then walked. */
static int dir_run_before(struct fat32_volume *vol, uint32_t dir_cluster, const uint8_t sfn[11],
                          struct fat32_dirent_loc *loc)
{
    const uint8_t sum = fat32_lfn_checksum(sfn);
    uint32_t cluster = loc->cluster, at = loc->byte_offset, n;
    uint32_t held = cluster_to_sector(vol, cluster) + at / 512u;
    uint8_t buf[512];

    loc->run_cluster = cluster;
    loc->run_offset = at;
    loc->run_entries = 1u;
    if (fat32_read_sector(vol, held, buf) != 0 || __builtin_memcmp(&buf[at % 512u], sfn, 11) != 0)
        return 0;
    for (n = 1; ; n++) {
        const uint8_t *slot;
        uint32_t sector;

        if (at == 0) {
            if (n == 1u && cluster == dir_cluster)
                return 1;               /* the directory's first entry */
            cluster = dir_cluster_before(vol, dir_cluster, cluster);
            if (cluster == 0)
                return 0;
            at = vol->bpb.sectors_per_cluster * 512u;
        }
        at -= 32u;
        sector = cluster_to_sector(vol, cluster) + at / 512u;
        if (sector != held && fat32_read_sector(vol, sector, buf) != 0)
            return 0;
        held = sector;
        slot = &buf[at % 512u];
        if (slot[0] == 0xE5 || slot[11] != FAT32_ATTR_LFN || slot[13] != sum ||
            (uint32_t)(slot[0] & ~LFN_LAST_ENTRY) != n)
            return n == 1u;
        if (slot[0] & LFN_LAST_ENTRY) {
            loc->run_cluster = cluster;
            loc->run_offset = at;
            loc->run_entries = n + 1u;
            return 1;
        }
    }
}

int fat32_name_still_owed(struct fat32_volume *vol, uint32_t dir_cluster, uint32_t sector,
                          uint32_t offset, const uint8_t sfn[11])
{
    const uint32_t from_data = sector - cluster_to_sector(vol, 2u);
    struct fat32_dirent_loc at = { 0 }, own;

    if (!scache_long_name_owed(vol, fat32_lfn_checksum(sfn)))
        return scache_entries_still_owed(vol, sector, offset, 1u);
    /* A slot like this file's may be owed. Its own run, before its entry in its directory, tells
     * whether it is this file's; it is compared together with the entry. */
    at.cluster = from_data / vol->bpb.sectors_per_cluster + 2u;
    at.byte_offset = from_data % vol->bpb.sectors_per_cluster * 512u + offset;
    if (dir_run_before(vol, dir_cluster, sfn, &at))
        return fat32_dir_run_still_owed(vol, &at);
    return dir_lookup(vol, dir_cluster, (const char *)0, &at, &own) != 1 || fat32_dir_run_still_owed(vol, &own);
}

int fat32_entry_misplaced(struct fat32_volume *vol, uint32_t dir_cluster, uint32_t first)
{
    if (first < 2 || (first != vol->bpb.root_cluster && first != dir_cluster))
        return 0;
    fat32_ask_repair(vol);
    klog(LOG_WARN, "fat32", "an entry names the directory at cluster %u as its data; refused until repair",
         (uint64_t)first);
    return 1;
}

int fat32_dir_rewrite_entry(struct fat32_volume *vol,
                            const struct fat32_dirent_loc *loc)
{
    return dir_cursor_write(vol, loc->cluster, loc->byte_offset, &loc->de);
}

void fat32_dir_put_back(struct fat32_volume *vol, const struct fat32_dirent_loc *loc)
{
    (void)fat32_dir_rewrite_entry(vol, loc);
    scache_told(vol, cluster_to_sector(vol, loc->cluster) + loc->byte_offset / 512u);
}

/* Mark a run's LFN slots deleted; 0 when all of them were. With the short entry gone
 * a failure is only worth logging, because the slots bind to nothing. */
static int dir_mark_run_deleted(struct fat32_volume *vol,
                                const struct fat32_dirent_loc *loc)
{
    uint32_t cluster = loc->run_cluster;
    uint32_t byte_offset = loc->run_offset;
    uint32_t n;

    for (n = 1; n < loc->run_entries; n++) {
        if (dir_mark_deleted(vol, cluster, byte_offset) != 0 ||
            dir_cursor_next(vol, &cluster, &byte_offset) != 0) {
            klog(LOG_WARN, "fat32", "long-name slots left at cluster %u",
                 (uint64_t)cluster);
            return -1;
        }
    }
    return 0;
}

/* The short entry goes first and reaches the device on its own: it is what publishes
 * the file, so an interrupted removal leaves only an orphaned run. Marked together,
 * one flush could land the slots first (it writes in cache-slot order) and strand the
 * file under its bare 8.3 alias. A mark that is not known to have landed is undone in
 * the cache, so to every later lookup the entry is still there. The run is followed
 * along the chain, so it may begin in an earlier cluster. */
/* The entry whose short entry sat at `loc` left the disk. A delete moves no
 * other entry, so the listing of its window loses its slot, a listing of a
 * later window keeps its names with each one place lower, and a listing of an
 * earlier window or another directory is as it was. A cleanup that lists a
 * directory and deletes as it goes then reads each window once, not once per
 * file. The directory's name index counts the name gone from its window
 * (dir_index_forget). */
static void dir_index_forget(struct fat32_volume *vol, const struct fat32_dirent_loc *loc);

static uint32_t dir_entry_window(const struct fat32_volume *vol, const struct fat32_dirent_loc *loc);

static void dir_listing_forget(struct fat32_volume *vol, const struct fat32_dirent_loc *loc)
{
    uint32_t i, w;

    dir_index_forget(vol, loc);
    if (!vol->dir_cache_valid)
        return;
    if (loc->dir == FAT32_DIR_CACHE_NONE) {
        fat32_dir_listing_drop(vol);
        return;
    }
    if (loc->dir != vol->dir_cached_cluster)
        return;
    if (loc->ordinal == FAT32_DIR_ORDINAL_UNKNOWN) {
        fat32_dir_listing_drop(vol);
        return;
    }
    w = dir_entry_window(vol, loc);
    if (w < vol->dir_window) {
        if (vol->dir_base != 0)
            vol->dir_base--;
        return;
    }
    if (w > vol->dir_window)
        return;
    for (i = 0; i < vol->dir_file_count; i++) {
        if (vol->dir_files[i].dirent_cluster == loc->cluster &&
            vol->dir_files[i].dirent_offset == loc->byte_offset)
            break;
    }
    if (i == vol->dir_file_count)
        return;
    for (; i + 1u < vol->dir_file_count; i++)
        vol->dir_files[i] = vol->dir_files[i + 1u];
    vol->dir_file_count--;
}

int fat32_dir_remove_short(struct fat32_volume *vol, const struct fat32_dirent_loc *loc)
{
    struct fat32_dir_entry dead = loc->de;
    int rc;

    dead.name[0] = 0xE5;
    if (dir_mark_deleted(vol, loc->cluster, loc->byte_offset) != 0)
        return FAT32_ENTRY_UNKNOWN;     /* its sector cannot be read: nothing says what is there */
    rc = fat32_dir_flush_loc(vol, loc, &loc->de, &dead);
    if (rc != FAT32_ENTRY_LANDED)
        fat32_dir_put_back(vol, loc);   /* the next flush decides it, not this caller's */
    return rc;
}

void fat32_dir_remove_run(struct fat32_volume *vol, const struct fat32_dirent_loc *loc)
{
    /* Slots gone before their short entry would leave the file a bare 8.3 alias, which beside its
     * other name in a cut rename is the one a repair may keep. Not durable: they stay, for no file. */
    if (loc->run_entries > 1u && (!dir_run_split(loc) || fat32_device_order(vol) == 0)) {
        (void)dir_mark_run_deleted(vol, loc);
        (void)scache_flush(vol);        /* slots with no file: nothing waits for them */
    }
    dir_listing_forget(vol, loc);
}

int fat32_dir_remove_entries(struct fat32_volume *vol,
                             const struct fat32_dirent_loc *loc)
{
    int rc = fat32_dir_remove_short(vol, loc);

    if (rc == FAT32_ENTRY_LANDED)
        fat32_dir_remove_run(vol, loc);
    return rc;
}

/* 1 when a long-name slot of `loc` or its short entry is still owed after another try, or its run
 * cannot be followed. A file goes by its whole run: a change that leaves some of it in place
 * and reports success needs all of it on the device. */
int fat32_dir_run_still_owed(struct fat32_volume *vol, const struct fat32_dirent_loc *loc)
{
    uint32_t cluster = loc->run_cluster;
    uint32_t byte = loc->run_offset;
    uint32_t left = loc->run_entries;   /* its slots and, right after them, its short entry */

    for (;;) {
        const uint32_t room = (512u - byte % 512u) / 32u, n = left < room ? left : room;

        if (scache_entries_still_owed(vol, cluster_to_sector(vol, cluster) + byte / 512u, byte % 512u, n))
            return 1;
        left -= n;
        if (left == 0)
            return 0;
        byte += (n - 1u) * 32u;
        if (dir_cursor_next(vol, &cluster, &byte) != 0)
            return 1;
    }
}

int fat32_dir_drop_long_name(struct fat32_volume *vol,
                             const struct fat32_dirent_loc *loc)
{
    int rc = 0;

    if (dir_mark_run_deleted(vol, loc) != 0 || scache_flush(vol) != 0) {
        /* Some of that may have landed: the slots go back on the device now. A flush that
         * fails again leaves them in the cache for the next one; until it, a power loss
         * could leave the file whole under its 8.3 name alone. Also when only some of them could
         * be put back: a failure is this rename's to report, not the next caller's. */
        int back = dir_mark_run_live(vol, loc);
        int stored = scache_flush(vol);

        if (back != 0 || stored != 0)
            klog(LOG_WARN, "fat32", "rename: long name not confirmed put back; the next flush retries");
        rc = -1;
    }
    /* The entry is listed under its short name now: its directory's listing
     * and index go, and only its directory's. */
    if (loc->dir != FAT32_DIR_CACHE_NONE)
        fat32_dir_names_changed(vol, loc->dir);
    else
        fat32_dir_cache_invalidate(vol);
    return rc;
}

/* Undo a publish that never reached the device: the entries go from the cache with
 * no flush deciding it, so every later lookup sees them gone. The device has no entry
 * there either, so a sector that goes on failing is let go here. */
int fat32_dir_discard_entries(struct fat32_volume *vol,
                              const struct fat32_dirent_loc *loc)
{
    if (fat32_dir_hide_entry(vol, loc) != 0)
        return -1;
    (void)dir_mark_run_deleted(vol, loc);
    (void)scache_flush(vol);
    return 0;
}

int fat32_dir_hide_entry(struct fat32_volume *vol,
                         const struct fat32_dirent_loc *loc)
{
    if (dir_mark_deleted(vol, loc->cluster, loc->byte_offset) != 0)
        return -1;
    if (loc->dir != FAT32_DIR_CACHE_NONE)
        fat32_dir_names_changed(vol, loc->dir);
    else
        fat32_dir_cache_invalidate(vol);
    return 0;
}

/* ---- Directory entry manipulation ---- */

int fat32_find_free_dir_slot(struct fat32_volume *vol,
                              uint32_t dir_cluster,
                              uint32_t *out_sector,
                              uint32_t *out_offset,
                              uint32_t *out_cluster)
{
    return fat32_find_free_dir_slots(vol, dir_cluster, 1u, out_sector,
                                     out_offset, out_cluster);
}

int fat32_write_dir_entry(struct fat32_volume *vol, uint32_t sector,
                           uint32_t offset,
                           const struct fat32_dir_entry *entry)
{
    uint8_t buf[512];
    uint32_t i;
    const uint8_t *src = (const uint8_t *)entry;

    if (fat32_read_sector(vol, sector, buf) != 0)
        return -1;

    for (i = 0; i < 32; i++)
        buf[offset + i] = src[i];

    return fat32_write_dir_sector(vol, sector, buf);
}

/* ---- Directory reading with LFN support ---- */

#define SIP_ROTL(x, b) (((x) << (b)) | ((x) >> (64 - (b))))

static void sip_round(uint64_t v[4])
{
    v[0] += v[1]; v[1] = SIP_ROTL(v[1], 13); v[1] ^= v[0]; v[0] = SIP_ROTL(v[0], 32);
    v[2] += v[3]; v[3] = SIP_ROTL(v[3], 16); v[3] ^= v[2];
    v[0] += v[3]; v[3] = SIP_ROTL(v[3], 21); v[3] ^= v[0];
    v[2] += v[1]; v[1] = SIP_ROTL(v[1], 17); v[1] ^= v[2]; v[2] = SIP_ROTL(v[2], 32);
}

/* The index's hash of a name, over the characters fat32_strcasecmp compares (a
 * character past ASCII as the four bytes of its number): SipHash-1-3 under the
 * volume's secret key, its halves folded together. A name chosen to collide
 * with another (a hostile disk, an untrusted creator) cannot be found without
 * the key, so a lookup reads the one window its name is in, not every window. */
static uint32_t dir_name_hash(struct fat32_volume *vol, const char *name)
{
    uint64_t v[4], m = 0, len = 0, h;
    uint32_t c;

    if (!vol->dir_hash_keyed) {
        vol->dir_hash_key[0] = csprng_u64();
        vol->dir_hash_key[1] = csprng_u64();
        vol->dir_hash_keyed = 1;
    }
    v[0] = vol->dir_hash_key[0] ^ 0x736f6d6570736575ull;
    v[1] = vol->dir_hash_key[1] ^ 0x646f72616e646f6dull;
    v[2] = vol->dir_hash_key[0] ^ 0x6c7967656e657261ull;
    v[3] = vol->dir_hash_key[1] ^ 0x7465646279746573ull;
    while (nls_utf8_fold_next(&name, &c) > 0) {
        int bytes = c < 0x80u ? 1 : 4;

        for (; bytes > 0; bytes--, c >>= 8, len++) {
            m |= (uint64_t)(c & 0xffu) << (8u * (len & 7u));
            if ((len & 7u) == 7u) {
                v[3] ^= m;
                sip_round(v);
                v[0] ^= m;
                m = 0;
            }
        }
    }
    m |= len << 56;
    v[3] ^= m;
    sip_round(v);
    v[0] ^= m;
    v[2] ^= 0xffu;
    sip_round(v);
    sip_round(v);
    sip_round(v);
    h = v[0] ^ v[1] ^ v[2] ^ v[3];
    return (uint32_t)(h ^ (h >> 32));
}

/* Where window `w`'s fill starts (w up to FAT32_DIR_INDEX_WINDOWS). */
static struct fat32_dir_at *dir_ix_at(struct fat32_dir_index *ix, uint32_t w)
{
    return &ix->at_page[w / FAT32_DIR_AT_PER_PAGE][w % FAT32_DIR_AT_PER_PAGE];
}

/* Window `w`'s name hashes. Its page exists once the window is indexed
 * (dir_index_room). */
static struct fat32_dir_hashes *dir_ix_hash(struct fat32_dir_index *ix, uint32_t w)
{
    return &ix->hash_page[w / FAT32_DIR_HASH_WINDOWS][w % FAT32_DIR_HASH_WINDOWS];
}

/* Make room for the hashes of the first window not indexed yet: 1, or 0 when no
 * memory was free. */
static int dir_index_room(struct fat32_dir_index *ix)
{
    struct fat32_dir_hashes **page = &ix->hash_page[ix->windows / FAT32_DIR_HASH_WINDOWS];

    if (!*page)
        *page = (struct fat32_dir_hashes *)pmm_alloc_run(1u);
    return *page != 0;
}

/* The hashes of the listing's slot `n`: its name, and its 8.3 name. */
static void dir_ix_hash_slot(struct fat32_volume *vol, struct fat32_dir_index *ix, uint32_t w, uint32_t n)
{
    char alias[FAT32_SFN_STR];

    fat32_short_name_to_str(vol->dir_files[n].sfn, alias);
    dir_ix_hash(ix, w)->name[n] = dir_name_hash(vol, vol->dir_files[n].node.name);
    dir_ix_hash(ix, w)->alias[n] = dir_name_hash(vol, alias);
}

static void dir_index_free(struct fat32_dir_index *ix)
{
    uint32_t i;

    for (i = 0; i < FAT32_DIR_AT_PAGES; i++)
        if (ix->at_page[i])
            pmm_free_run(ix->at_page[i], 1u);
    for (i = 0; i < FAT32_DIR_HASH_PAGES; i++)
        if (ix->hash_page[i])
            pmm_free_run(ix->hash_page[i], 1u);
    kfree(ix);
}

/* A new index, every page its own: NULL when memory ran out. The pages of hashes
 * after the first come as windows are indexed. */
static struct fat32_dir_index *dir_index_alloc(void)
{
    struct fat32_dir_index *ix = (struct fat32_dir_index *)kmalloc(sizeof(*ix));
    uint32_t i;

    if (!ix)
        return ix;
    __builtin_memset(ix, 0, sizeof(*ix));
    ix->dir = FAT32_DIR_CACHE_NONE;
    for (i = 0; i < FAT32_DIR_AT_PAGES; i++) {
        ix->at_page[i] = (struct fat32_dir_at *)pmm_alloc_run(1u);
        if (!ix->at_page[i])
            goto fail;
    }
    if (!dir_index_room(ix))
        goto fail;
    return ix;
fail:
    dir_index_free(ix);
    return (struct fat32_dir_index *)0;
}

/* Start the index over for directory `dir`: nothing indexed, the first
 * window at the directory's first entry. */
static void dir_index_reset(struct fat32_dir_index *ix, uint32_t dir)
{
    struct fat32_chain_walk walk = FAT32_CHAIN_WALK_INIT;
    struct fat32_dir_at *at0 = dir_ix_at(ix, 0);

    ix->dir = dir;
    ix->windows = 0;
    ix->complete = 0;
    at0->cluster = dir;
    at0->offset = 0;
    at0->walk = walk;
}

/* The index of directory `dir`, or NULL when none is kept. */
static struct fat32_dir_index *dir_index_of(struct fat32_volume *vol, uint32_t dir)
{
    uint32_t i;

    for (i = 0; i < FAT32_DIR_INDEXES; i++) {
        if (vol->dir_index[i] && vol->dir_index[i]->dir == dir)
            return vol->dir_index[i];
    }
    return (struct fat32_dir_index *)0;
}

/* The listing position of the first name of window w: the live names of the
 * windows before it. */
static uint32_t dir_index_base(const struct fat32_dir_index *ix, uint32_t w)
{
    uint32_t base = 0, k;

    for (k = 0; k < w; k++)
        base += ix->live[k];
    return base;
}

/* The window that holds the short entry at `loc`: windows are fixed stretches
 * of the directory's chain, so a place in the chain names its window. */
static uint32_t dir_entry_window(const struct fat32_volume *vol, const struct fat32_dirent_loc *loc)
{
    uint64_t pos = (uint64_t)loc->ordinal * vol->bpb.sectors_per_cluster * 512u + loc->byte_offset;

    return (uint32_t)(pos / FAT32_DIR_WINDOW_BYTES);
}

/* The entry at `loc` was deleted: its window in the directory's index holds
 * one live name fewer. A window not yet indexed counts its names when it is.
 * An entry reached without its directory (fsck's repair) leaves no window's
 * count known, so every index goes; one whose directory is known but not its
 * place in the chain (a publish undone) takes only that directory's index. */
static void dir_index_forget(struct fat32_volume *vol, const struct fat32_dirent_loc *loc)
{
    struct fat32_dir_index *ix;
    uint32_t w, i;

    if (loc->dir == FAT32_DIR_CACHE_NONE) {
        for (i = 0; i < FAT32_DIR_INDEXES; i++) {
            if (vol->dir_index[i])
                vol->dir_index[i]->dir = FAT32_DIR_CACHE_NONE;
        }
        return;
    }
    ix = dir_index_of(vol, loc->dir);
    if (!ix)
        return;
    if (loc->ordinal == FAT32_DIR_ORDINAL_UNKNOWN) {
        ix->dir = FAT32_DIR_CACHE_NONE;
        return;
    }
    w = dir_entry_window(vol, loc);
    if (w < ix->windows && ix->live[w] != 0)
        ix->live[w]--;
}

/* Fill the listing with the names of window `window` of directory
 * `dir_cluster`: the names whose short entries lie in the window's stretch of
 * the chain, read from byte `offset` of its cluster `cluster` on (the window's
 * start, or the start of a long-name run that crosses into it). A window holds
 * FAT32_MAX_DIR_ENTRIES entries, so its names always fit, and a stretch of
 * deleted entries costs one window's read, never a walk of the directory to
 * collect names. At the window's end the continuation is kept (dir_more set);
 * at the directory's end dir_more is clear. When the window is the first one
 * the directory's index has not counted, it is indexed. `walk` guards the
 * chain from the directory's first cluster; a cluster entered part way was
 * visited by the fill that stopped in it. 0, or -1 when no buffer was free or
 * a cluster of the chain could not be read: then the cache holds no listing,
 * so the next lookup reads the directory again instead of trusting a partial
 * fill. */
static int dir_fill(struct fat32_volume *vol, uint32_t dir_cluster, uint32_t cluster,
                    uint32_t offset, struct fat32_chain_walk walk, uint32_t window, int same_dir)
{
    int rc = 0;
    uint32_t bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    uint64_t floor = (uint64_t)window * FAT32_DIR_WINDOW_BYTES;
    uint64_t ceil = floor + FAT32_DIR_WINDOW_BYTES, pos, cand_pos = 0;
    uint8_t *cluster_buf = (uint8_t *)0;
    uint32_t i = 0;
    fat32_lfn_run_t run;
    struct fat32_dir_index *ix = dir_index_of(vol, dir_cluster);
    int indexing, cand_ok = 0;
    uint32_t cand_cluster = 0, cand_offset = 0;
    struct fat32_chain_walk walk_pre = walk, cand_walk = walk;

    vol->dir_cache_valid = 0;
    vol->dir_window = window;
    indexing = ix && !ix->complete && ix->windows == window &&
               window < FAT32_DIR_INDEX_WINDOWS && dir_index_room(ix);
    cluster_buf = (uint8_t *)kmalloc(bytes_per_cluster);
    if (!cluster_buf) {
        rc = -1;
        goto done;
    }
    fat32_lfn_run_reset(&run);
    /* An entry is never split across clusters: a fill that stopped after the
     * last entry of a cluster resumes at the next one. */
    if (offset >= bytes_per_cluster) {
        if (fat32_next_cluster_checked(vol, cluster, &cluster) != 0) {
            rc = -1;
            goto done;
        }
        offset = 0;
    }

    while (cluster < FAT32_EOC && cluster != FAT32_FREE) {
        uint32_t sector;

        walk_pre = walk;
        if (offset == 0) {
            /* The walk has visited the clusters before this one. */
            pos = (uint64_t)walk.steps * bytes_per_cluster;
            if (pos >= ceil) {
                i = 0;
                goto window_end;
            }
            if (fat32_chain_visit(vol, cluster, &walk) != 0) {
                rc = -1;      /* a cyclic or out-of-range chain fails the listing */
                goto done;
            }
        }
        /* Only the sectors the window reaches: a cluster larger than a
         * window is read a window at a time, never whole per window. */
        {
            uint64_t cluster_pos = (uint64_t)(walk.steps - 1u) * bytes_per_cluster;
            uint32_t last = bytes_per_cluster;
            uint32_t first_sector = offset / 512u, end_sector;

            if (ceil - cluster_pos < last)
                last = (uint32_t)(ceil - cluster_pos);
            end_sector = (last + 511u) / 512u;
            sector = cluster_to_sector(vol, cluster) + first_sector;
            if (end_sector > first_sector &&
                fat32_read_dir_sectors(vol, sector, end_sector - first_sector,
                                         cluster_buf + first_sector * 512u) != 0) {
                rc = -1;
                goto done;
            }
        }

        for (i = offset; i < bytes_per_cluster; i += 32) {
            struct fat32_dir_entry *de;
            struct fat32_file *f;
            char name[FAT32_MAX_NAME];
            uint32_t fc;
            int kind;

            pos = (uint64_t)(walk.steps - 1u) * bytes_per_cluster + i;
            if (pos >= ceil)
                goto window_end;
            de = (struct fat32_dir_entry *)&cluster_buf[i];

            kind = fat32_dirent_step(&run.slots, de);
            if (kind == FAT32_DE_END)
                goto end;

            if (kind == FAT32_DE_SLOT) {
                const struct fat32_lfn_entry *lfn = (const struct fat32_lfn_entry *)&cluster_buf[i];

                /* A run's last slot comes first on disk: where its name
                 * starts, should the window end inside the run. A walk
                 * resumed at a cluster's first entry has not visited it. */
                if (lfn->seq & LFN_LAST_ENTRY) {
                    cand_ok = 1;
                    cand_pos = pos;
                    cand_cluster = cluster;
                    cand_offset = i;
                    cand_walk = (i == 0) ? walk_pre : walk;
                }
                fat32_lfn_run_feed(&run, lfn);
                continue;
            }

            cand_ok = 0;
            if (kind != FAT32_DE_FILE)
                continue;
            (void)fat32_dirent_name(&run, de, name);
            if (pos < floor)
                continue;     /* the window before holds it: its run crossed in */
            if (vol->dir_file_count >= FAT32_MAX_DIR_ENTRIES) {
                rc = -1;      /* a window holds no more entries than the listing */
                goto done;
            }

            fc = ((uint32_t)de->first_cluster_hi << 16)
               | (uint32_t)de->first_cluster_lo;

            f = &vol->dir_files[vol->dir_file_count];
            /* Slot identity can change on rebuild: reset the per-open
             * bookkeeping unless this is the SAME directory and the slot
             * is being refilled by the SAME on-disk file (SFN match) --
             * then a live handle's state survives the refresh. Stale
             * state from a DIFFERENT previous occupant gave phantom
             * "file is still open" unlink failures (2026-06-12); open
             * handles whose slot gets reassigned to another file remain
             * a tracked node-lifetime gap (storage domain). */
            {
                int same_file = same_dir;
                int sk;
                if (same_file) {
                    for (sk = 0; sk < 11; sk++) {
                        if (f->sfn[sk] != de->name[sk]) {
                            same_file = 0;
                            break;
                        }
                    }
                }
                if (!same_file) {
                    uint32_t hk;
                    uint8_t *hb = (uint8_t *)f->node.open_handles;
                    f->node.ref_count = 0;
                    f->node.delete_on_close = 0;
                    f->node.delete_disposition = 0;
                    f->node.flags = 0;
                    f->node.oplock_level = 0;
                    f->node.oplock_owner = 0;
                    for (hk = 0; hk < sizeof(f->node.open_handles); hk++)
                        hb[hk] = 0;
                }
            }
            fat32_strcpy(f->node.name, name, VFS_MAX_NAME);
            f->node.type = (de->attr & FAT32_ATTR_DIRECTORY)
                           ? VFS_DIRECTORY : VFS_FILE;
            f->node.inode = fc;
            f->node.size = de->file_size;
            f->first_cluster = fc;
            f->file_size = de->file_size;
            f->dirent_cluster = cluster;
            f->dirent_offset = i;
            f->volume = vol;
            /* Cache the on-disk SFN for downstream truncate/unlink
             * matching (collision suffix is part of the on-disk name
             * but not produced by the short-name generator). */
            {
                int sk;
                for (sk = 0; sk < 11; sk++)
                    f->sfn[sk] = de->name[sk];
            }

            if (indexing)
                dir_ix_hash_slot(vol, ix, window, vol->dir_file_count);
            vol->dir_file_count++;
        }
        offset = 0;

        /* An unreadable FAT is a failed listing, never its end: a partial
         * listing cached as whole would hide every later entry. */
        if (fat32_next_cluster_checked(vol, cluster, &cluster) != 0) {
            rc = -1;
            goto done;
        }
    }

    goto end;

window_end:
    /* The next window is read from its start, or from the start of a
     * long-name run that crosses into it (a run is at most 20 entries; a
     * longer stretch of long-name slots names nothing to keep). */
    if (cand_ok && ceil - cand_pos <= 20u * 32u) {
        vol->dir_cont_cluster = cand_cluster;
        vol->dir_cont_offset = cand_offset;
        vol->dir_cont_walk = cand_walk;
    } else {
        vol->dir_cont_cluster = cluster;
        vol->dir_cont_offset = i;
        vol->dir_cont_walk = (i == 0) ? walk_pre : walk;
    }
    vol->dir_more = 1;
    if (indexing) {
        ix->live[window] = (uint8_t)vol->dir_file_count;
        ix->hashed[window] = (uint8_t)vol->dir_file_count;
        ix->windows++;
        dir_ix_at(ix, ix->windows)->cluster = vol->dir_cont_cluster;
        dir_ix_at(ix, ix->windows)->offset = vol->dir_cont_offset;
        dir_ix_at(ix, ix->windows)->walk = vol->dir_cont_walk;
    }
    goto done;

end:
    vol->dir_more = 0;
    if (indexing) {
        ix->live[window] = (uint8_t)vol->dir_file_count;
        ix->hashed[window] = (uint8_t)vol->dir_file_count;
        ix->windows++;
        ix->complete = 1;
    }
done:
    if (cluster_buf)
        kfree(cluster_buf);
    if (rc != 0) {
        vol->dir_file_count = 0;
        vol->dir_base = 0;
        vol->dir_base_known = 1;
        vol->dir_window = 0;
        vol->dir_more = 0;
        vol->dir_cached_cluster = FAT32_DIR_CACHE_NONE;
    } else {
        vol->dir_cached_cluster = dir_cluster;
        vol->dir_cache_valid = 1;
        vol->dir_listings_built++;
    }
    return rc;
}

/* Fill the volume's directory cache with the first window of the directory
 * at `cluster`: 0, or -1 (dir_fill). */
int fat32_read_dir(struct fat32_volume *vol, uint32_t cluster)
{
    struct fat32_chain_walk walk = FAT32_CHAIN_WALK_INIT;
    /* Same-directory refresh? Slots refilled by the SAME on-disk file
     * (matching SFN) keep their live open state in dir_fill. */
    int same_dir = (vol->dir_cached_cluster == cluster);

    vol->dir_file_count = 0;
    vol->dir_base = 0;
    vol->dir_base_known = 1;
    vol->dir_more = 0;
    return dir_fill(vol, cluster, cluster, 0, walk, 0, same_dir);
}

/* Replace the listing with the next window: 0, or -1 (dir_fill). */
static int dir_slide(struct fat32_volume *vol)
{
    vol->dir_base += vol->dir_file_count;
    vol->dir_file_count = 0;
    return dir_fill(vol, vol->dir_cached_cluster, vol->dir_cont_cluster,
                    vol->dir_cont_offset, vol->dir_cont_walk, vol->dir_window + 1u, 1);
}

/* Fill the listing with window `w` of the directory `ix` indexes: 0, or -1. */
static int dir_window_fill(struct fat32_volume *vol, struct fat32_dir_index *ix, uint32_t w)
{
    int same_dir = (vol->dir_cached_cluster == ix->dir);
    const struct fat32_dir_at *at = dir_ix_at(ix, w);

    vol->dir_file_count = 0;
    vol->dir_base = dir_index_base(ix, w);
    vol->dir_base_known = 1;
    vol->dir_more = 0;
    return dir_fill(vol, ix->dir, at->cluster, at->offset, at->walk, w, same_dir);
}

static struct fat32_dir_index *dir_index_get(struct fat32_volume *vol, uint32_t dir);

/* Give an index up: no memory was free to carry it further. */
static void dir_index_drop(struct fat32_volume *vol, struct fat32_dir_index *ix)
{
    uint32_t i;

    for (i = 0; i < FAT32_DIR_INDEXES; i++)
        if (vol->dir_index[i] == ix)
            vol->dir_index[i] = (struct fat32_dir_index *)0;
    dir_index_free(ix);
}

/* A new index of the listed directory takes the listing of its first window
 * as that window, instead of reading it again: its names are indexed and its
 * continuation is where the second window is read from. */
static void dir_index_adopt(struct fat32_volume *vol, struct fat32_dir_index *ix)
{
    uint32_t i;

    if (ix->windows != 0 || !vol->dir_cache_valid || vol->dir_cached_cluster != ix->dir ||
        !vol->dir_base_known || vol->dir_window != 0)
        return;
    for (i = 0; i < vol->dir_file_count; i++)
        dir_ix_hash_slot(vol, ix, 0, i);
    ix->live[0] = (uint8_t)vol->dir_file_count;
    ix->hashed[0] = (uint8_t)vol->dir_file_count;
    ix->windows = 1;
    if (!vol->dir_more) {
        ix->complete = 1;
        return;
    }
    dir_ix_at(ix, 1)->cluster = vol->dir_cont_cluster;
    dir_ix_at(ix, 1)->offset = vol->dir_cont_offset;
    dir_ix_at(ix, 1)->walk = vol->dir_cont_walk;
}

/* Bring the listing of `dir_cluster` to the window holding its index-th
 * entry: 0 with *slot set, 1 when the directory has no such entry, -1 when it
 * could not be read. A directory longer than one window gets an index, so a
 * reader that comes back after another directory was listed reads only the
 * window it needs, and windows of deleted entries are passed by their count;
 * with no memory for an index a reader goes through the windows in order. An
 * index is started at the first window only: started later it would read every
 * window before the listed one again, at each window while memory stays short. */
int fat32_dir_listing_at(struct fat32_volume *vol, uint32_t dir_cluster, uint32_t index,
                         struct fat32_file **slot)
{
    int listed = vol->dir_cache_valid && vol->dir_cached_cluster == dir_cluster &&
                 vol->dir_base_known;
    struct fat32_dir_index *ix = dir_index_of(vol, dir_cluster);
    uint32_t w, base = 0;

    if (listed && index >= vol->dir_base && index - vol->dir_base < vol->dir_file_count) {
        *slot = &vol->dir_files[index - vol->dir_base];
        return 0;
    }
    if (!ix) {
        if (!listed || index < vol->dir_base) {
            if (fat32_read_dir(vol, dir_cluster) != 0)
                return -1;
            listed = 1;
        }
        if (index >= vol->dir_base && index - vol->dir_base < vol->dir_file_count) {
            *slot = &vol->dir_files[index - vol->dir_base];
            return 0;
        }
        if (!vol->dir_more)
            return 1;
        if (vol->dir_window == 0)
            ix = dir_index_get(vol, dir_cluster);
        if (ix)
            dir_index_adopt(vol, ix);
    }
    if (ix) {
        ix->used = ++vol->dir_index_tick;
        for (w = 0; w < ix->windows; w++) {
            if (index - base < ix->live[w])
                break;
            base += ix->live[w];
        }
        if (w < ix->windows) {
            if (!(listed && vol->dir_window == w) && dir_window_fill(vol, ix, w) != 0)
                return -1;
            if (index - vol->dir_base >= vol->dir_file_count)
                return -1;    /* the count and the window disagree */
            *slot = &vol->dir_files[index - vol->dir_base];
            return 0;
        }
        if (ix->complete)
            return 1;
        /* Past what the index counts: read on from its first window not
         * counted, counting each. */
        while (ix->windows < FAT32_DIR_INDEX_WINDOWS) {
            if (!dir_index_room(ix)) {
                dir_index_drop(vol, ix);
                break;
            }
            w = ix->windows;
            if (dir_window_fill(vol, ix, w) != 0 || ix->windows == w)
                return -1;
            if (index - vol->dir_base < vol->dir_file_count) {
                *slot = &vol->dir_files[index - vol->dir_base];
                return 0;
            }
            if (ix->complete)
                return 1;
        }
    }
    /* No index: the windows in order from the listing, or the first. */
    if (!vol->dir_cache_valid || vol->dir_cached_cluster != dir_cluster ||
        !vol->dir_base_known || index < vol->dir_base) {
        if (fat32_read_dir(vol, dir_cluster) != 0)
            return -1;
    }
    while (index - vol->dir_base >= vol->dir_file_count) {
        if (!vol->dir_more)
            return 1;
        if (dir_slide(vol) != 0)
            return -1;
    }
    *slot = &vol->dir_files[index - vol->dir_base];
    return 0;
}

/* The first listed entry that goes by `name`, or (`alias`) whose 8.3 name it is:
 * NULL when none does. */
static struct fat32_file *dir_listing_search(struct fat32_volume *vol, const char *name, int alias)
{
    char shown[FAT32_SFN_STR];
    uint32_t i;

    for (i = 0; i < vol->dir_file_count; i++) {
        struct fat32_file *f = &vol->dir_files[i];

        if (alias)
            fat32_short_name_to_str(f->sfn, shown);
        if (fat32_strcasecmp(alias ? shown : f->node.name, name))
            return f;
    }
    return (struct fat32_file *)0;
}

/* The index of directory `dir`, made on first need in a free place or the
 * one used least recently: NULL when no memory was free for it. */
static struct fat32_dir_index *dir_index_get(struct fat32_volume *vol, uint32_t dir)
{
    struct fat32_dir_index *ix = dir_index_of(vol, dir);
    uint32_t i, pick = FAT32_DIR_INDEXES;

    if (!ix) {
        for (i = 0; i < FAT32_DIR_INDEXES; i++) {
            if (!vol->dir_index[i] || vol->dir_index[i]->dir == FAT32_DIR_CACHE_NONE) {
                pick = i;
                break;
            }
            if (pick == FAT32_DIR_INDEXES || vol->dir_index[i]->used < vol->dir_index[pick]->used)
                pick = i;
        }
        if (!vol->dir_index[pick])
            vol->dir_index[pick] = dir_index_alloc();
        ix = vol->dir_index[pick];
        if (!ix)
            return ix;
        dir_index_reset(ix, dir);
    }
    ix->used = ++vol->dir_index_tick;
    return ix;
}

void fat32_dir_index_release(struct fat32_volume *vol)
{
    uint32_t i;

    for (i = 0; i < FAT32_DIR_INDEXES; i++) {
        if (vol->dir_index[i])
            dir_index_free(vol->dir_index[i]);
        vol->dir_index[i] = (struct fat32_dir_index *)0;
    }
}

/* The window of the index that holds `name` (or the 8.3 name `name`), brought into the
 * listing: 1 with *slot set, 0 when no indexed window does, -1 when one could not be
 * read. Windows are taken in the directory's order and read only where a hash matches. */
static int dir_index_search(struct fat32_volume *vol, struct fat32_dir_index *ix, const char *name,
                            uint32_t h, int alias, struct fat32_file **slot)
{
    uint32_t n, w;

    for (w = 0; w < ix->windows; w++) {
        const uint32_t *hw = alias ? dir_ix_hash(ix, w)->alias : dir_ix_hash(ix, w)->name;

        if (ix->live[w] == 0)
            continue;
        for (n = 0; n < ix->hashed[w] && hw[n] != h; n++)
            ;
        if (n == ix->hashed[w])
            continue;
        if (!(vol->dir_cache_valid && vol->dir_cached_cluster == ix->dir && vol->dir_window == w) &&
            dir_window_fill(vol, ix, w) != 0)
            return -1;
        *slot = dir_listing_search(vol, name, alias);
        if (*slot)
            return 1;
    }
    return 0;
}

/* The directory read in order, for one with no index or past what its index `ix` holds: the
 * first entry that goes by `name`, else the first whose 8.3 name it is. The caller has found
 * no entry that goes by `name` in the index, so its windows are not read again for one; with
 * no index the first window is the one listed, and the search goes on from it. */
static struct fat32_file *dir_walk_search(struct fat32_volume *vol, uint32_t dir_cluster, const char *name,
                                          struct fat32_dir_index *ix)
{
    struct fat32_chain_walk first = FAT32_CHAIN_WALK_INIT;
    struct fat32_dir_at at, alias_at = { 0 };   /* where the listed window starts, and the alias's */
    uint32_t alias_window = 0, alias_base = 0;
    int alias_seen = 0;
    struct fat32_file *slot;

    at.cluster = dir_cluster;
    at.offset = 0;
    at.walk = first;
    if (ix) {
        alias_seen = dir_index_search(vol, ix, name, dir_name_hash(vol, name), 1, &slot);
        if (alias_seen < 0)
            return (struct fat32_file *)0;
        if (alias_seen) {
            alias_window = vol->dir_window;
            alias_base = vol->dir_base;
            alias_at = *dir_ix_at(ix, alias_window);
        }
        at = *dir_ix_at(ix, ix->windows);
        if (dir_window_fill(vol, ix, ix->windows) != 0)
            return (struct fat32_file *)0;
    }
    for (;;) {
        slot = dir_listing_search(vol, name, 0);
        if (slot)
            return slot;
        if (!alias_seen && dir_listing_search(vol, name, 1)) {
            alias_seen = 1;
            alias_window = vol->dir_window;
            alias_base = vol->dir_base;
            alias_at = at;
        }
        if (!vol->dir_more)
            break;
        at.cluster = vol->dir_cont_cluster;
        at.offset = vol->dir_cont_offset;
        at.walk = vol->dir_cont_walk;
        if (dir_slide(vol) != 0)
            return (struct fat32_file *)0;
    }
    if (!alias_seen)
        return (struct fat32_file *)0;
    if (vol->dir_window != alias_window) {
        vol->dir_base = alias_base;
        vol->dir_file_count = 0;
        vol->dir_more = 0;
        if (dir_fill(vol, dir_cluster, alias_at.cluster, alias_at.offset, alias_at.walk, alias_window, 1) != 0)
            return (struct fat32_file *)0;
    }
    return dir_listing_search(vol, name, 1);
}

/* The listing slot of `name` in `dir_cluster`, by the rule fat32_dir_lookup applies:
 * the first entry in the directory that goes by it, and only when none does the first
 * whose 8.3 name it is. Which windows happen to be listed or indexed never decides
 * between two entries. A directory longer than one window is searched through its
 * index: a lookup in order, back and forth, between directories, or of a missing name
 * reads only the windows that can hold it. NULL when the directory has no such name
 * or could not be read. */
struct fat32_file *fat32_dir_listing_find(struct fat32_volume *vol, uint32_t dir_cluster,
                                          const char *name)
{
    struct fat32_dir_index *ix = dir_index_of(vol, dir_cluster);
    int first_listed = vol->dir_cache_valid && vol->dir_cached_cluster == dir_cluster &&
                       vol->dir_window == 0;
    struct fat32_file *slot = (struct fat32_file *)0;
    uint32_t h;
    int found;

    if (dir_name_too_long(name))
        return slot;
    if (!first_listed && !ix) {
        if (fat32_read_dir(vol, dir_cluster) != 0)
            return slot;
        first_listed = 1;
    }
    if (first_listed) {
        slot = dir_listing_search(vol, name, 0);
        if (slot)
            return slot;
        if (!vol->dir_more)       /* the listing is the whole directory */
            return dir_listing_search(vol, name, 1);
    }

    if (!ix) {
        ix = dir_index_get(vol, dir_cluster);
        if (ix)
            dir_index_adopt(vol, ix);
    } else {
        ix->used = ++vol->dir_index_tick;
    }
    if (!ix)
        return dir_walk_search(vol, dir_cluster, name, ix);

    h = dir_name_hash(vol, name);
    found = dir_index_search(vol, ix, name, h, 0, &slot);
    if (found != 0)
        return found > 0 ? slot : (struct fat32_file *)0;
    while (!ix->complete && ix->windows < FAT32_DIR_INDEX_WINDOWS) {
        uint32_t w = ix->windows;

        /* Short of memory the index keeps what it holds, and the rest is read in order. */
        if (!dir_index_room(ix))
            break;
        if (dir_window_fill(vol, ix, w) != 0 || ix->windows == w)
            return (struct fat32_file *)0;
        slot = dir_listing_search(vol, name, 0);
        if (slot)
            return slot;
    }
    /* A directory longer than FAT allows (made elsewhere; this driver stops one at the
     * limit) goes on past what an index holds. */
    if (!ix->complete)
        return dir_walk_search(vol, dir_cluster, name, ix);
    return dir_index_search(vol, ix, name, h, 1, &slot) > 0 ? slot : (struct fat32_file *)0;
}

/* ---- Helper: update file_size in the on-disk directory entry ---- */

/* The entry at `off` in `buf` is still `f`'s: live, a short entry, the same
 * short name and the same first cluster. */
static int dirent_is_file(const uint8_t *buf, uint32_t off, const struct fat32_file *f)
{
    const struct fat32_dir_entry *de = (const struct fat32_dir_entry *)&buf[off];
    uint32_t fc = ((uint32_t)de->first_cluster_hi << 16) | (uint32_t)de->first_cluster_lo;
    int k;

    if (fat32_dirent_kind(de) != FAT32_DE_FILE || fc != f->first_cluster)
        return 0;
    for (k = 0; k < 11; k++)
        if (de->name[k] != f->sfn[k])
            return 0;
    return 1;
}

/* Find `f`'s own short entry (its short name and first cluster) and read the
 * sector holding it into `buf` (512 bytes), by a walk of the whole directory
 * that accepts only an unambiguous owner. A damaged directory is refused,
 * never resolved to whichever entry comes first: a second live entry with the
 * short name (whatever its cluster: open matches nodes by short name), or
 * another entry naming the file's first cluster (a cross-link, whose chain a
 * replace must not free). 0 found (*sector_out, *off_out set), -1 not found,
 * unreadable or ambiguous. */
/* The FAT sectors an ownership walk has read, kept for the whole walk: a
 * fragmented directory can cycle through any number of FAT sectors, and with
 * every cache slot dirty each re-read would go to the device. The first
 * eight live in one kmalloc'd block; past them a hash over sector numbers and
 * the sectors themselves live in single PMM frames, so fragmented physical
 * memory (no free contiguous run) does not shrink the store. The hash starts
 * at one frame and doubles while the store fills, so the metadata a walk
 * holds grows with what it keeps: with few free frames the store still keeps
 * what they hold, and a growth that cannot finish gives its frames back at
 * once. A directory holds at most 65536 entries (2 MiB), so a legal walk
 * reads at most 4096 distinct FAT sectors; past that bound, or with no frame
 * for a sector, a sector is read into one scratch sector, which a run of
 * clusters sharing its FAT sector reuses. */
#define FAT32_OWN_FAT_SLOTS   8u
#define FAT32_OWN_FAT_MAX     4096u
#define FAT32_OWN_FAT_BPP     512u                      /* uint64 buckets a frame */
#define FAT32_OWN_FAT_HPAGES  (FAT32_OWN_FAT_MAX * 2u / FAT32_OWN_FAT_BPP)  /* at most half full */
#define FAT32_OWN_FAT_PAGES   ((FAT32_OWN_FAT_MAX - FAT32_OWN_FAT_SLOTS + 7u) / 8u)
_Static_assert(FAT32_OWN_FAT_PAGES * sizeof(uint8_t *) <= 4096u, "page table fits one frame");
_Static_assert((FAT32_OWN_FAT_HPAGES & (FAT32_OWN_FAT_HPAGES - 1u)) == 0, "hash doubles to its bound");
_Static_assert(FAT32_OWN_FAT_MAX <= 0xFFFFu + 1u, "a store index fits a bucket's low 16 bits");
struct fat32_own_fat {
    uint8_t *buf;                          /* FAT32_OWN_FAT_SLOTS * 512 bytes */
    uint32_t sector[FAT32_OWN_FAT_SLOTS];
    uint32_t used;                         /* sectors kept, all stores */
    uint64_t *hb[FAT32_OWN_FAT_HPAGES];    /* buckets: (sector + 1) << 16 | index, 0 = empty */
    uint32_t hpages;                       /* frames in hb, a power of two; 0 = not indexed */
    uint8_t **page;                        /* one frame: eight sectors a page */
    uint8_t scratch[512];                  /* a sector read past the bound */
    uint32_t scratch_fs;                   /* its sector + 1, 0 = none */
    uint8_t nomem;                         /* an allocation failed: keep what is held, store no more */
    uint8_t nogrow;                        /* a doubling failed: fill the table to FAT32_OWN_FAT_FULL */
};

/* A table that cannot double keeps taking sectors to three quarters full: a
 * quarter of its buckets stays empty, so every probe still ends at one. */
#define FAT32_OWN_FAT_FULL(nb)  ((nb) / 4u * 3u)

#ifdef KERNEL_TESTS
uint32_t g_fat32_own_test_grow_fail_np;    /* a doubling to this many frames fails; 0 = none */
#endif

static uint64_t *fat32_own_bucket(uint64_t *const *hb, uint32_t h)
{
    return &hb[h / FAT32_OWN_FAT_BPP][h % FAT32_OWN_FAT_BPP];
}

static uint32_t fat32_own_hash(uint32_t fs, uint32_t nb)
{
    return (fs * 2654435761u) & (nb - 1u);
}

/* Put sector `fs`, kept at store index `k`, into a table of `nb` buckets. */
static void fat32_own_put(uint64_t *const *hb, uint32_t nb, uint32_t fs, uint32_t k)
{
    uint32_t h;

    for (h = fat32_own_hash(fs, nb); *fat32_own_bucket(hb, h); h = (h + 1u) & (nb - 1u))
        ;
    *fat32_own_bucket(hb, h) = ((uint64_t)fs + 1u) << 16 | k;
}

static uint8_t *fat32_own_fat_slot(struct fat32_own_fat *of, uint32_t i)
{
    if (i < FAT32_OWN_FAT_SLOTS)
        return of->buf + i * 512u;
    i -= FAT32_OWN_FAT_SLOTS;
    return of->page[i / 8u] + (i % 8u) * 512u;
}

static void fat32_own_free_frames(uint64_t **frames, uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n; i++)
        if (frames[i]) {
            pmm_free_run(frames[i], 1);
            frames[i] = 0;
        }
}

static void fat32_own_fat_free(struct fat32_own_fat *of)
{
    uint32_t i;

    if (of->page) {
        for (i = 0; i < FAT32_OWN_FAT_PAGES; i++)
            if (of->page[i])
                pmm_free_run(of->page[i], 1);
        pmm_free_run(of->page, 1);
    }
    fat32_own_free_frames(of->hb, of->hpages);
    kfree(of->buf);
}

/* Double the hash (or make its first frame) and move every kept sector into
 * it. 0 done; -1 out of frames, with the new frames given back at once and
 * the old table unchanged. */
static int fat32_own_grow(struct fat32_own_fat *of)
{
    uint64_t *nhb[FAT32_OWN_FAT_HPAGES] = { 0 };
    uint32_t np = of->hpages ? of->hpages * 2u : 1u, nb = np * FAT32_OWN_FAT_BPP, i, h;

    if (np > FAT32_OWN_FAT_HPAGES)
        return -1;
#ifdef KERNEL_TESTS
    if (g_fat32_own_test_grow_fail_np == np)
        return -1;
#endif
    for (i = 0; i < np; i++) {
        if (!(nhb[i] = (uint64_t *)pmm_alloc_run(1))) {
            fat32_own_free_frames(nhb, i);
            return -1;
        }
        __builtin_memset(nhb[i], 0, 4096u);
    }
    if (of->hpages) {
        for (h = 0; h < of->hpages * FAT32_OWN_FAT_BPP; h++) {
            uint64_t b = *fat32_own_bucket(of->hb, h);

            if (b)
                fat32_own_put(nhb, nb, (uint32_t)((b >> 16) - 1u), (uint32_t)(b & 0xFFFFu));
        }
        fat32_own_free_frames(of->hb, of->hpages);
    } else {
        for (i = 0; i < FAT32_OWN_FAT_SLOTS; i++)
            fat32_own_put(nhb, nb, of->sector[i], i);
    }
    for (i = 0; i < np; i++)
        of->hb[i] = nhb[i];
    of->hpages = np;
    return 0;
}

static int fat32_own_fat_entry(struct fat32_volume *vol, struct fat32_own_fat *of,
                               uint32_t cluster, uint32_t *out)
{
    uint32_t fs = vol->bpb.first_fat_sector + (cluster * 4u) / 512u, i, h;
    uint8_t *slot = 0;

    if (of->hpages) {
        uint32_t nb = of->hpages * FAT32_OWN_FAT_BPP;

        for (h = fat32_own_hash(fs, nb); *fat32_own_bucket(of->hb, h); h = (h + 1u) & (nb - 1u))
            if ((*fat32_own_bucket(of->hb, h) >> 16) == (uint64_t)fs + 1u) {
                slot = fat32_own_fat_slot(of, (uint32_t)(*fat32_own_bucket(of->hb, h) & 0xFFFFu));
                break;
            }
    } else {
        for (i = 0; i < of->used; i++)
            if (of->sector[i] == fs) {
                slot = fat32_own_fat_slot(of, i);
                break;
            }
    }
    if (!slot) {
        uint32_t k = of->used;

        if (k < FAT32_OWN_FAT_SLOTS) {
            slot = fat32_own_fat_slot(of, k);
        } else if (k < FAT32_OWN_FAT_MAX && !of->nomem) {
            uint32_t pg = (k - FAT32_OWN_FAT_SLOTS) / 8u;

            /* The page table, a hash with room for one more at half load, and
             * the sector's page, in that order. A doubling that fails leaves
             * the table as it was and the store fills it to FAT32_OWN_FAT_FULL;
             * any other failure, or a full table, keeps what is held and stops
             * further stores. */
            uint32_t nb;

            if (!of->page) {
                if (!(of->page = (uint8_t **)pmm_alloc_run(1)))
                    of->nomem = 1;
                else
                    __builtin_memset(of->page, 0, 4096u);
            }
            if (!of->nomem && !of->nogrow && (k + 1u) * 2u > of->hpages * FAT32_OWN_FAT_BPP &&
                fat32_own_grow(of) != 0)
                of->nogrow = 1;
            nb = of->hpages * FAT32_OWN_FAT_BPP;
            if (!of->nomem && k + 1u > (of->nogrow ? FAT32_OWN_FAT_FULL(nb) : nb / 2u))
                of->nomem = 1;
            if (!of->nomem && !of->page[pg] && !(of->page[pg] = (uint8_t *)pmm_alloc_run(1)))
                of->nomem = 1;
            if (!of->nomem)
                slot = fat32_own_fat_slot(of, k);
        }
        if (!slot) {                       /* past the bound or no memory */
            /* One sector is kept in the scratch: a contiguous directory's
             * clusters share each FAT sector, so a run of them reads it once. */
            if (of->scratch_fs != fs + 1u) {
                of->scratch_fs = 0;
                if (fat32_read_sector(vol, fs, of->scratch) != 0)
                    return -1;
                of->scratch_fs = fs + 1u;
            }
            *out = *(const uint32_t *)&of->scratch[(cluster * 4u) % 512u] & 0x0FFFFFFF;
            return 0;
        }
        if (fat32_read_sector(vol, fs, slot) != 0)
            return -1;                     /* not kept: a failed read matches nothing */
        if (k < FAT32_OWN_FAT_SLOTS)
            of->sector[k] = fs;
        else
            fat32_own_put(of->hb, of->hpages * FAT32_OWN_FAT_BPP, fs, k);
        of->used = k + 1u;
    }
    *out = *(const uint32_t *)&slot[(cluster * 4u) % 512u] & 0x0FFFFFFF;
    return 0;
}

#ifdef KERNEL_TESTS
/* Look up clusters[0..n) through one ownership-walk store, in order, as a
 * walk does, writing each FAT entry to out[]; 0, or -1 on a failed read or
 * no memory. The test counts the device reads it takes. */
int fat32_own_fat_test_walk(struct fat32_volume *vol, const uint32_t *clusters, uint32_t n,
                            uint32_t *out)
{
    struct fat32_own_fat *of = (struct fat32_own_fat *)kmalloc(sizeof(*of));
    uint32_t i;
    int rc = 0;

    if (!of)
        return -1;
    __builtin_memset(of, 0, sizeof(*of));
    of->buf = (uint8_t *)kmalloc(FAT32_OWN_FAT_SLOTS * 512u);
    if (!of->buf) {
        kfree(of);
        return -1;
    }
    for (i = 0; i < n && rc == 0; i++)
        rc = fat32_own_fat_entry(vol, of, clusters[i], &out[i]);
    fat32_own_fat_free(of);
    kfree(of);
    return rc;
}
#endif

static int fat32_find_own_entry(struct fat32_volume *vol, struct fat32_file *f, uint8_t *buf,
                                uint32_t *sector_out, uint32_t *off_out)
{
    uint32_t dc = (f->dir_cluster >= 2) ? f->dir_cluster : vol->bpb.root_cluster;
    uint32_t spc = vol->bpb.sectors_per_cluster;
    uint32_t per_run = (spc && spc < FAT32_OWN_WALK_SECTORS) ? FAT32_OWN_WALK_SECTORS / spc : 1u;
    struct fat32_chain_walk walk = FAT32_CHAIN_WALK_INIT;
    uint32_t found_sector = 0, found_off = 0, found_dc = 0, found_di = 0;
    uint32_t walked = 0, max_clusters;
    int names = 0, matches = 0, rc = -1;
    struct fat32_own_fat *of;
    uint8_t *run;

    /* Always the whole directory, never the recorded place alone: a replace
     * frees the chain the entry names, so every other claim on the name or
     * the chain must be seen. The walk holds the volume lock, so it reads
     * the directory in runs of up to FAT32_OWN_WALK_SECTORS sectors, one
     * device request each: a run is part of a cluster, or physically
     * consecutive clusters of the chain (small volumes use one-sector
     * clusters). It keeps the owner's sector as it passes, and reads each
     * FAT sector once, whatever the sector cache holds. */
    if (spc == 0)
        return -1;
    /* A directory holds at most 65536 entries (2 MiB): a chain that runs past
     * that with no end entry is damaged, and proving the owner unique would
     * mean scanning it all under the volume lock, so the walk refuses there
     * and the replace leaves the file as it is. */
    max_clusters = (FAT32_DIR_INDEX_NAMES * 32u + spc * 512u - 1u) / (spc * 512u);
    run = (uint8_t *)kmalloc(FAT32_OWN_WALK_SECTORS * 512u);
    if (!run)
        return -1;
    of = (struct fat32_own_fat *)kmalloc(sizeof(*of));
    if (!of) {
        kfree(run);
        return -1;
    }
    __builtin_memset(of, 0, sizeof(*of));
    of->buf = (uint8_t *)kmalloc(FAT32_OWN_FAT_SLOTS * 512u);
    if (!of->buf) {
        kfree(of);
        kfree(run);
        return -1;
    }
    if (dc < 2 || dc >= FAT32_EOC || fat32_chain_visit(vol, dc, &walk) != 0)
        goto out;
    for (;;) {
        uint32_t first = dc, nclus = 1, next = 0, total, sec, si;
        int chain_err = 0;

        if (walked >= max_clusters)
            goto out;
        /* Gather the run. Every cluster is visited once, when it joins; an
         * error past the first fails the walk only if the directory does
         * not end before it. */
        for (;;) {
            if (fat32_own_fat_entry(vol, of, dc, &next) != 0) {
                chain_err = 1;
                break;
            }
            if (nclus >= per_run || next != dc + 1u || walked + nclus >= max_clusters)
                break;
            if (fat32_chain_visit(vol, next, &walk) != 0) {
                chain_err = 1;
                break;
            }
            dc = next;
            nclus++;
        }
        walked += nclus;
        sec = cluster_to_sector(vol, first);
        total = nclus * spc;
        for (si = 0; si < total; si += FAT32_OWN_WALK_SECTORS) {
            uint32_t n = (total - si < FAT32_OWN_WALK_SECTORS) ? total - si : FAT32_OWN_WALK_SECTORS, k;

            if (fat32_read_dir_sectors(vol, sec + si, n, run) != 0)
                goto out;
            for (k = 0; k < n; k++) {
                const uint8_t *s512 = run + k * 512u;
                uint32_t off;

                for (off = 0; off < 512u; off += 32) {
                    const struct fat32_dir_entry *de = (const struct fat32_dir_entry *)&s512[off];
                    uint32_t fc;
                    int c, same = 1;

                    c = fat32_dirent_kind(de);
                    if (c == FAT32_DE_END)
                        goto walked;
                    if (c != FAT32_DE_FILE)
                        continue;
                    fc = ((uint32_t)de->first_cluster_hi << 16) | (uint32_t)de->first_cluster_lo;
                    for (c = 0; c < 11; c++)
                        if (de->name[c] != f->sfn[c])
                            same = 0;
                    if (!same) {
                        if (fc >= 2 && fc == f->first_cluster)
                            goto out;
                        continue;
                    }
                    if (++names > 1)
                        goto out;
                    if (fc == f->first_cluster) {
                        matches = 1;
                        found_sector = sec + si + k;
                        found_off = off;
                        found_dc = first + (si + k) / spc;
                        found_di = ((si + k) % spc) * 512u + off;
                        __builtin_memcpy(buf, s512, 512);
                    }
                }
            }
        }
        if (chain_err)
            goto out;
        if (next < 2 || next >= FAT32_EOC)
            break;
        if (fat32_chain_visit(vol, next, &walk) != 0)
            goto out;
        dc = next;
    }
walked:
    if (matches != 1)
        goto out;
    f->dirent_cluster = found_dc;
    f->dirent_offset = found_di;
    *sector_out = found_sector;
    *off_out = found_off;
    rc = 0;
out:
    fat32_own_fat_free(of);
    kfree(of);
    kfree(run);
    return rc;
}

/* The sector and offset of `f`'s recorded place: 1, or 0 when it names none on the volume. */
static int own_place(struct fat32_volume *vol, const struct fat32_file *f,
                     uint32_t *sector_out, uint32_t *off_out)
{
    if (f->dirent_cluster < 2 || f->dirent_cluster > fat32_last_cluster(vol) ||
        f->dirent_offset >= vol->bpb.sectors_per_cluster * 512u || (f->dirent_offset & 31u) != 0)
        return 0;
    *sector_out = cluster_to_sector(vol, f->dirent_cluster) + f->dirent_offset / 512u;
    *off_out = f->dirent_offset % 512u;
    return 1;
}

struct fat32_dir_entry *fat32_dir_own_entry(struct fat32_volume *vol, const struct fat32_file *f,
                                            uint8_t buf[512], uint32_t *sector)
{
    uint32_t off;

    if (!own_place(vol, f, sector, &off) || fat32_read_sector(vol, *sector, buf) != 0 ||
        !dirent_is_file(buf, off, f) || fat32_entry_misplaced(vol, f->dir_cluster, f->first_cluster))
        return (struct fat32_dir_entry *)0;
    return (struct fat32_dir_entry *)&buf[off];
}

/* An entry is known by its place: a damaged disk can hold two entries of one short name,
 * and each is a file of its own. Only a file whose place is not known, or whose place
 * holds another entry now, is looked for by name, and there doubt is refused. A read that
 * fails says nothing about the place and fails the call. */
int fat32_own_entry(struct fat32_volume *vol, struct fat32_file *f, uint8_t *buf,
                    uint32_t *sector_out, uint32_t *off_out)
{
    if (own_place(vol, f, sector_out, off_out)) {
        /* From the device although the cache may have it: a file whose entry can no longer be
         * reached must not grow. */
        if (fat32_read_dir_sectors(vol, *sector_out, 1, buf) != 0)
            return -1;
        if (dirent_is_file(buf, *off_out, f))
            return 0;
    }
    return fat32_find_own_entry(vol, f, buf, sector_out, off_out);
}

/* Point `f`'s entry at its first data cluster `cluster` (the file had none), and when
 * `new_size` is not 0 record that size in the same sector write, so a first write that
 * fits its cluster publishes both at once. 0 when the entry now names `cluster`; -1 when
 * it does not, here or on the disk; FAT32_LINK_UNSURE when the disk may or
 * may not name `cluster`: the caller keeps the cluster and the volume is marked for
 * repair, so no clean marker is set over the space it may leave lost. */
int fat32_link_first_cluster(struct fat32_volume *vol, struct fat32_file *f, uint32_t cluster,
                             uint32_t new_size)
{
    uint8_t *buf = (uint8_t *)kmalloc(512);
    struct fat32_dir_entry *de, was;
    uint32_t sector, off;
    int rc = -1;

    if (!buf)
        return -1;
    if (fat32_own_entry(vol, f, buf, &sector, &off) == 0) {
        de = (struct fat32_dir_entry *)&buf[off];
        was = *de;
        de->first_cluster_hi = (uint16_t)(cluster >> 16);
        de->first_cluster_lo = (uint16_t)(cluster & 0xFFFF);
        if (new_size != 0) {
            de->file_size = new_size;
            fat32_stamp_modify(de);
        }
        rc = fat32_dir_change_entry(vol, f->dir_cluster, sector, off, &was, buf);
        rc = rc == FAT32_ENTRY_LANDED ? 0 : rc == FAT32_ENTRY_NOT_LANDED ? -1 : FAT32_LINK_UNSURE;
        if (rc == FAT32_LINK_UNSURE)
            fat32_ask_repair(vol);   /* the caller keeps the cluster: fsck reclaims it */
        if (rc == 0)
            fat32_dir_listing_drop(vol);    /* it lists the file with no cluster */
    }
    kfree(buf);
    return rc;
}

int fat32_replace_entry(struct fat32_volume *vol, struct fat32_file *f, uint32_t attributes,
                        int check_only, uint32_t *old_chain)
{
    uint8_t *buf = (uint8_t *)kmalloc(512);
    struct fat32_dir_entry *de, was;
    int landed, owed_before;
    uint32_t sector, off, fc;
    uint8_t kept;

    if (old_chain)
        *old_chain = 0;
    if (!buf)
        return -1;
    /* The open's early check reads the recorded place when the entry there
     * is still this file's: the replace itself walks the whole directory and
     * checks the attributes again, so the early check needs no walk. */
    if (check_only && f->dirent_cluster >= 2 && f->dirent_cluster <= fat32_last_cluster(vol) &&
        f->dirent_offset < vol->bpb.sectors_per_cluster * 512u && (f->dirent_offset & 31u) == 0) {
        sector = cluster_to_sector(vol, f->dirent_cluster) + f->dirent_offset / 512u;
        off = f->dirent_offset % 512u;
        if (fat32_read_dir_sectors(vol, sector, 1, buf) == 0 && dirent_is_file(buf, off, f)) {
            de = (struct fat32_dir_entry *)&buf[off];
            kept = (uint8_t)(de->attr & (FAT32_ATTR_HIDDEN | FAT32_ATTR_SYSTEM));
            kfree(buf);
            return (kept & ~attributes) ? -VFS_OPEN_EACCES : 0;
        }
    }
    if (fat32_find_own_entry(vol, f, buf, &sector, &off) != 0) {
        kfree(buf);
        return -1;
    }
    de = (struct fat32_dir_entry *)&buf[off];
    kept = (uint8_t)(de->attr & (FAT32_ATTR_HIDDEN | FAT32_ATTR_SYSTEM));
    if (kept & ~attributes) {
        kfree(buf);
        return -VFS_OPEN_EACCES;
    }
    if (check_only) {
        kfree(buf);
        return 0;
    }
    /* One sector write publishes the empty file with its new attributes. The
     * old chain is handed back to the caller, which frees it only once the
     * device has made this sector durable. */
    fc = ((uint32_t)de->first_cluster_hi << 16) | (uint32_t)de->first_cluster_lo;
    was = *de;
    de->attr = (uint8_t)((de->attr & (FAT32_ATTR_DIRECTORY | FAT32_ATTR_VOLUME_ID)) |
                         (attributes & (FAT32_ATTR_READ_ONLY | FAT32_ATTR_HIDDEN | FAT32_ATTR_SYSTEM)) |
                         FAT32_ATTR_ARCHIVE);
    de->first_cluster_hi = 0;
    de->first_cluster_lo = 0;
    de->file_size = 0;
    fat32_stamp_modify(de);
    /* An entry that is neither the old one nor the new (no answer, or a torn write) means the
     * disk may hold one nothing here describes: the volume stops taking writes and keeps no
     * clean marker, so the next mount repairs it; the chain stays allocated. */
    /* The file's name is settled first, once: with some of it still owed the overwrite would be
     * reported for a name a power cut loses, and is refused. What the sector owes after that is
     * another entry's. */
    if (fat32_name_still_owed(vol, f->dir_cluster, sector, off, was.name)) {
        kfree(buf);
        fat32_dir_listing_drop(vol);
        return -1;
    }
    owed_before = scache_sector_owed(vol, sector);
    landed = dir_change_named(vol, sector, off, &was, buf);
    if (landed != FAT32_ENTRY_LANDED) {
        if (landed == FAT32_ENTRY_UNKNOWN) {
            /* The old entry stays for lookups only. The repair settles it, not a flush: left owed
             * on a volume that takes no writes, it would fail the close of every other file. */
            if (!owed_before)
                scache_keep_sector_in_memory(vol, sector);
            fat32_ask_repair(vol);
            vol->read_only = 1;
            klog(LOG_ERROR, "fat32", "replace: entry write at sector %u unverifiable, volume read-only until repair",
                 (uint64_t)sector);
        }
        kfree(buf);
        fat32_dir_listing_drop(vol);
        return -1;
    }
    kfree(buf);
    f->first_cluster = 0;
    f->file_size = 0;
    if (old_chain && fc >= 2)
        *old_chain = fc;
    /* The entry's size, chain and attributes changed, never its name or its
     * place: the listing is read again, the name indexes stay. */
    fat32_dir_listing_drop(vol);
    return 0;
}

/* -1 when the size did not reach the entry: the size is what makes written bytes part of
 * the file, so a caller told 0 would report data the disk does not hold. */
int fat32_update_dir_size(struct fat32_volume *vol, struct fat32_file *f, uint32_t new_size)
{
    uint8_t *buf = (uint8_t *)kmalloc(512);
    struct fat32_dir_entry *de, was;
    uint32_t sector, off;
    int rc = -1;

    if (!buf)
        return -1;
    if (fat32_own_entry(vol, f, buf, &sector, &off) == 0) {
        de = (struct fat32_dir_entry *)&buf[off];
        was = *de;
        de->file_size = new_size;
        fat32_stamp_modify(de);
        rc = fat32_dir_change_entry(vol, f->dir_cluster, sector, off, &was, buf) == FAT32_ENTRY_LANDED ? 0 : -1;
    }
    kfree(buf);
    return rc;
}

/* ---- Timestamp helpers (FILETIME-based) ---- */

void fat32_stamp_create(struct fat32_dir_entry *de)
{
    FILETIME now = KeQuerySystemTime();
    int tz_bias = (int)timezone_total_bias();
    uint16_t t, d;

    filetime_to_dos_datetime(now, tz_bias, &d, &t);
    de->create_time = t;
    de->create_date = d;
    de->modify_time = t;
    de->modify_date = d;
    de->access_date = d;
    /* CrtTimeTenth (0-199): recovers the half-second that create_time drops
     * (DOS stores seconds/2) plus 10 ms granularity --
     * (seconds & 1) * 100 + centiseconds. The old (ms/10)*2 only produced even
     * values and dropped the odd-second bit. tz bias is whole minutes, so the
     * second parity + sub-second are the same for UTC and local. */
    {
        uint64_t total_ms = now / FILETIME_TICKS_PER_MS;
        uint32_t odd_sec  = (uint32_t)((now / FILETIME_TICKS_PER_SECOND) & 1u);
        uint32_t cs       = (uint32_t)((total_ms % 1000) / 10);  /* 0-99 */
        uint32_t tenth    = odd_sec * 100u + cs;
        de->create_time_tenth = (uint8_t)(tenth > 199u ? 199u : tenth);
    }
}

void fat32_stamp_modify(struct fat32_dir_entry *de)
{
    FILETIME now = KeQuerySystemTime();
    int tz_bias = (int)timezone_total_bias();
    uint16_t t, d;

    filetime_to_dos_datetime(now, tz_bias, &d, &t);
    de->modify_time = t;
    de->modify_date = d;
}

/* ---- FAT datetime conversion (stateless) ---- */

