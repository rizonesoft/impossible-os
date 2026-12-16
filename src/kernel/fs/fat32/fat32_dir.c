/* ============================================================================
 * fat32_dir.c -- Directory operations
 *
 * 8.3 short name generation, directory reading (with LFN support),
 * directory entry manipulation (find free slot, write entry),
 * directory size updates, and FAT datetime conversion.
 * ============================================================================ */

#include "fat32_internal.h"
#include "kernel/csprng.h"

/* ---- 8.3 short name generation (stateless) ---- */

static void fat32_make_short_name(const char *name, uint8_t *short_name)
{
    int i, j;
    int name_len = 0;
    const char *dot = (const char *)0;

    for (i = 0; i < 11; i++)
        short_name[i] = ' ';

    for (i = 0; name[i]; i++) {
        if (name[i] == '.')
            dot = &name[i];
        name_len++;
    }

    j = 0;
    for (i = 0; name[i] && j < 8; i++) {
        if (&name[i] == dot) break;
        if (name[i] == ' ' || name[i] == '.') continue;
        char c = name[i];
        if (c >= 'a' && c <= 'z') c -= 32;
        short_name[j++] = (uint8_t)c;
    }

    if (dot && (dot - name) > 8) {
        short_name[6] = '~';
        short_name[7] = '1';
    } else if (!dot && name_len > 8) {
        short_name[6] = '~';
        short_name[7] = '1';
    }

    if (dot) {
        dot++;
        for (i = 0; dot[i] && i < 3; i++) {
            char c = dot[i];
            if (c >= 'a' && c <= 'z') c -= 32;
            short_name[8 + i] = (uint8_t)c;
        }
    }
}

/* ---- LFN helpers ---- */

int fat32_lfn_slot_count(const char *name)
{
    int len = 0;
    while (name[len]) len++;
    return (len + 12) / 13;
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
        /* Spaces in name require LFN */
        if (name[i] == ' ') return 1;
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

/* Check if an SFN already exists in the directory.
 * Returns 1 if found OR if absence could not be proven (allocation, read or
 * FAT failure), 0 only after a complete scan. Reporting "free" on a degraded
 * read is what would let a duplicate short name onto the disk. */
static int sfn_exists_in_dir(struct fat32_volume *vol, uint32_t dir_cluster,
                              const uint8_t *sfn)
{
    uint32_t bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    uint8_t *cluster_buf;
    uint32_t cur_cluster = dir_cluster;
    struct fat32_chain_walk walk = FAT32_CHAIN_WALK_INIT;
    int result = 1;

    cluster_buf = (uint8_t *)kmalloc(bytes_per_cluster);
    if (!cluster_buf)
        return 1;

    while (cur_cluster >= 2 && cur_cluster < FAT32_EOC) {
        uint32_t sector;
        uint32_t i;

        if (fat32_chain_visit(vol, cur_cluster, &walk) != 0)
            goto out;     /* a cyclic or out-of-range chain: unknown, so taken */
        sector = cluster_to_sector(vol, cur_cluster);

        if (fat32_read_sectors_multi(vol, sector, vol->bpb.sectors_per_cluster,
                                     cluster_buf) != 0)
            goto out;

        for (i = 0; i < bytes_per_cluster; i += 32) {
            struct fat32_dir_entry *de =
                (struct fat32_dir_entry *)&cluster_buf[i];
            int j, match;

            if (de->name[0] == 0x00) { result = 0; goto out; }
            if (de->name[0] == 0xE5) continue;
            if (de->attr == FAT32_ATTR_LFN) continue;
            if (de->attr & FAT32_ATTR_VOLUME_ID) continue;

            match = 1;
            for (j = 0; j < 11; j++) {
                if (de->name[j] != sfn[j]) { match = 0; break; }
            }
            if (match)
                goto out;
        }

        if (fat32_next_cluster_checked(vol, cur_cluster, &cur_cluster) != 0)
            goto out;
    }
    result = 0;

out:
    kfree(cluster_buf);
    return result;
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

/* Which numeric tails of `base` the directory already holds, in one walk:
 * used[t] is set for every live short name equal to `base` with tail t. 0 after
 * a complete walk, -1 when the directory could not be read to its end. */
static int sfn_scan_tails(struct fat32_volume *vol, uint32_t dir_cluster, const uint8_t *base,
                          int base_len, uint8_t used[FAT32_SFN_MAX_TAIL + 1])
{
    uint32_t bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    uint32_t cur_cluster = dir_cluster;
    struct fat32_chain_walk walk = FAT32_CHAIN_WALK_INIT;
    uint8_t *cluster_buf;
    int result = -1;

    cluster_buf = (uint8_t *)kmalloc(bytes_per_cluster);
    if (!cluster_buf)
        return -1;

    while (cur_cluster >= 2 && cur_cluster < FAT32_EOC) {
        uint32_t i;

        if (fat32_chain_visit(vol, cur_cluster, &walk) != 0 ||
            fat32_read_sectors_multi(vol, cluster_to_sector(vol, cur_cluster),
                                     vol->bpb.sectors_per_cluster, cluster_buf) != 0)
            goto out;

        for (i = 0; i < bytes_per_cluster; i += 32) {
            const struct fat32_dir_entry *de = (const struct fat32_dir_entry *)&cluster_buf[i];
            uint8_t cand[11];
            int end = 8, p, t = 0, k;

            if (de->name[0] == 0x00) { result = 0; goto out; }
            if (de->name[0] == 0xE5 || de->attr == FAT32_ATTR_LFN || (de->attr & FAT32_ATTR_VOLUME_ID))
                continue;
            /* The tail is the LAST '~' and the digits after it, read from the
             * right: a base may hold a literal '~' of its own ("A~BCDE~1"). */
            while (end > 0 && de->name[end - 1] == ' ')
                end--;
            p = end;
            while (p > 0 && de->name[p - 1] >= '0' && de->name[p - 1] <= '9')
                p--;
            if (p == end || end - p > 2 || p == 0 || de->name[p - 1] != '~')
                continue;
            for (k = p; k < end; k++)
                t = t * 10 + (de->name[k] - '0');
            if (t < 1 || t > FAT32_SFN_MAX_TAIL)
                continue;
            for (k = 0; k < 11; k++)
                cand[k] = base[k];
            sfn_apply_tail(cand, base_len, t);
            for (k = 0; k < 11 && cand[k] == de->name[k]; k++)
                ;
            if (k == 11)
                used[t] = 1;
        }

        if (fat32_next_cluster_checked(vol, cur_cluster, &cur_cluster) != 0)
            goto out;
    }
    result = 0;

out:
    kfree(cluster_buf);
    return result;
}

int fat32_name_storable(const char *name)
{
    uint32_t n;

    /* The long-name code carries bytes, not characters, and reads anything past
     * ASCII back as '_': a file given such a name could not be found by it. */
    for (n = 0; name[n]; n++) {
        if ((uint8_t)name[n] > 127) {
            klog(LOG_WARN, "fat32", "'%s' has characters beyond ASCII; name refused", name);
            return 0;
        }
    }
    /* "FOO." is "FOO" to its 8.3 form, so it could not be found as given, and no reader
     * has room for a longer name. */
    return n != 0 && n < FAT32_MAX_NAME && name[n - 1u] != '.';
}

int fat32_generate_sfn(struct fat32_volume *vol, uint32_t dir_cluster,
                        const char *name, uint8_t *sfn)
{
    uint8_t used[FAT32_SFN_MAX_TAIL + 1];
    uint8_t base[11];
    int tail;
    int base_len = 0;

    if (!fat32_name_storable(name))
        return -1;

    /* Start with the basic 8.3 conversion */
    fat32_make_short_name(name, sfn);

    /* If the name doesn't need LFN, the SFN is the direct conversion, with no tail to
     * vary: taken means refused. */
    if (!fat32_needs_lfn(name))
        return sfn_exists_in_dir(vol, dir_cluster, sfn) ? -1 : 0;

    while (base_len < 8 && sfn[base_len] != ' ')
        base_len++;

    /* One walk finds every tail in use, rather than one walk per tail tried. */
    for (tail = 0; tail < 11; tail++)
        base[tail] = sfn[tail];
    for (tail = 0; tail <= FAT32_SFN_MAX_TAIL; tail++)
        used[tail] = 0;
    if (sfn_scan_tails(vol, dir_cluster, base, base_len, used) != 0)
        return -1;    /* the directory could not be read: no tail is known free */
    for (tail = 1; tail <= FAT32_SFN_MAX_TAIL; tail++) {
        if (!used[tail]) {
            sfn_apply_tail(sfn, base_len, tail);
            return 0;
        }
    }

    /* Every tail is taken. */
    return -1;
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
    return fat32_write_sector(vol, sector, buf);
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

/* `entries` directory entries from a place were written and may not all have landed: try
 * them once more, then let go of each sector whose write nothing depends on. */
static void dir_settle_run(struct fat32_volume *vol, uint32_t cluster, uint32_t byte_offset,
                           uint32_t entries)
{
    if (scache_flush(vol) == 0)
        return;
    while (entries-- != 0) {
        scache_settle_dir(vol, cluster_to_sector(vol, cluster) + byte_offset / 512u);
        if (entries != 0 && dir_cursor_next(vol, &cluster, &byte_offset) != 0)
            return;
    }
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

        if (fat32_read_sectors_multi(vol, sector, vol->bpb.sectors_per_cluster,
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
     * old bytes as directory entries. (The device's own volatile cache is not
     * ordered here: the device sync is not taken under vol->lock.) */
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
        if (scache_flush(vol) != 0) {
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
            vol->needs_repair = 1;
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
    if (orphan_cluster != 0 &&
        (dir_mark_deleted(vol, orphan_cluster, orphan_offset) != 0 ||
         scache_flush(vol) != 0)) {
        dir_settle_run(vol, orphan_cluster, orphan_offset, 1u);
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

/* A slot a deleted file left still holds that file's cluster and size, and a write
 * the power cuts short can land its beginning only. So a new entry is first written
 * whole with its first byte saying deleted, and only that byte changes afterwards:
 * the slot is live with the new contents or it is not live. */
int fat32_dir_stage(struct fat32_volume *vol, uint32_t dir_cluster,
                    const char *name, const struct fat32_dir_entry *de,
                    struct fat32_dirent_loc *loc)
{
    int slots = fat32_needs_lfn(name) ? fat32_lfn_slot_count(name) : 0;
    uint8_t checksum = fat32_lfn_checksum(de->name);
    struct fat32_dir_entry dead = *de;
    uint32_t sector, offset, cluster, byte;
    int name_len = 0;
    int s;

    while (name[name_len]) name_len++;

    /* A longer name would be written and then not read back by any reader. */
    if (name_len > FAT32_MAX_NAME - 1)
        return -1;
    /* Everything before goes out first, so what is unwritten after a failure is this run. */
    if (scache_flush(vol) != 0 ||
        fat32_find_free_dir_slots(vol, dir_cluster, (uint32_t)slots + 1u,
                                  &sector, &offset, &cluster) != 0)
        return -1;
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
            uint16_t ch = idx < name_len ? (uint16_t)(uint8_t)name[idx]
                        : idx == name_len ? 0x0000 : 0xFFFF;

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
    if (dir_cursor_write(vol, cluster, byte, &dead) == 0 && scache_flush(vol) == 0)
        return 0;
failed:
    dir_settle_run(vol, loc->run_cluster, loc->run_offset, loc->run_entries);
    return -1;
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

int fat32_dir_commit(struct fat32_volume *vol, const struct fat32_dirent_loc *loc)
{
    if (dir_mark_run_live(vol, loc) != 0)
        return -1;
    /* The short entry publishes the whole run, so it goes last and alone: landing
     * before a long-name slot, it would leave the file under a bare 8.3 alias. */
    if (loc->run_entries > 1u && scache_flush(vol) != 0)
        return -1;
    return dir_set_first_byte(vol, loc->cluster, loc->byte_offset, loc->de.name[0]);
}

/* ---- Lookup and removal by name ---- */

int fat32_dir_lookup(struct fat32_volume *vol, uint32_t dir_cluster,
                     const char *name, struct fat32_dirent_loc *loc)
{
    uint32_t bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    uint8_t *cluster_buf;
    fat32_lfn_run_t lfn_run;
    char short_str[FAT32_MAX_NAME];
    struct fat32_dirent_loc run;
    uint32_t cur_cluster = dir_cluster;
    uint32_t ordinal = 0;
    int alias_hit = 0;
    int result = -1;

    /* Dot entries are the directory's structure, never a file to act on by name.
     * Every by-name operation comes through here, so each of them refuses these. */
    if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))
        return -1;

    if (dir_chain_valid(vol, dir_cluster) != 0)
        return -1;

    cluster_buf = (uint8_t *)kmalloc(bytes_per_cluster);
    if (!cluster_buf)
        return -1;
    fat32_lfn_run_reset(&lfn_run);

    while (cur_cluster >= 2 && cur_cluster < FAT32_EOC) {
        uint32_t i;

        if (fat32_read_sectors_multi(vol, cluster_to_sector(vol, cur_cluster),
                                     vol->bpb.sectors_per_cluster,
                                     cluster_buf) != 0)
            goto out;

        for (i = 0; i < bytes_per_cluster; i += 32) {
            const struct fat32_dir_entry *de =
                (const struct fat32_dir_entry *)&cluster_buf[i];
            int bound;

            if (de->name[0] == 0x00) {
                result = alias_hit;
                goto out;
            }
            if (de->name[0] == 0xE5) {
                lfn_run.active = 0;
                continue;
            }
            if (de->attr == FAT32_ATTR_LFN) {
                const struct fat32_lfn_entry *lfn =
                    (const struct fat32_lfn_entry *)&cluster_buf[i];

                if (lfn->seq & LFN_LAST_ENTRY) {
                    run.run_cluster = cur_cluster;
                    run.run_offset = i;
                    run.run_entries = (uint32_t)(lfn->seq & LFN_SEQ_MASK) + 1u;
                }
                fat32_lfn_run_feed(&lfn_run, lfn);
                continue;
            }
            if (de->attr & FAT32_ATTR_VOLUME_ID) {
                lfn_run.active = 0;
                continue;
            }

            /* A run names this entry only if it ran down to slot 1 and its
             * checksum is the one this short name produces. */
            bound = fat32_lfn_run_bind(&lfn_run, de->name);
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

            if (bound && fat32_strcasecmp(lfn_run.name, name)) {
                *loc = run;
                result = 1;
                goto out;
            }

            fat32_short_name_to_str(de->name, short_str);
            if (fat32_strcasecmp(short_str, name)) {
                if (!bound) {
                    *loc = run;
                    result = 1;
                    goto out;
                }
                /* The on-disk alias of a long-named file. Keep looking: another
                 * file's real long name takes precedence over an alias. */
                if (!alias_hit) {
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
    return result;
}

int fat32_dir_rewrite_entry(struct fat32_volume *vol,
                            const struct fat32_dirent_loc *loc)
{
    return dir_cursor_write(vol, loc->cluster, loc->byte_offset, &loc->de);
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
 * file under its bare 8.3 alias. If that flush fails the mark is undone in the cache,
 * so the -1 means what a caller takes it to mean: the entry is still there. The run
 * is followed along the chain, so it may begin in an earlier cluster. */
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

int fat32_dir_remove_entries(struct fat32_volume *vol,
                             const struct fat32_dirent_loc *loc)
{
    if (dir_mark_deleted(vol, loc->cluster, loc->byte_offset) != 0)
        return -1;
    if (scache_flush(vol) != 0) {
        (void)fat32_dir_rewrite_entry(vol, loc);
        /* Not written again here, where a landing would decide it behind the caller. */
        scache_settle_dir(vol, cluster_to_sector(vol, loc->cluster) + loc->byte_offset / 512u);
        return -1;
    }
    if (loc->run_entries > 1u) {
        (void)dir_mark_run_deleted(vol, loc);
        dir_settle_run(vol, loc->run_cluster, loc->run_offset, loc->run_entries);
    }
    dir_listing_forget(vol, loc);
    return 0;
}

int fat32_dir_drop_long_name(struct fat32_volume *vol,
                             const struct fat32_dirent_loc *loc)
{
    int rc = 0;

    if (dir_mark_run_deleted(vol, loc) != 0 || scache_flush(vol) != 0) {
        /* Some of that may have landed: the slots go back on the device now. A flush that
         * fails again leaves them in the cache for the next one; until it, a power loss
         * could leave the file whole under its 8.3 name alone. */
        int back = dir_mark_run_live(vol, loc);

        dir_settle_run(vol, loc->run_cluster, loc->run_offset, loc->run_entries);
        if (back != 0 || scache_flush(vol) != 0)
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
 * there either, so a sector that goes on failing is let go. */
int fat32_dir_discard_entries(struct fat32_volume *vol,
                              const struct fat32_dirent_loc *loc)
{
    if (fat32_dir_hide_entry(vol, loc) != 0)
        return -1;
    (void)dir_mark_run_deleted(vol, loc);
    dir_settle_run(vol, loc->run_cluster, loc->run_offset, loc->run_entries);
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

int fat32_dir_entry_intact(struct fat32_volume *vol, const struct fat32_dirent_loc *loc)
{
    uint8_t buf[512];

    return blkdev_read(vol->dev, cluster_to_sector(vol, loc->cluster) + loc->byte_offset / 512u,
                       1, buf) == 0 &&
           __builtin_memcmp(buf + loc->byte_offset % 512u, &loc->de, sizeof(loc->de)) == 0;
}

int fat32_dir_entry_on_device(struct fat32_volume *vol,
                              const struct fat32_dirent_loc *loc)
{
    uint8_t buf[512];
    uint8_t first;

    /* Around the cache, which holds what was meant to be written. */
    if (blkdev_read(vol->dev, cluster_to_sector(vol, loc->cluster) + loc->byte_offset / 512u,
                    1, buf) != 0)
        return 1;
    first = buf[loc->byte_offset % 512u];
    return first != 0x00 && first != 0xE5;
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

    return fat32_write_sector(vol, sector, buf);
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

/* The index's hash of a name, folded as fat32_strcasecmp folds it (ASCII
 * letters): SipHash-1-3 under the volume's secret key, its four quarters
 * folded together. A name chosen to collide with another (a hostile disk,
 * an untrusted creator) cannot be found without the key, so a lookup reads
 * the one window its name is in, not every window. */
static uint16_t dir_name_hash(struct fat32_volume *vol, const char *name)
{
    uint64_t v[4], m = 0, len = 0, h;

    if (!vol->dir_hash_keyed) {
        vol->dir_hash_key[0] = csprng_u64();
        vol->dir_hash_key[1] = csprng_u64();
        vol->dir_hash_keyed = 1;
    }
    v[0] = vol->dir_hash_key[0] ^ 0x736f6d6570736575ull;
    v[1] = vol->dir_hash_key[1] ^ 0x646f72616e646f6dull;
    v[2] = vol->dir_hash_key[0] ^ 0x6c7967656e657261ull;
    v[3] = vol->dir_hash_key[1] ^ 0x7465646279746573ull;
    for (; *name; name++, len++) {
        uint8_t c = (uint8_t)((*name >= 'A' && *name <= 'Z') ? *name + 32 : *name);

        m |= (uint64_t)c << (8u * (len & 7u));
        if ((len & 7u) == 7u) {
            v[3] ^= m;
            sip_round(v);
            v[0] ^= m;
            m = 0;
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
    return (uint16_t)(h ^ (h >> 16) ^ (h >> 32) ^ (h >> 48));
}

/* Where window `w`'s fill starts (w up to FAT32_DIR_INDEX_WINDOWS). */
static struct fat32_dir_at *dir_ix_at(struct fat32_dir_index *ix, uint32_t w)
{
    return &ix->at_page[w / FAT32_DIR_AT_PER_PAGE][w % FAT32_DIR_AT_PER_PAGE];
}

/* Window `w`'s name hashes, FAT32_MAX_DIR_ENTRIES of them. */
static uint16_t *dir_ix_hash(struct fat32_dir_index *ix, uint32_t w)
{
    return &ix->hash_page[w / FAT32_DIR_HASH_WINDOWS][(w % FAT32_DIR_HASH_WINDOWS) * FAT32_MAX_DIR_ENTRIES];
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

/* A new index, every page its own: NULL when memory ran out. */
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
    for (i = 0; i < FAT32_DIR_HASH_PAGES; i++) {
        ix->hash_page[i] = (uint16_t *)pmm_alloc_run(1u);
        if (!ix->hash_page[i])
            goto fail;
    }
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
    indexing = ix && !ix->complete && ix->windows == window && window < FAT32_DIR_INDEX_WINDOWS;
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
                fat32_read_sectors_multi(vol, sector, end_sector - first_sector,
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

            pos = (uint64_t)(walk.steps - 1u) * bytes_per_cluster + i;
            if (pos >= ceil)
                goto window_end;
            de = (struct fat32_dir_entry *)&cluster_buf[i];

            if (de->name[0] == 0x00)
                goto end;

            if (de->name[0] == 0xE5) {
                run.active = 0;
                cand_ok = 0;
                continue;
            }

            if (de->attr == FAT32_ATTR_LFN) {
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

            if (de->attr & FAT32_ATTR_VOLUME_ID) {
                run.active = 0;
                cand_ok = 0;
                continue;
            }

            if (de->name[0] == '.') {
                run.active = 0;
                cand_ok = 0;
                continue;
            }

            (void)fat32_dirent_name(&run, de, name);
            cand_ok = 0;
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
                dir_ix_hash(ix, window)[vol->dir_file_count] = dir_name_hash(vol, name);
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
        dir_ix_hash(ix, 0)[i] = dir_name_hash(vol, vol->dir_files[i].node.name);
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
 * with no memory for an index a reader goes through the windows in order. */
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


/* The slot of `name` in the listed entries, or NULL. */
static struct fat32_file *dir_listing_search(struct fat32_volume *vol, const char *name)
{
    uint32_t i;

    for (i = 0; i < vol->dir_file_count; i++) {
        if (fat32_strcasecmp(vol->dir_files[i].node.name, name))
            return &vol->dir_files[i];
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

/* The listing slot of `name` in `dir_cluster`: the listed entries first when
 * they are this directory's; in a directory longer than one listing, then
 * the windows whose names hash as this one does, and then the windows past
 * what the directory's index holds, indexing each. A lookup in order, back
 * and forth, between directories, or of a missing name reads only the
 * windows that can hold it. NULL when the directory has no such name or
 * could not be read. */
struct fat32_file *fat32_dir_listing_find(struct fat32_volume *vol, uint32_t dir_cluster,
                                          const char *name)
{
    struct fat32_dir_index *ix = dir_index_of(vol, dir_cluster);
    struct fat32_file *slot;
    uint32_t n, w;
    uint16_t h;

    if (vol->dir_cache_valid && vol->dir_cached_cluster == dir_cluster) {
        slot = dir_listing_search(vol, name);
        if (slot || (!vol->dir_more && vol->dir_window == 0))
            return slot;          /* found, or the listing is the whole directory */
    } else if (!ix) {
        if (fat32_read_dir(vol, dir_cluster) != 0)
            return (struct fat32_file *)0;
        slot = dir_listing_search(vol, name);
        if (slot || !vol->dir_more)
            return slot;
    }

    if (!ix) {
        ix = dir_index_get(vol, dir_cluster);
        if (ix)
            dir_index_adopt(vol, ix);
    } else {
        ix->used = ++vol->dir_index_tick;
    }
    if (!ix) {
        /* No memory for an index: read the directory in order. */
        if (fat32_read_dir(vol, dir_cluster) != 0)
            return (struct fat32_file *)0;
        for (;;) {
            slot = dir_listing_search(vol, name);
            if (slot || !vol->dir_more || dir_slide(vol) != 0)
                return slot;
        }
    }
    h = dir_name_hash(vol, name);
    for (w = 0; w < ix->windows; w++) {
        const uint16_t *hw = dir_ix_hash(ix, w);

        if (ix->live[w] == 0)
            continue;
        for (n = 0; n < ix->hashed[w] && hw[n] != h; n++)
            ;
        if (n == ix->hashed[w])
            continue;
        if (!(vol->dir_cache_valid && vol->dir_cached_cluster == dir_cluster && vol->dir_window == w) &&
            dir_window_fill(vol, ix, w) != 0)
            return (struct fat32_file *)0;
        slot = dir_listing_search(vol, name);
        if (slot)
            return slot;
    }
    while (!ix->complete && ix->windows < FAT32_DIR_INDEX_WINDOWS) {
        w = ix->windows;
        if (dir_window_fill(vol, ix, w) != 0 || ix->windows == w)
            return (struct fat32_file *)0;
        slot = dir_listing_search(vol, name);
        if (slot)
            return slot;
    }
    if (ix->complete)
        return (struct fat32_file *)0;
    /* A directory longer than FAT allows (made elsewhere; this driver stops
     * one at the limit): past the windows an index holds, read on in order. */
    w = FAT32_DIR_INDEX_WINDOWS - 1u;
    if (!(vol->dir_cache_valid && vol->dir_cached_cluster == dir_cluster && vol->dir_window == w) &&
        dir_window_fill(vol, ix, w) != 0)
        return (struct fat32_file *)0;
    while (vol->dir_more) {
        if (dir_slide(vol) != 0)
            return (struct fat32_file *)0;
        slot = dir_listing_search(vol, name);
        if (slot)
            return slot;
    }
    return (struct fat32_file *)0;
}

/* ---- Helper: update file_size in the on-disk directory entry ---- */

/* The entry at `off` in `buf` is still `f`'s: live, a short entry, the same
 * short name and the same first cluster. */
static int dirent_is_file(const uint8_t *buf, uint32_t off, const struct fat32_file *f)
{
    const struct fat32_dir_entry *de = (const struct fat32_dir_entry *)&buf[off];
    uint32_t fc = ((uint32_t)de->first_cluster_hi << 16) | (uint32_t)de->first_cluster_lo;
    int k;

    if (de->name[0] == 0x00 || de->name[0] == 0xE5 || de->attr == FAT32_ATTR_LFN ||
        (de->attr & FAT32_ATTR_VOLUME_ID) || fc != f->first_cluster)
        return 0;
    for (k = 0; k < 11; k++)
        if (de->name[k] != f->sfn[k])
            return 0;
    return 1;
}

/* Point `f`'s entry at its first data cluster `cluster` (the file had none),
 * and when `new_size` is not 0 record that size in the same sector write, so
 * a first write that fits its cluster publishes both at once: at the recorded
 * place when the entry there is still `f`'s, else by a walk that matches the
 * short name and records the place. 0 when the entry now names `cluster`; -1
 * when nothing was written (the entry is untouched, and a failed read of the
 * recorded place keeps the place); FAT32_LINK_UNSURE when the entry's write
 * failed, so the disk may or may not name `cluster`: the caller keeps the
 * cluster and the volume is marked for repair, so no clean marker is set over
 * the space it may leave lost. */
int fat32_link_first_cluster(struct fat32_volume *vol, struct fat32_file *f, uint32_t cluster,
                             uint32_t new_size)
{
    uint32_t bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    uint32_t dc = f->dir_cluster;
    struct fat32_chain_walk walk = FAT32_CHAIN_WALK_INIT;
    uint8_t *buf;
    int rc = -1;

    if (f->dirent_cluster >= 2 && f->dirent_cluster <= fat32_last_cluster(vol) &&
        f->dirent_offset < bytes_per_cluster && (f->dirent_offset & 31u) == 0) {
        uint32_t sector = cluster_to_sector(vol, f->dirent_cluster) + f->dirent_offset / 512u;
        uint32_t off = f->dirent_offset % 512u;

        buf = (uint8_t *)kmalloc(512);
        if (!buf)
            return -1;
        if (fat32_read_sectors_multi(vol, sector, 1, buf) != 0) {
            kfree(buf);
            return -1;
        }
        if (dirent_is_file(buf, off, f)) {
            struct fat32_dir_entry *de = (struct fat32_dir_entry *)&buf[off];

            de->first_cluster_hi = (uint16_t)(cluster >> 16);
            de->first_cluster_lo = (uint16_t)(cluster & 0xFFFF);
            if (new_size != 0) {
                de->file_size = new_size;
                fat32_stamp_modify(de);
            }
            rc = fat32_write_sectors_multi(vol, sector, 1, buf) == 0 ? 0 : FAT32_LINK_UNSURE;
            if (rc == FAT32_LINK_UNSURE)
                vol->needs_repair = 1;   /* the caller keeps the cluster: fsck reclaims it */
            kfree(buf);
            return rc;
        }
        kfree(buf);
        f->dirent_cluster = 0;    /* another file's now: the walk below finds this one */
    }

    buf = (uint8_t *)kmalloc(bytes_per_cluster);
    if (!buf)
        return -1;
    /* Match the entry by its on-disk short name: a numeric tail cannot be
     * derived from the long name. */
    while (dc >= 2 && dc < FAT32_EOC) {
        uint32_t sec, di;

        if (fat32_chain_visit(vol, dc, &walk) != 0)
            break;     /* a cyclic or out-of-range chain: not linked */
        sec = cluster_to_sector(vol, dc);
        if (fat32_read_sectors_multi(vol, sec, vol->bpb.sectors_per_cluster, buf) != 0)
            break;
        for (di = 0; di < bytes_per_cluster; di += 32) {
            struct fat32_dir_entry *de = (struct fat32_dir_entry *)&buf[di];
            int j;

            if (de->name[0] == 0x00)
                goto out;
            if (de->name[0] == 0xE5 || de->attr == FAT32_ATTR_LFN)
                continue;
            for (j = 0; j < 11 && de->name[j] == f->sfn[j]; j++)
                ;
            if (j < 11)
                continue;
            de->first_cluster_hi = (uint16_t)(cluster >> 16);
            de->first_cluster_lo = (uint16_t)(cluster & 0xFFFF);
            if (new_size != 0) {
                de->file_size = new_size;
                fat32_stamp_modify(de);
            }
            f->dirent_cluster = dc;
            f->dirent_offset = di;
            rc = fat32_write_sectors_multi(vol, sec + di / 512u, 1, buf + (di / 512u) * 512u) == 0
               ? 0 : FAT32_LINK_UNSURE;
            if (rc == FAT32_LINK_UNSURE)
                vol->needs_repair = 1;
            goto out;
        }
        dc = fat32_get_fat_entry(vol, dc);
    }
out:
    kfree(buf);
    return rc;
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

            if (fat32_read_sectors_multi(vol, sec + si, n, run) != 0)
                goto out;
            for (k = 0; k < n; k++) {
                const uint8_t *s512 = run + k * 512u;
                uint32_t off;

                for (off = 0; off < 512u; off += 32) {
                    const struct fat32_dir_entry *de = (const struct fat32_dir_entry *)&s512[off];
                    uint32_t fc;
                    int c, same = 1;

                    if (s512[off] == 0x00)
                        goto walked;
                    if (s512[off] == 0xE5 || de->attr == FAT32_ATTR_LFN || (de->attr & FAT32_ATTR_VOLUME_ID))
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

int fat32_replace_entry(struct fat32_volume *vol, struct fat32_file *f, uint32_t attributes,
                        int check_only, uint32_t *old_chain)
{
    /* buf: the sector as written; buf + 512: its read-back after a failed
     * write; buf + 1024: the sector as it was. */
    uint8_t *buf = (uint8_t *)kmalloc(1536);
    struct fat32_dir_entry *de;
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
        if (fat32_read_sectors_multi(vol, sector, 1, buf) == 0 && dirent_is_file(buf, off, f)) {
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
    __builtin_memcpy(buf + 1024, buf, 512);
    de->attr = (uint8_t)((de->attr & (FAT32_ATTR_DIRECTORY | FAT32_ATTR_VOLUME_ID)) |
                         (attributes & (FAT32_ATTR_READ_ONLY | FAT32_ATTR_HIDDEN | FAT32_ATTR_SYSTEM)) |
                         FAT32_ATTR_ARCHIVE);
    de->first_cluster_hi = 0;
    de->first_cluster_lo = 0;
    de->file_size = 0;
    fat32_stamp_modify(de);
    if (fat32_write_sectors_multi(vol, sector, 1, buf) != 0) {
        /* An error is not proof the write did not land (a device can apply it
         * and time out, or apply part of it): read the device back. The new
         * sector there is a publication; the old one leaves the file as it
         * was. Anything else (no answer, or a sector that is neither, such as
         * a torn write) means the disk may hold an entry nothing here
         * describes: the volume stops taking writes and keeps no clean
         * marker, so the next mount repairs it; the chain stays allocated. */
        int rd = vol->read_only ? -1 : blkdev_read(vol->dev, sector, 1, buf + 512);
        int is_new = rd == 0 && __builtin_memcmp(buf + 512, buf, 512) == 0;
        int is_old = rd == 0 && __builtin_memcmp(buf + 512, buf + 1024, 512) == 0;

        if (!is_new) {
            if (!is_old) {
                vol->needs_repair = 1;
                vol->read_only = 1;
                klog(LOG_ERROR, "fat32",
                     "replace: entry write at sector %u unverifiable, volume read-only until repair",
                     (uint64_t)sector);
            }
            kfree(buf);
            fat32_dir_listing_drop(vol);
            return -1;
        }
        fat32_sectors_written(vol, sector, 1, buf);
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

int fat32_update_dir_size(struct fat32_volume *vol, struct fat32_file *f, uint32_t new_size)
{
    uint32_t bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    uint8_t *cbuf;
    uint32_t cur_cluster = f->dir_cluster;
    uint32_t target_fc = f->first_cluster;
    struct fat32_chain_walk walk = FAT32_CHAIN_WALK_INIT;

    /* The recorded place first: the one sector that holds the entry, instead
     * of a walk of the directory. A read that fails says nothing about the
     * place, so it fails the update and keeps it; only an entry read back as
     * another file's sends the update to the walk. */
    if (f->dirent_cluster >= 2 && f->dirent_cluster <= fat32_last_cluster(vol) &&
        f->dirent_offset < bytes_per_cluster && (f->dirent_offset & 31u) == 0) {
        uint32_t sector = cluster_to_sector(vol, f->dirent_cluster) + f->dirent_offset / 512u;
        uint32_t off = f->dirent_offset % 512u;

        cbuf = (uint8_t *)kmalloc(512);
        if (!cbuf)
            return -1;
        if (fat32_read_sectors_multi(vol, sector, 1, cbuf) != 0) {
            kfree(cbuf);
            return -1;
        }
        if (dirent_is_file(cbuf, off, f)) {
            struct fat32_dir_entry *de = (struct fat32_dir_entry *)&cbuf[off];
            int wr;

            de->file_size = new_size;
            fat32_stamp_modify(de);
            wr = fat32_write_sectors_multi(vol, sector, 1, cbuf);
            kfree(cbuf);
            return (wr == 0) ? 0 : -1;
        }
        kfree(cbuf);
        f->dirent_cluster = 0;    /* another file's now: the walk below finds this one */
    }

    cbuf = (uint8_t *)kmalloc(bytes_per_cluster);
    if (!cbuf)
        return -1;

    while (cur_cluster >= 2 && cur_cluster < FAT32_EOC) {
        uint32_t sector;
        uint32_t i;

        if (fat32_chain_visit(vol, cur_cluster, &walk) != 0)
            break;
        sector = cluster_to_sector(vol, cur_cluster);

        if (fat32_read_sectors_multi(vol, sector, vol->bpb.sectors_per_cluster,
                                     cbuf) != 0)
            break;

        for (i = 0; i < bytes_per_cluster; i += 32) {
            struct fat32_dir_entry *de = (struct fat32_dir_entry *)&cbuf[i];
            uint32_t fc;

            if (de->name[0] == 0x00) goto upd_not_found;
            if (de->name[0] == 0xE5) continue;
            if (de->attr == FAT32_ATTR_LFN) continue;
            if (de->attr & FAT32_ATTR_VOLUME_ID) continue;

            fc = ((uint32_t)de->first_cluster_hi << 16)
               | (uint32_t)de->first_cluster_lo;

            if (fc == target_fc) {
                f->dirent_cluster = cur_cluster;
                f->dirent_offset = i;
                de->file_size = new_size;
                fat32_stamp_modify(de);
                /* Only the sector holding the entry changed: write that one. */
                int wr = fat32_write_sectors_multi(vol, sector + i / 512u, 1, cbuf + (i / 512u) * 512u);
                kfree(cbuf);
                /* The size is what makes written bytes part of the file: a
                 * caller told "0" here would report data the disk does not
                 * hold once the entry is read back. */
                return (wr == 0) ? 0 : -1;
            }
        }
        cur_cluster = fat32_get_fat_entry(vol, cur_cluster);
    }

upd_not_found:
    kfree(cbuf);
    return -1;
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

