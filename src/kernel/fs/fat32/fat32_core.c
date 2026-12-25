/* ============================================================================
 * fat32_core.c -- String helpers, sector cache, sector I/O, FAT operations
 *
 * Contains the low-level building blocks used by all other FAT32 modules:
 * string utilities, LRU sector cache, block device I/O wrappers, FAT entry
 * manipulation, cluster allocation/free, and FSInfo sector management.
 *
 * All functions take a fat32_volume* for per-volume state access.
 * ============================================================================ */

#include "fat32_internal.h"
#include "libc/string.h"
#include "kernel/kchecksum.h"
#include "kernel/mm/pmm.h"

/* The string helpers, name decoders and BPB checks live in fat32_parse.c: every decision
 * made from on-disk bytes, in one file the host fuzzer builds. */

int fat32_validate_bpb(struct fat32_volume *vol)
{
    return fat32_bpb_check(&vol->bpb, vol->sector_buf);
}

uint32_t fat32_last_cluster(const struct fat32_volume *vol)
{
    uint64_t by_fat = (uint64_t)vol->bpb.fat_size_sectors * FAT32_ENTRIES_PER_SECTOR - 1u;
    uint32_t last = fat32_bpb_last_cluster(&vol->bpb);

    return ((uint64_t)last < by_fat) ? last : (uint32_t)by_fat;
}

/* A chain walk about to read `cluster`: 0 when it is a data cluster the walk
 * has not seen come round again, -1 when it is out of range, repeats the mark
 * (Brent: a cycle of length L entered after M links is found within about
 * 2(M + L) visits), or the walk has visited more clusters than the volume
 * holds. A cyclic chain on disk ends the walk after a few reads, never after
 * a pass over the whole volume. */
int fat32_chain_visit(const struct fat32_volume *vol, uint32_t cluster, struct fat32_chain_walk *w)
{
    uint32_t last = fat32_last_cluster(vol);

    if (cluster < 2 || cluster > last || ++w->steps > last - 1u || cluster == w->mark)
        return -1;
    if (w->lam == w->power) {
        w->mark = cluster;
        w->power = (w->power <= 0x7FFFFFFFu) ? w->power * 2u : w->power;
        w->lam = 0;
    }
    w->lam++;
    return 0;
}

/* ---- Dirty volume marker (FAT[1] bit 27) ---- */

#define FAT32_CLEAN_SHUTDOWN_BIT  0x08000000  /* bit 27 of FAT[1] */

void fat32_read_dirty_marker(struct fat32_volume *vol)
{
    uint32_t fat1_entry;

    /* A marker that cannot be read is not a clean one: the unchecked reader
     * turned a failed read into end of chain, whose bit 27 is set, so the
     * volume skipped its repair and its FSInfo count was trusted. */
    /* in_use_marked only for a marker seen clear on the device: an unreadable
     * one is written by the first write of the session like a clean one. */
    vol->in_use_marked = 0;
    if (fat32_read_fat_entry(vol, 1, &fat1_entry) != 0) {
        vol->volume_dirty = 1;
        klog(LOG_WARN, "fat32", "Dirty marker unreadable -- treated as not cleanly unmounted");
        return;
    }

    /* If bit 27 is CLEAR, the volume was not cleanly unmounted */
    if ((fat1_entry & FAT32_CLEAN_SHUTDOWN_BIT) == 0) {
        vol->volume_dirty = 1;
        vol->in_use_marked = 1;
        klog(LOG_WARN, "fat32", "Dirty volume -- not cleanly unmounted");
    } else {
        vol->volume_dirty = 0;
    }
}

#define PROVED_READS_MAX 4u      /* one that went wrong costs at most two more than the two always made */

#define PROVED_RUN       128u    /* sectors compared at a time: the largest cluster, so a folder's is one request */
#define PROVED_PART      8u      /* or half of that, and so on down to a page's, as memory allows */

/* Read `n` sectors into `buf` until it and `other`, as large, hold what two reads in a row gave. */
static int read_proved_part(const struct fat32_volume *vol, uint32_t sector, uint32_t n, uint8_t *buf,
                            uint8_t *other)
{
    uint32_t reads;

    if (blkdev_read(vol->dev, sector, n, buf) != 0)
        return -1;
    for (reads = 1; reads < PROVED_READS_MAX; reads++) {
        if (blkdev_read(vol->dev, sector, n, (reads & 1u) ? other : buf) != 0)
            return -1;
        if (__builtin_memcmp(buf, other, n * 512u) == 0)
            return 0;
    }
    return -1;
}

/* Read `count` sectors of the FAT or of a folder from the device until two reads of the device in a
 * row gave the same bytes: 0, or -1 when none did or one failed. FAT has no checksum, one sector holds
 * entries or links of many files, and changing one writes all of them back. So one read that went
 * wrong would cost files the change is not of. Two reads wrong in the same way are not seen. */
int fat32_read_proved(const struct fat32_volume *vol, uint32_t sector, uint32_t count, void *buf)
{
    uint8_t one[512];
    uint32_t step = count < PROVED_RUN ? count : PROVED_RUN;
    uint32_t pages = step > PROVED_PART ? (step + PROVED_PART - 1u) / PROVED_PART : 0u;
    uint8_t *run = pages ? (uint8_t *)pmm_alloc_run(pages) : (uint8_t *)0;
    uint8_t *more;
    uint32_t done, n;
    int rc = 0;

    while (!run && pages > 1u) {
        pages = (pages + 1u) / 2u;
        step = pages * PROVED_PART;
        run = (uint8_t *)pmm_alloc_run(pages);
    }
    more = run;
    if (!run) {
        more = count > 1u ? (uint8_t *)kmalloc(PROVED_PART * 512u) : (uint8_t *)0;
        step = more ? PROVED_PART : 1u;         /* without that either, a sector at a time */
    }

    for (done = 0; done < count && rc == 0; done += n) {
        n = count - done < step ? count - done : step;
        rc = read_proved_part(vol, sector + done, n, (uint8_t *)buf + done * 512u, more ? more : one);
    }
    if (run)
        pmm_free_run(run, pages);
    else
        kfree(more);
    return rc;
}

/* Mark the volume in use on the device: FAT[1] bit 27 cleared in every FAT
 * copy, read from and written to the device directly. Going through the cache
 * would carry the cached FAT sector's pending changes out with it, ahead of the
 * data they describe. A cached copy of the sector takes the cleared bit too,
 * so its later write-back keeps it, and keeps its own dirty state. 0 once
 * every copy is on the device. */
int fat32_set_dirty_marker(struct fat32_volume *vol)
{
    uint32_t sector0 = vol->bpb.first_fat_sector;   /* FAT[1] is in the first FAT sector */
    uint8_t buf[512];
    uint32_t fi;
    int i;

    if (vol->read_only)
        return -1;
    for (fi = 0; fi < vol->bpb.num_fats; fi++) {
        uint32_t sector = sector0 + fi * vol->bpb.fat_size_sectors;
        uint32_t entry;

        if (fat32_read_proved(vol, sector, 1u, buf) != 0)
            return -1;
        memcpy(&entry, buf + 4, sizeof(entry));
        entry &= ~FAT32_CLEAN_SHUTDOWN_BIT;
        memcpy(buf + 4, &entry, sizeof(entry));
        if (blkdev_write(vol->dev, sector, 1, buf) != 0)
            return -1;
        for (i = 0; i < SCACHE_SLOTS; i++)
            if (vol->cache[i].valid && vol->cache[i].sector == sector) {
                memcpy(&entry, vol->cache[i].data + 4, sizeof(entry));
                entry &= ~FAT32_CLEAN_SHUTDOWN_BIT;
                memcpy(vol->cache[i].data + 4, &entry, sizeof(entry));
            }
    }
    __atomic_store_n(&vol->dirty_since_sync, 1, __ATOMIC_RELEASE);
    vol->in_use_marked = 1;
    vol->volume_dirty = 1;
    return 0;
}

/* Have the next mount repair the volume: the in-use marker goes to the device unless it is
 * there already, over a clean mark of the last session or one just staged. Under vol->lock.
 * A marker that could not be written leaves in_use_marked clear, so the next call tries again. */
void fat32_mark_for_repair(struct fat32_volume *vol)
{
    if (vol->in_use_marked || vol->read_only)
        return;
    vol->clean_staged = 0;
    if (fat32_set_dirty_marker(vol) != 0)
        klog(LOG_WARN, "fat32", "in-use marker not written: the next mount may skip the repair");
}

/* Ask for a repair at the next mount, under vol->lock. The device is marked at once, not at
 * shutdown: a session that only read and a clean mark a running shutdown has already staged
 * end the same way. After an error the next request and the shutdown (fat32_seal_volume)
 * write it again. Like a session's first write, it is not synced here: a power loss can
 * take it out of the device's own cache, and the next session that meets the damage asks
 * again. */
void fat32_ask_repair(struct fat32_volume *vol)
{
    vol->needs_repair = 1;
    fat32_mark_for_repair(vol);
}

/* Every write of a mounted volume to its device. The first one of a session
 * puts the in-use marker on the device before it, so a session that ends
 * without a clean marker, after a crash or with work left for repair, is
 * repaired at the next mount. A marker that cannot be written refuses the
 * write: nothing is changed on a volume the next mount would trust.
 *
 *
 * From then on until the clean marker is staged, a write of a FAT copy's first
 * sector goes out with FAT[1] bit 27 clear whatever its buffer holds: a copy
 * of that sector read before the marker (in the cache, in a caller's buffer,
 * in a mirror repair) would otherwise put the clean bit back. Once the clean
 * marker is staged its buffers are written as they are. Sealing does not open
 * that gate: a shutdown whose flush failed is sealed with nothing staged, and
 * a retry or a later sync still writes the marker first. */
static int dev_write(struct fat32_volume *vol, uint32_t sector, uint32_t count, const void *buf)
{
    const uint8_t *src = (const uint8_t *)buf;
    uint32_t fi;

    if (vol->read_only)
        return -1;
    if (vol->clean_staged)
        return blkdev_write(vol->dev, sector, count, buf);
    if (!vol->in_use_marked && fat32_set_dirty_marker(vol) != 0) {
        klog(LOG_WARN, "fat32", "in-use marker not written: sector %u not written", (uint64_t)sector);
        return -1;
    }
    for (fi = 0; fi < vol->bpb.num_fats; fi++) {
        uint32_t fs = vol->bpb.first_fat_sector + fi * vol->bpb.fat_size_sectors;
        uint8_t one[512];
        uint32_t entry;

        if (fs < sector || fs >= sector + count)
            continue;
        memcpy(&entry, src + (fs - sector) * 512u + 4u, sizeof(entry));
        if (!(entry & FAT32_CLEAN_SHUTDOWN_BIT))
            continue;
        /* Split the write around the marker's sector and send that one fixed. */
        if (fs > sector && blkdev_write(vol->dev, sector, fs - sector, src) != 0)
            return -1;
        memcpy(one, src + (fs - sector) * 512u, sizeof(one));
        entry &= ~FAT32_CLEAN_SHUTDOWN_BIT;
        memcpy(one + 4, &entry, sizeof(entry));
        if (blkdev_write(vol->dev, fs, 1, one) != 0)
            return -1;
        if (fs + 1u < sector + count)
            return dev_write(vol, fs + 1u, sector + count - fs - 1u, src + (fs + 1u - sector) * 512u);
        return 0;
    }
    return blkdev_write(vol->dev, sector, count, buf);
}

/* A write that fails can still have changed the device, so it owes a sync like any other. */
int fat32_dev_write(struct fat32_volume *vol, uint32_t sector, uint32_t count, const void *buf)
{
    int rc = dev_write(vol, sector, count, buf);

    if (!vol->read_only)
        __atomic_store_n(&vol->dirty_since_sync, 1, __ATOMIC_RELEASE);
    return rc;
}

void fat32_set_clean_marker(struct fat32_volume *vol)
{
    /* Bit 27 of FAT[1] set in each FAT copy's own 32-bit entry: the other
     * bits (the hard-error bit, the reserved high four) stay as the volume
     * has them. A FAT entry read masks the high four bits off. */
    {
        uint32_t fat_offset = 1 * 4;  /* cluster 1 */
        uint32_t fat_sector = vol->bpb.first_fat_sector + (fat_offset / 512);
        uint32_t entry_offset = fat_offset % 512;
        uint32_t fi;

        for (fi = 0; fi < vol->bpb.num_fats; fi++) {
            uint32_t sector = fat_sector + fi * vol->bpb.fat_size_sectors;

            if (fat32_read_sector(vol, sector, vol->sector_buf) != 0)
                return;

            *(uint32_t *)&vol->sector_buf[entry_offset] |= FAT32_CLEAN_SHUTDOWN_BIT;

            if (fat32_write_sector(vol, sector, vol->sector_buf) != 0)
                return;
        }
    }
    vol->in_use_marked = 0;   /* staged clean; fat32_mark_dirty marks it in use again */
    vol->clean_staged = 1;
}

/* ---- Dual-FAT compare and repair ---- */

/* Compare FAT1 with its mirror. With `fix`, a mismatched FAT2 sector is
 * rewritten from FAT1; without it nothing is written. Returns -1 when a sector
 * could not be read (the comparison is incomplete), otherwise the number of
 * mismatched sectors still wrong afterwards: every mismatch without `fix`, or
 * each repair write that failed. `flags` is FAT32_CMP_FIX (repair) and
 * FAT32_CMP_STOP: a caller that refuses an incomplete comparison anyway (fsck)
 * stops at the first unreadable sector or failed repair write, with -1,
 * instead of going through the rest. */
int fat32_compare_repair_fats(struct fat32_volume *vol, int flags)
{
    uint32_t run_max = PROVED_RUN;      /* sectors of each copy compared at a time */
    int fix = (flags & FAT32_CMP_FIX) != 0;
    uint32_t fat_size = vol->bpb.fat_size_sectors;
    uint32_t fat1_base = vol->bpb.first_fat_sector;
    uint32_t fat2_base = fat1_base + fat_size;
    uint32_t mismatch_count = 0;
    uint32_t unrepaired = 0;
    uint32_t alone = 0;         /* before this sector they are read one at a time */
    int unreadable = 0;
    uint32_t s, n, k;
    uint8_t one[2][512];
    uint8_t *run, *buf1, *buf2;

    if (vol->bpb.num_fats < 2)
        return 0;
    /* The copies are compared as the disk has them, so the disk first gets what is owed. */
    if (fix && scache_flush_all(vol) != 0)
        return -1;
    if (fix)
        vol->fat_gen++;     /* a repair may rewrite the first FAT */
    run = fat_size > 1u ? (uint8_t *)pmm_alloc_run(2u * run_max / PROVED_PART) : (uint8_t *)0;
    while (fat_size > 1u && !run && run_max > PROVED_PART / 2u) {   /* down to one page, half for each copy */
        run_max /= 2u;
        run = (uint8_t *)pmm_alloc_run(2u * run_max / PROVED_PART);
    }
    buf1 = run ? run : one[0];
    buf2 = run ? run + run_max * 512u : one[1];

    for (s = 0; s < fat_size; s += n) {
        n = !run || s < alone ? 1u : fat_size - s < run_max ? fat_size - s : run_max;

        /* One wrong read is no mismatch, nor does it hide one, and a repair writes the whole of
         * one copy over the other: both are read until two reads agree. */
        if (fat32_read_proved(vol, fat1_base + s, n, buf1) != 0 ||
            fat32_read_proved(vol, fat2_base + s, n, buf2) != 0) {
            if (n > 1u && !(flags & FAT32_CMP_STOP)) {
                alone = s + n;      /* the good sectors of the run still count */
                n = 0;
                continue;
            }
            klog(LOG_WARN, "fat32", "FAT compare: unreadable from sector %u on, of %u", (uint64_t)s, (uint64_t)n);
            unreadable = 1;
            if (flags & FAT32_CMP_STOP)
                break;
            continue;
        }

        for (k = 0; k < n; k++) {
            if (__builtin_memcmp(buf1 + k * 512u, buf2 + k * 512u, 512u) == 0)
                continue;
            mismatch_count++;
            if (!fix) {
                klog(LOG_WARN, "fat32", "FAT mismatch at sector %u (not repaired)", (uint64_t)s + k);
                unrepaired++;
                continue;
            }
            klog(LOG_WARN, "fat32", "FAT mismatch at sector %u -- repairing FAT2", (uint64_t)s + k);
            /* The cache takes the new bytes too: a copy it kept would be written back whole with
             * the next change of a neighbour, and undo this. */
            if (fat32_write_sectors_multi(vol, fat2_base + s + k, 1, buf1 + k * 512u) != 0) {
                klog(LOG_WARN, "fat32", "FAT2 repair write failed at sector %u", (uint64_t)s + k);
                unrepaired++;
                if (flags & FAT32_CMP_STOP) {
                    unreadable = 1;     /* the comparison ends here, incomplete */
                    break;
                }
            }
        }
        if (unreadable && (flags & FAT32_CMP_STOP))
            break;
    }
    if (run)
        pmm_free_run(run, 2u * run_max / PROVED_PART);

    if (mismatch_count > 0) {
        klog(LOG_WARN, "fat32",
             "FAT compare: %u mismatched sectors, %u still wrong",
             (uint64_t)mismatch_count, (uint64_t)unrepaired);
    }
    if (unreadable)
        return -1;
    return (int)unrepaired;
}

/* ---- Sector cache (LRU with dirty tracking) ---- */

static scache_entry_t *scache_lookup(struct fat32_volume *vol, uint32_t sector)
{
    int i;
    for (i = 0; i < SCACHE_SLOTS; i++) {
        if (vol->cache[i].valid && vol->cache[i].sector == sector) {
            vol->cache[i].last_access = ++vol->cache_access;
            return &vol->cache[i];
        }
    }
    return (scache_entry_t *)0;
}

/* Accesses since slot `i` was last used: right across the counter's wrap, where the newest
 * slot has the smallest number. */
static uint32_t scache_age(const struct fat32_volume *vol, int i)
{
    return vol->cache_access - vol->cache[i].last_access;
}

/* A slot for a read: a free one, or the least recently used clean one. A read
 * never writes a dirty sector back, so a read cannot fail on a write-back of
 * a writer's sector, nor order it on the device; with every slot dirty the
 * read goes around the cache. */
static scache_entry_t *scache_evict_clean(struct fat32_volume *vol)
{
    int i;
    int lru_idx = -1;
    uint32_t oldest = 0;

    for (i = 0; i < SCACHE_SLOTS; i++) {
        if (!vol->cache[i].valid)
            return &vol->cache[i];
        if (!vol->cache[i].dirty && (lru_idx < 0 || scache_age(vol, i) > oldest)) {
            oldest = scache_age(vol, i);
            lru_idx = i;
        }
    }
    if (lru_idx < 0)
        return (scache_entry_t *)0;
    vol->cache[lru_idx].valid = 0;
    return &vol->cache[lru_idx];
}

enum { SCACHE_OWED, SCACHE_LANDED, SCACHE_LET_GO };
static int scache_after_failure(struct fat32_volume *vol, scache_entry_t *e, int let_go, uint8_t *disk, int *seen);
static int scache_write_blocked(const struct fat32_volume *vol);

/* 1 when the last write of a slot failed, for its writer or to free the slot. */
static int scache_failing(const scache_entry_t *e)
{
    return e->dirty && (e->stuck || e->told);
}

/* The slot to take next: a free one, else the least recently used, those whose last write
 * failed after all others and, with `clean_first`, clean ones before any other. */
static int scache_oldest(const struct fat32_volume *vol, int clean_first)
{
    int i, best = 0, best_rank = 3;

    for (i = 0; i < SCACHE_SLOTS; i++) {
        const scache_entry_t *e = &vol->cache[i];
        int rank = scache_failing(e) ? 2 : clean_first && e->dirty;

        if (!e->valid)
            return i;
        if (rank < best_rank || (rank == best_rank && scache_age(vol, i) > scache_age(vol, best))) {
            best = i;
            best_rank = rank;
        }
    }
    return best;
}

int scache_has_room(const struct fat32_volume *vol, int slots)
{
    int i;

    for (i = 0; i < SCACHE_SLOTS; i++)
        slots -= !vol->cache[i].valid || !vol->cache[i].dirty;
    return slots <= 0;
}

static scache_entry_t *scache_evict(struct fat32_volume *vol)
{
    int clean_first = 0, retried = 0;

    /* A dirty sector whose write fails stays cached and dirty: dropping it would lose the
     * only copy. The next choice is then a clean slot, which costs no device I/O, and with
     * none the next oldest. Slots whose last write failed come last and one is asked a call,
     * in turn, so a device that recovers gives them up and one that does not is not asked
     * for all of them every time. */
    for (;;) {
        scache_entry_t *e = &vol->cache[scache_oldest(vol, clean_first)];
        uint8_t disk[512];
        int seen;

        if (!e->valid)
            return e;
        if (scache_failing(e) && retried++)
            break;
        if (!e->dirty || fat32_dev_write(vol, e->sector, 1, e->data) == 0 ||
            (!scache_write_blocked(vol) && scache_after_failure(vol, e, 0, disk, &seen) == SCACHE_LANDED)) {
            e->dirty = 0;
            e->valid = 0;
            return e;
        }
        klog(LOG_ERROR, "fat32", "Write-back of sector %u failed, kept in cache", (uint64_t)e->sector);
        if (scache_write_blocked(vol))
            break;          /* read-only, or no in-use marker: every other write fails too */
        e->stuck = 1;
        e->last_access = ++vol->cache_access;
        clean_first = 1;
    }
    return (scache_entry_t *)0;
}

/* A failed write that every later write of this volume would fail the same
 * way: the volume turned read-only, or the in-use marker each write waits for
 * could not be written. A flush stops there rather than retrying the marker
 * once per sector, which a failing device answers slowly every time. */
static int scache_write_blocked(const struct fat32_volume *vol)
{
    return vol->read_only || (!vol->in_use_marked && !vol->clean_staged);
}

void scache_keep_in_memory(struct fat32_volume *vol)
{
    int i;

    for (i = 0; i < SCACHE_SLOTS; i++)
        if (vol->cache[i].valid && vol->cache[i].dirty)
            vol->cache[i].dirty = SCACHE_MEMORY_ONLY;
}

/* What a slot whose write failed still owes, by what the device holds now. The same bytes:
 * the write landed. A directory sector where every entry that differs is dead here, and
 * there a dead one or a long-name slot with no file: nothing depends on it, and with
 * `let_go` the device's bytes are taken. Anything else, or a failed read, is owed. `disk`
 * gets the device's bytes when `*seen`. What it answers frees clusters, or takes a new name back,
 * so one read of the device does not decide it (fat32_read_proved). */
static int scache_after_failure(struct fat32_volume *vol, scache_entry_t *e, int let_go, uint8_t *disk, int *seen)
{
    uint32_t i;

    *seen = fat32_read_proved(vol, e->sector, 1u, disk) == 0;
    if (!*seen)
        return SCACHE_OWED;
    if (__builtin_memcmp(e->data, disk, 512) == 0) {
        e->dirty = 0;
        return SCACHE_LANDED;
    }
    if (!e->dir || !let_go)
        return SCACHE_OWED;
    for (i = 0; i < 512u; i += 32u) {
        int dead = e->data[i] == 0x00 || e->data[i] == 0xE5;
        int no_file = disk[i] == 0x00 || disk[i] == 0xE5 || disk[i + 11u] == FAT32_ATTR_LFN;

        if (__builtin_memcmp(&e->data[i], &disk[i], 32) != 0 && !(dead && no_file))
            return SCACHE_OWED;
    }
    e->valid = 0;               /* the next use reads it anew */
    e->dirty = 0;
    return SCACHE_LET_GO;
}

/* Write every modified slot back. One that fails is judged once, here, for every caller
 * (scache_after_failure). The flush that first fails over a directory sector returns -1,
 * let go or owed, because its writer may be staging those bytes. A later one belongs to
 * another operation and fails over it only with `all`. So does a FAT sector that only frees
 * clusters: no file needs it, and a power cut before it lands leaves them allocated. Any other
 * FAT or data sector fails every flush while it is owed: a growth records its size on the
 * strength of one. `watch` gets
 * what became of one sector, whatever the others did.
 *
 * A sector that fails nobody's flush is only retried for the volume's sake. Without `all`, the first
 * of those that fails again ends such retries, so a bad patch of the disk costs each change one
 * write and not one for every sector owed; the next flush starts after it. */
struct scache_watch {
    uint32_t sector;
    uint8_t *device;        /* 512 bytes, set with SCACHE_IS_READ */
    int      is;
};

static int scache_is_fat(const struct fat32_volume *vol, const scache_entry_t *e)
{
    return e->sector - vol->bpb.first_fat_sector < vol->bpb.num_fats * vol->bpb.fat_size_sectors;
}

/* 1 when all that a FAT sector has over the device's copy of it is clusters marked free. The
 * bytes say so, not the changes that led to them: an allocation taken back leaves nothing a
 * file needs. */
static int scache_only_frees(const struct fat32_volume *vol, const scache_entry_t *e, const uint8_t *disk)
{
    const uint32_t *mine = (const uint32_t *)e->data, *there = (const uint32_t *)disk;
    uint32_t i;

    if (!scache_is_fat(vol, e))
        return 0;
    for (i = 0; i < 128u; i++)
        if (mine[i] != there[i] && (mine[i] & 0x0FFFFFFFu) != FAT32_FREE)
            return 0;
    return 1;
}

static int scache_write_back(struct fat32_volume *vol, int all, struct scache_watch *watch)
{
    uint8_t disk[512];
    const uint32_t first = vol->cache_retry;
    uint32_t i;
    int seen, gave_up = 0;
    int rc = 0;

    for (i = 0; i < SCACHE_SLOTS; i++) {
        const uint32_t slot = (first + i) % SCACHE_SLOTS;
        scache_entry_t *e = &vol->cache[slot];
        int left, spare;

        if (!e->valid || !e->dirty || e->dirty == SCACHE_MEMORY_ONLY)
            continue;
        spare = !all && e->told && (e->dir || e->reclaim) && !(watch && e->sector == watch->sector);
        if (spare && gave_up)
            continue;
        if (fat32_dev_write(vol, e->sector, 1, e->data) == 0) {
            e->dirty = 0;
            continue;
        }
        if (scache_write_blocked(vol)) {
            if (!spare)
                return -1;
            gave_up = 1;        /* no other can be written either, and these fail nobody's flush */
            continue;
        }
        left = scache_after_failure(vol, e, 1, disk, &seen);
        if (left == SCACHE_LANDED)
            continue;
        if (spare) {
            gave_up = 1;
            vol->cache_retry = (slot + 1u) % SCACHE_SLOTS;
        }
        if (seen)
            e->reclaim = (uint8_t)scache_only_frees(vol, e, disk);
        if (watch && e->sector == watch->sector) {
            watch->is = seen ? SCACHE_IS_READ : SCACHE_IS_UNKNOWN;
            if (seen)
                __builtin_memcpy(watch->device, disk, sizeof(disk));
        }
        /* Clusters to be marked free are nobody's: only a flush of everything reports them. */
        if ((!e->reclaim && !(e->dir && e->told)) || (all && left == SCACHE_OWED))
            rc = -1;
        e->told = 1;
    }
    return rc;
}

int scache_flush(struct fat32_volume *vol)
{
    return scache_write_back(vol, 0, (struct scache_watch *)0);
}

int scache_flush_watch(struct fat32_volume *vol, uint32_t sector, uint8_t *device)
{
    struct scache_watch watch = { sector, device, SCACHE_IS_WRITTEN };
    const scache_entry_t *e;

    (void)scache_write_back(vol, 0, &watch);
    e = scache_lookup(vol, sector);
    /* A flush that stopped before this sector, as on a read-only volume, has not asked. */
    if (watch.is == SCACHE_IS_WRITTEN && e && e->dirty)
        watch.is = fat32_read_proved(vol, sector, 1u, device) == 0 ? SCACHE_IS_READ : SCACHE_IS_UNKNOWN;
    return watch.is;
}

int scache_flush_all(struct fat32_volume *vol)
{
    return scache_write_back(vol, 1, (struct scache_watch *)0);
}

void scache_told(struct fat32_volume *vol, uint32_t sector)
{
    scache_entry_t *e = scache_lookup(vol, sector);

    if (e && e->dir)
        e->told = 1;
}

int scache_sector_owed(struct fat32_volume *vol, uint32_t sector)
{
    scache_entry_t *e = scache_lookup(vol, sector);
    uint8_t disk[512];
    int seen;

    if (!e || !e->dirty)
        return 0;
    return e->dirty == SCACHE_MEMORY_ONLY || scache_after_failure(vol, e, 0, disk, &seen) != SCACHE_LANDED;
}

int scache_fat_owed(const struct fat32_volume *vol)
{
    int i;

    for (i = 0; i < SCACHE_SLOTS; i++)
        if (vol->cache[i].valid && vol->cache[i].dirty && scache_is_fat(vol, &vol->cache[i]))
            return 1;
    return 0;
}

void scache_keep_sector_in_memory(struct fat32_volume *vol, uint32_t sector)
{
    scache_entry_t *e = scache_lookup(vol, sector);

    if (e && e->dirty)
        e->dirty = SCACHE_MEMORY_ONLY;
}

int scache_entries_still_owed(struct fat32_volume *vol, uint32_t sector, uint32_t offset, uint32_t count)
{
    const scache_entry_t *e = scache_lookup(vol, sector);
    uint8_t disk[512];
    int is;

    if (!e || !e->dirty || e->dirty == SCACHE_MEMORY_ONLY || !e->dir || offset + count * 32u > 512u)
        return 0;
    if (fat32_read_proved(vol, sector, 1u, disk) == 0 &&
        __builtin_memcmp(&disk[offset], &e->data[offset], count * 32u) == 0)
        return 0;
    is = scache_flush_watch(vol, sector, disk);
    e = scache_lookup(vol, sector);
    if (is == SCACHE_IS_WRITTEN || !e)
        return 0;
    return is != SCACHE_IS_READ || __builtin_memcmp(&disk[offset], &e->data[offset], count * 32u) != 0;
}

int scache_long_name_owed(const struct fat32_volume *vol, uint8_t sum)
{
    uint32_t i, at;

    for (i = 0; i < SCACHE_SLOTS; i++) {
        const scache_entry_t *e = &vol->cache[i];

        if (!e->valid || !e->dir || !e->dirty || e->dirty == SCACHE_MEMORY_ONLY)
            continue;
        for (at = 0; at < 512u; at += 32u) {
            const uint8_t *slot = &e->data[at];

            if (slot[0] != 0x00 && slot[0] != 0xE5 && slot[11] == FAT32_ATTR_LFN && slot[13] == sum)
                return 1;
        }
    }
    return 0;
}

/* The sync itself takes no lock of this volume. It leaves dirty_since_sync alone: that belongs
 * to fat32_device_sync, whose sync_mutex is not taken here. */
int fat32_device_order(struct fat32_volume *vol)
{
    return blkdev_sync(vol->dev);
}

/* Forget what the cache holds of a freed cluster: nothing reaches it, so a write of it that
 * failed is owed to nobody, and must not fail the flush of another file. */
static void scache_forget_cluster(struct fat32_volume *vol, uint32_t cluster)
{
    uint32_t first = cluster_to_sector(vol, cluster);
    int i;

    for (i = 0; i < SCACHE_SLOTS; i++) {
        scache_entry_t *e = &vol->cache[i];

        if (e->valid && e->dirty != SCACHE_MEMORY_ONLY && e->sector - first < vol->bpb.sectors_per_cluster) {
            e->valid = 0;
            e->dirty = 0;
        }
    }
}

void scache_invalidate(struct fat32_volume *vol)
{
    int i;
    int blocked = 0;
    for (i = 0; i < SCACHE_SLOTS; i++) {
        if (!blocked && vol->cache[i].valid && vol->cache[i].dirty &&
            fat32_dev_write(vol, vol->cache[i].sector, 1, vol->cache[i].data) != 0)
            blocked = scache_write_blocked(vol);
        vol->cache[i].valid = 0;
        vol->cache[i].dirty = 0;
    }
    vol->cache_access = 0;
}

/* ---- Block device I/O (cached) ---- */

int fat32_read_sector(struct fat32_volume *vol, uint32_t sector, void *buf)
{
    scache_entry_t *e = scache_lookup(vol, sector);
    uint8_t *dst = (uint8_t *)buf;
    int i;

    if (e) {
        for (i = 0; i < 512; i++)
            dst[i] = e->data[i];
        return 0;
    }

    e = scache_evict_clean(vol);
    if (!e) {
        /* Cache full of dirty sectors: read around it. */
        return fat32_read_proved(vol, sector, 1u, dst);
    }
    if (fat32_read_proved(vol, sector, 1u, e->data) != 0)
        return -1;

    e->sector      = sector;
    e->valid       = 1;
    e->dirty       = 0;
    e->dir         = 0;
    e->told        = 0;
    e->reclaim     = 0;
    e->stuck       = 0;
    e->last_access = ++vol->cache_access;

    for (i = 0; i < 512; i++)
        dst[i] = e->data[i];

    return 0;
}

static void read_overlay(struct fat32_volume *vol, uint32_t sector, uint32_t count, void *buf);

int fat32_read_sectors_multi(struct fat32_volume *vol, uint32_t sector,
                              uint32_t count, void *buf)
{
    if (blkdev_read(vol->dev, sector, count, buf) != 0)
        return -1;
    read_overlay(vol, sector, count, buf);
    return 0;
}

int fat32_read_dir_sectors(struct fat32_volume *vol, uint32_t sector, uint32_t count, void *buf)
{
    if (fat32_read_proved(vol, sector, count, buf) != 0)
        return -1;
    read_overlay(vol, sector, count, buf);
    return 0;
}

static void read_overlay(struct fat32_volume *vol, uint32_t sector, uint32_t count, void *buf)
{
    int i;

    /* Cache coherence: the sector cache may hold NEWER (dirty) copies of
     * sectors in this range (fat32_write_sector path). Overlay them, or
     * the caller merges data into stale disk content. */
    for (i = 0; i < SCACHE_SLOTS; i++) {
        scache_entry_t *e = &vol->cache[i];
        if (e->valid && e->sector >= sector &&
            e->sector < sector + count) {
            uint8_t *dst = (uint8_t *)buf + ((e->sector - sector) * 512u);
            memcpy(dst, (const void *)e->data, 512);
        }
    }
}

int fat32_write_sector(struct fat32_volume *vol, uint32_t sector,
                        const void *buf)
{
    scache_entry_t *e = scache_lookup(vol, sector);
    const uint8_t *src = (const uint8_t *)buf;
    int i;

    if (vol->read_only)
        return -1;
    if (!e) {
        e = scache_evict(vol);
        if (!e)
            return -1;
        e->sector = sector;
        e->valid  = 1;
    }

    for (i = 0; i < 512; i++)
        e->data[i] = src[i];

    e->dirty       = 1;
    e->dir         = 0;
    e->told        = 0;
    e->reclaim     = 0;
    e->stuck       = 0;
    e->last_access = ++vol->cache_access;

    return 0;
}

int fat32_write_dir_sector(struct fat32_volume *vol, uint32_t sector, const void *buf)
{
    if (fat32_write_sector(vol, sector, buf) != 0)
        return -1;
    scache_lookup(vol, sector)->dir = 1;
    return 0;
}

int fat32_write_sectors_multi(struct fat32_volume *vol, uint32_t sector,
                               uint32_t count, const void *buf)
{
    int i;

    if (fat32_dev_write(vol, sector, count, buf) != 0) {
        /* Some of it may have landed: a clean copy in the cache is what the device held before. */
        for (i = 0; i < SCACHE_SLOTS; i++)
            if (vol->cache[i].valid && !vol->cache[i].dirty && vol->cache[i].sector - sector < count)
                vol->cache[i].valid = 0;
        return -1;
    }
    fat32_sectors_written(vol, sector, count, buf);
    return 0;
}

void fat32_sectors_written(struct fat32_volume *vol, uint32_t sector, uint32_t count, const void *buf)
{
    int i;

    /* Cache coherence: stale DIRTY entries for these sectors (e.g. the
     * fat32_zero_cluster zeros of a fresh cluster) would later flush
     * OVER this direct write (2026-06-12 incident: freshly created files
     * read back as all-zeros depending on cache pressure). Sync
     * overlapping entries to the written content and mark clean. */
    for (i = 0; i < SCACHE_SLOTS; i++) {
        scache_entry_t *e = &vol->cache[i];
        if (e->valid && e->sector >= sector &&
            e->sector < sector + count) {
            const uint8_t *src =
                (const uint8_t *)buf + ((e->sector - sector) * 512u);
            memcpy((void *)e->data, src, 512);
            e->dirty = 0;
        }
    }
    __atomic_store_n(&vol->dirty_since_sync, 1, __ATOMIC_RELEASE);
}

/* ---- FAT entry manipulation ---- */

/* Read one FAT1 entry. Returns 0 and stores the 28-bit value in *out, or -1
 * when its sector could not be read. Callers that decide what is reachable
 * (fsck) must use this: a failed read is not the end of a chain. */
int fat32_read_fat_entry(struct fat32_volume *vol, uint32_t cluster, uint32_t *out)
{
    uint32_t fat_offset = cluster * 4;
    uint32_t fat_sector = vol->bpb.first_fat_sector + (fat_offset / 512);
    uint32_t entry_offset = fat_offset % 512;

    uint8_t buf[512];   /* private: a lock-free reader shares vol->sector_buf with no one */

    if (fat32_read_sector(vol, fat_sector, buf) != 0)
        return -1;
    *out = *(uint32_t *)&buf[entry_offset] & 0x0FFFFFFF;
    return 0;
}

/* Unchecked form: a failed read reads as end of chain, which stops a reader
 * safely but must never feed a decision to free clusters. */
uint32_t fat32_get_fat_entry(struct fat32_volume *vol, uint32_t cluster)
{
    uint32_t val;

    if (fat32_read_fat_entry(vol, cluster, &val) != 0)
        return FAT32_EOC;
    return val;
}

/* Write `value` into every FAT copy. 0 on success; -1 when nothing changed
 * (the first copy failed); FAT32_SET_PARTIAL when an earlier copy changed and
 * a later one failed, so the copies now disagree. */
static int fat32_set_fat_entry_gen(struct fat32_volume *vol, uint32_t cluster,
                                   uint32_t value, int keep_gen);

int fat32_set_fat_entry(struct fat32_volume *vol, uint32_t cluster,
                         uint32_t value)
{
    return fat32_set_fat_entry_gen(vol, cluster, value, 0);
}

int fat32_set_fat_link(struct fat32_volume *vol, uint32_t cluster, uint32_t value)
{
    return fat32_set_fat_entry_gen(vol, cluster, value, 1);
}

int fat32_cut_chain(struct fat32_volume *vol, uint32_t head, uint32_t last)
{
    fat32_forget_chain(vol, head);
    return fat32_set_fat_entry_gen(vol, last, 0x0FFFFFFF, 1);
}

static int fat32_set_fat_entry_gen(struct fat32_volume *vol, uint32_t cluster,
                                   uint32_t value, int keep_gen)
{
    uint32_t fat_offset = cluster * 4;
    uint32_t entry_offset = fat_offset % 512;
    uint32_t fat_relative_sector = fat_offset / 512;
    uint32_t existing;
    uint32_t fi;

    for (fi = 0; fi < vol->bpb.num_fats; fi++) {
        uint32_t fat_sector = vol->bpb.first_fat_sector
                            + fi * vol->bpb.fat_size_sectors
                            + fat_relative_sector;
        const scache_entry_t *e;
        int needed;     /* an unwritten change of the sector is one a file needs */

        if (fat32_read_sector(vol, fat_sector, vol->sector_buf) != 0)
            return fi ? FAT32_SET_PARTIAL : -1;
        e = scache_lookup(vol, fat_sector);
        needed = value != FAT32_FREE || (e && e->dirty && !e->reclaim);

        existing = *(uint32_t *)&vol->sector_buf[entry_offset];
        /* Marking a free cluster allocated changes no chain; anything else
         * may, so every proven chain is checked again (fat32_file). */
        if (fi == 0 && !keep_gen && (existing & 0x0FFFFFFF) != FAT32_FREE)
            vol->fat_gen++;
        existing = (existing & 0xF0000000) | (value & 0x0FFFFFFF);
        *(uint32_t *)&vol->sector_buf[entry_offset] = existing;

        if (fat32_write_sector(vol, fat_sector, vol->sector_buf) != 0)
            return fi ? FAT32_SET_PARTIAL : -1;
        scache_lookup(vol, fat_sector)->reclaim = (uint8_t)!needed;
    }

    return 0;
}

/* Read the FAT entry for `cluster`, distinguishing a real value from an
 * I/O failure: returns 0 and writes *out on success, -1 on FAT read
 * error. fat32_get_fat_entry returns FAT32_EOC on read failure, which a
 * tri-state chain walk MUST NOT confuse with a genuine end-of-chain --
 * doing so would report "absent" on a degraded FAT read and let a
 * duplicate dirent through. */
int fat32_next_cluster_checked(struct fat32_volume *vol, uint32_t cluster,
                               uint32_t *out)
{
    uint32_t fat_offset = cluster * 4;
    uint32_t fat_sector = vol->bpb.first_fat_sector + (fat_offset / 512);
    uint32_t entry_offset = fat_offset % 512;

    uint8_t buf[512];   /* private: a walk never takes or dirties a cache slot */

    if (fat32_read_sector(vol, fat_sector, buf) != 0)
        return -1;
    *out = (*(uint32_t *)&buf[entry_offset]) & 0x0FFFFFFF;
    /* A link that is neither a data cluster nor an end of chain (a bad or
     * reserved marker, a cluster past the volume) is no successor: a caller
     * turning it into a sector would wrap into the FAT or past the disk. Free
     * and 1 stay what they always read as, the end of a chain. *out holds the
     * link whenever it was read, refused or not, and is untouched when the
     * read failed. */
    if (*out > fat32_last_cluster(vol) && *out < FAT32_EOC)
        return -1;
    return 0;
}

uint32_t cluster_to_sector(struct fat32_volume *vol, uint32_t cluster)
{
    return vol->bpb.first_data_sector
         + (cluster - 2) * vol->bpb.sectors_per_cluster;
}

/* ---- FSInfo sector I/O ---- */

int fat32_fsinfo_read(struct fat32_volume *vol, uint8_t *buf, uint32_t *count, uint32_t *next)
{
    uint32_t sector = vol->bpb.fs_info_sector;

    if (sector < 1u || sector >= vol->bpb.reserved_sectors)
        return 0;
    /* twice, so one passing error loses nothing */
    if (fat32_read_sector(vol, sector, buf) != 0 && fat32_read_sector(vol, sector, buf) != 0)
        return -1;
    if (fat32_parse_fsinfo(buf, &vol->bpb, count, next))
        return 1;
    /* Its bytes are something else's: the volume has no FSInfo from here on, and no
     * write of one is owed. */
    klog(LOG_WARN, "fat32", "FSInfo: invalid signatures, full FAT scan mode");
    vol->bpb.fs_info_sector = 0;
    vol->fsinfo_valid = 0;
    vol->fsinfo_unread = 0;
    vol->fsinfo_dirty = 0;
    vol->fsinfo_failed = 0;
    return 0;
}

int fat32_fsinfo_flush(struct fat32_volume *vol)
{
    uint8_t buf[512];
    uint32_t ignored_count, ignored_next;
    int rc;

    /* FSInfo is a hint. A volume mounted without a write path keeps a
     * recounted hint in memory rather than fail every flush and close over
     * it. A volume forced read-only later (an unverifiable replace) does not:
     * its pending count was meant for the disk, so the flush still fails. */
    if (vol->mounted_read_only)
        return 0;
    /* A sector the mount could not read is owed a write: its old count may still be on
     * the disk. The kept count (or "unknown") goes over it, and the clean marker is
     * withheld until that lands. */
    if (!vol->fsinfo_unread && !(vol->fsinfo_valid && vol->fsinfo_dirty))
        return 0;

    /* One that cannot be read is never made new: nothing says what its bytes are. */
    rc = fat32_fsinfo_read(vol, buf, &ignored_count, &ignored_next);
    if (rc != 1) {
        vol->fsinfo_failed = rc < 0;
        return rc;
    }
    *(uint32_t *)&buf[488] = vol->fsinfo_free_count;
    *(uint32_t *)&buf[492] = vol->fsinfo_next_free;

    /* Past the cache: a hint that cannot be written must not stay there as a write
     * every later operation's flush retries, and fails on. A failure leaves the write
     * owed: the next flush makes it, and fat32_mark_clean withholds the clean marker
     * until it does. The copy in the backup boot area is left as it was formatted: the
     * FAT specification keeps only this one up to date. */
    if (fat32_write_sectors_multi(vol, vol->bpb.fs_info_sector, 1, buf) != 0) {
        vol->fsinfo_failed = 1;
        return -1;
    }
    vol->fsinfo_valid = 1;
    vol->fsinfo_unread = 0;
    vol->fsinfo_dirty = 0;
    vol->fsinfo_failed = 0;
    return 0;
}

/* ---- Full FAT scan for free cluster count ---- */

/* The FAT1 entry of `cluster` for a scan that goes through the FAT in order. A FAT sector is
 * read from the device once per pass over it (until two reads agree), and the scan reads ahead,
 * as many sectors as it has already gone through without a gap (1, 1, 2, 4 and so on to
 * PROVED_RUN), so a short scan reads what it needs and a walk of the whole FAT is few requests.
 * What the cache holds is the answer. Where a run cannot be read, its sectors are read one by
 * one, and a cached one not at all; without memory for a run every sector is. 0, or -1 when it cannot be read.
 * Each pass begins with fat32_fat_scan_begin, which names its last cluster: nothing behind that
 * is read, and nothing an earlier pass met counts. The cursor ends with fat32_fat_scan_end. */
void fat32_fat_scan_begin(struct fat32_fat_scan *scan, uint32_t last)
{
    scan->last = last;
    scan->first = 0;
    scan->count = 0;
    scan->gone = 0;
    scan->alone_to = 0;
}

int fat32_fat_scan_entry(struct fat32_volume *vol, struct fat32_fat_scan *scan, uint32_t cluster,
                         uint32_t *out)
{
    uint32_t fs = vol->bpb.first_fat_sector + cluster / FAT32_ENTRIES_PER_SECTOR;

    if (scan->count == 0 || fs < scan->first || fs - scan->first >= scan->count) {
        uint32_t left = vol->bpb.first_fat_sector + scan->last / FAT32_ENTRIES_PER_SECTOR - fs + 1u;
        uint32_t want;

        if (scan->count == 0 || fs != scan->first + scan->count)
            scan->gone = 0;
        want = scan->gone != 0 && fs >= scan->alone_to ? scan->gone : 1u;
        if (want > 1u && !scan->run && !scan->no_run) {
            scan->pages = PROVED_RUN / PROVED_PART;
            scan->run = (uint8_t *)pmm_alloc_run(scan->pages);
            while (!scan->run && scan->pages > 1u) {
                scan->pages /= 2u;
                scan->run = (uint8_t *)pmm_alloc_run(scan->pages);
            }
            scan->no_run = !scan->run;
        }
        if (!scan->run)
            want = 1u;
        else if (want > scan->pages * PROVED_PART)
            want = scan->pages * PROVED_PART;
        if (want > left)
            want = left;
        scan->first = fs;
        scan->count = 0;
        if (want > 1u && fat32_read_dir_sectors(vol, fs, want, scan->run) == 0) {
            scan->held = scan->run;
        } else {
            const scache_entry_t *e = scache_lookup(vol, fs);

            if (want > 1u) {
                scan->gone = 0;
                scan->alone_to = fs + want;     /* a bad sector in there is met once more, not in every run up to it */
            }
            if (e)
                memcpy(scan->one, e->data, 512);
            else if (fat32_read_proved(vol, fs, 1u, scan->one) != 0)
                return -1;
            scan->held = scan->one;
            want = 1u;
        }
        scan->count = want;
        scan->gone += want;
    }
    *out = ((const uint32_t *)(scan->held + (fs - scan->first) * 512u))[cluster % FAT32_ENTRIES_PER_SECTOR]
         & 0x0FFFFFFF;
    return 0;
}

void fat32_fat_scan_end(struct fat32_fat_scan *scan)
{
    if (scan->run)
        pmm_free_run(scan->run, scan->pages);
    scan->run = (uint8_t *)0;
    scan->count = 0;
}

/* ---- The rename record (struct fat32_rename_record) ---- */

static uint32_t rename_record_sum(const struct fat32_rename_record *rec)
{
    return kcrc32(rec, __builtin_offsetof(struct fat32_rename_record, sum));
}

int fat32_rename_record_read(struct fat32_volume *vol, struct fat32_rename_record *rec)
{
    uint32_t count, next;
    uint8_t buf[512];

    if (fat32_fsinfo_read(vol, buf, &count, &next) != 1)
        return 0;
    __builtin_memcpy(rec, buf + FAT32_RENAME_OFFSET, sizeof(*rec));
    return rec->magic == FAT32_RENAME_MAGIC && rec->sum == rename_record_sum(rec);
}

/* 1 when the device was asked to write it, whatever came of that. */
static int rename_record_put(struct fat32_volume *vol, const struct fat32_rename_record *rec)
{
    uint32_t count, next;
    uint8_t buf[512];
    int rc = fat32_fsinfo_read(vol, buf, &count, &next);

    if (rc != 1) {
        vol->fsinfo_failed = rc < 0;
        return 0;
    }
    __builtin_memcpy(buf + FAT32_RENAME_OFFSET, rec, sizeof(*rec));
    if (fat32_write_sectors_multi(vol, vol->bpb.fs_info_sector, 1, buf) != 0) {
        vol->fsinfo_failed = 1;
        klog(LOG_WARN, "fat32", "rename: its record in the FSInfo sector could not be written");
    }
    return 1;
}

int fat32_rename_record_write(struct fat32_volume *vol, const struct fat32_dirent_loc *from,
                               const struct fat32_dirent_loc *to)
{
    struct fat32_rename_record rec;

    rec.magic = FAT32_RENAME_MAGIC;
    rec.from_cluster = from->cluster;
    rec.from_offset = from->byte_offset;
    rec.to_cluster = to->cluster;
    rec.to_offset = to->byte_offset;
    rec.from = from->de;
    rec.to = to->de;
    rec.sum = rename_record_sum(&rec);
    return rename_record_put(vol, &rec);
}

void fat32_rename_record_clear(struct fat32_volume *vol)
{
    static const struct fat32_rename_record none;

    (void)rename_record_put(vol, &none);
}

/* The number of free clusters, or FSINFO_UNKNOWN when a FAT sector cannot be
 * read: a count that skipped one would be wrong, and FSInfo would keep it. */
uint32_t fat32_count_free_clusters(struct fat32_volume *vol)
{
    uint32_t max_cluster;
    uint32_t cluster;
    uint32_t free_count = 0;
    struct fat32_fat_scan scan = { 0 };

    max_cluster = fat32_last_cluster(vol) + 1u;   /* one past the last usable cluster */

    fat32_fat_scan_begin(&scan, fat32_last_cluster(vol));
    for (cluster = 2; cluster < max_cluster; cluster++) {
        uint32_t val;

        if (fat32_fat_scan_entry(vol, &scan, cluster, &val) != 0) {
            free_count = FSINFO_UNKNOWN;
            break;
        }
        if (val == FAT32_FREE)
            free_count++;
    }

    fat32_fat_scan_end(&scan);
    return free_count;
}

/* ---- Free cluster allocation ---- */

static uint32_t alloc_cluster_scan(struct fat32_volume *vol, struct fat32_fat_scan *scan)
{
    uint32_t max_cluster;
    uint32_t start;
    uint32_t cluster;
    int pass;

    max_cluster = fat32_last_cluster(vol) + 1u;   /* one past the last usable cluster */

    /* The in-memory hint is kept by every allocation and free whether or not
     * the volume has a usable FSInfo sector, so it is used either way: without
     * it, growth on such a volume rescans the allocated prefix every time. */
    start = (vol->fsinfo_next_free >= 2 && vol->fsinfo_next_free < max_cluster)
          ? vol->fsinfo_next_free : 2;

    for (pass = 0; pass < 2; pass++) {
        uint32_t begin = (pass == 0) ? start : 2;
        uint32_t end   = (pass == 0) ? max_cluster : start;

        fat32_fat_scan_begin(scan, end - 1u);
        for (cluster = begin; cluster < end; cluster++) {
            uint32_t val;

            /* Each FAT sector is read once, and one that cannot be read ends
             * the allocation: entry by entry, one bad or uncacheable sector
             * cost 128 device reads (and failed write-backs) under the lock. */
            if (fat32_fat_scan_entry(vol, scan, cluster, &val) != 0)
                return 0;
            if (val == FAT32_FREE) {
                int rc;

                /* The scan reads each sector once; the cluster taken is proved free. */
                if (fat32_next_cluster_checked(vol, cluster, &val) != 0 && val == FAT32_FREE)
                    return 0;
                if (val != FAT32_FREE)
                    continue;
                rc = fat32_set_fat_entry(vol, cluster, 0x0FFFFFFF);

                /* An update that changed one FAT copy and not the other
                 * leaves the free count not saying what the FAT does. */
                if (rc != 0) {
                    /* One FAT copy now holds an allocated cluster no file
                     * reaches: the volume needs repair. */
                    if (rc == FAT32_SET_PARTIAL) {
                        fat32_free_count_lost(vol);
                        fat32_ask_repair(vol);
                    }
                    return 0;
                }

                vol->fsinfo_next_free = cluster + 1;
                if (vol->fsinfo_next_free >= max_cluster)
                    vol->fsinfo_next_free = 2;
                if (vol->fsinfo_free_count != FSINFO_UNKNOWN
                    && vol->fsinfo_free_count > 0)
                    vol->fsinfo_free_count--;
                vol->fsinfo_dirty = 1;

                return cluster;
            }
        }
    }

    return 0;
}

uint32_t fat32_alloc_cluster(struct fat32_volume *vol)
{
    struct fat32_fat_scan scan = { 0 };
    uint32_t cluster = alloc_cluster_scan(vol, &scan);

    fat32_fat_scan_end(&scan);
    return cluster;
}

/* Free the chain from `cluster`. The walk is bounded like every chain walk
 * (a cycle or an out-of-range link ends it), reads each link checked, and
 * stops at the first entry it cannot clear: an unchanged entry followed
 * again would loop forever on a cyclic chain. An entry already free ends it
 * too: a cycle has led back to a cluster this walk cleared, and counting it
 * again would overstate the free space. The free count moves only for an
 * entry actually cleared. */
/* Return one allocated cluster to the free pool and count it. An update
 * that freed it in one FAT copy and not the other leaves the free count
 * unknown (the next query counts the FAT); one that changed nothing leaves
 * it as it was. 0 or -1. */
int fat32_release_cluster(struct fat32_volume *vol, uint32_t cluster)
{
    /* Freeing moves fat_gen only through the chain's owner: fat32_free_chain
     * forgets what the files of the freed chain proved, and a cut before a
     * tail rewrote a link, which moves it (fat32_set_fat_entry). A reader of
     * any other file keeps its place. */
    int rc = fat32_set_fat_entry_gen(vol, cluster, FAT32_FREE, 1);

    /* A cluster that could not be freed stays allocated with no file
     * reaching it: the volume needs repair, so no clean marker vouches for it. */
    if (rc != 0) {
        fat32_ask_repair(vol);
        if (rc == FAT32_SET_PARTIAL)
            fat32_free_count_lost(vol);
        return -1;
    }
    scache_forget_cluster(vol, cluster);
    if (vol->fsinfo_free_count != FSINFO_UNKNOWN)
        vol->fsinfo_free_count++;
    if (cluster < vol->fsinfo_next_free)
        vol->fsinfo_next_free = cluster;
    vol->fsinfo_dirty = 1;
    return 0;
}

void fat32_free_count_lost(struct fat32_volume *vol)
{
    vol->fsinfo_free_count = FSINFO_UNKNOWN;
    vol->fsinfo_count_exact = 0;
    if (vol->fsinfo_valid)
        vol->fsinfo_dirty = 1;
}

void fat32_run_list_add(struct fat32_run_list *list, uint32_t cluster)
{
    struct fat32_run_chunk *t = list->tail;

    if (list->failed)
        return;
    if (t && t->n > 0 && t->runs[t->n - 1].start + t->runs[t->n - 1].len == cluster) {
        t->runs[t->n - 1].len++;
        return;
    }
    if (!t || t->n == FAT32_RUN_CHUNK) {
        struct fat32_run_chunk *c = (struct fat32_run_chunk *)kmalloc(sizeof(*c));

        if (!c) {
            list->failed = 1;
            return;
        }
        c->next = (struct fat32_run_chunk *)0;
        c->n = 0;
        if (t)
            t->next = c;
        else
            list->head = c;
        list->tail = t = c;
    }
    t->runs[t->n].start = cluster;
    t->runs[t->n].len = 1u;
    t->n++;
}

void fat32_run_list_free(struct fat32_run_list *list)
{
    struct fat32_run_chunk *c = list->head;

    while (c) {
        struct fat32_run_chunk *next = c->next;

        kfree(c);
        c = next;
    }
    list->head = list->tail = (struct fat32_run_chunk *)0;
}

/* The runs of a list, sorted where they lie: a page of pointers to pages of
 * chunk pointers, every page its own, so sorting needs no contiguous memory
 * a fragmented machine may not have. Run i is chunk i / FAT32_RUN_CHUNK
 * (every chunk but the last is full), entry i % FAT32_RUN_CHUNK. */
#define RUN_PTRS_PER_PAGE (4096u / (uint32_t)sizeof(void *))

static struct fat32_run *run_at(struct fat32_run_chunk ***top, uint32_t i)
{
    uint32_t c = i / FAT32_RUN_CHUNK;

    return &top[c / RUN_PTRS_PER_PAGE][c % RUN_PTRS_PER_PAGE]->runs[i % FAT32_RUN_CHUNK];
}

static void run_swap(struct fat32_run *a, struct fat32_run *b)
{
    struct fat32_run t = *a;

    *a = *b;
    *b = t;
}

static void run_sift(struct fat32_run_chunk ***top, uint32_t root, uint32_t end)
{
    for (;;) {
        uint32_t child = 2u * root + 1u;

        if (child >= end)
            return;
        if (child + 1u < end && run_at(top, child + 1u)->start > run_at(top, child)->start)
            child++;
        if (run_at(top, root)->start >= run_at(top, child)->start)
            return;
        run_swap(run_at(top, root), run_at(top, child));
        root = child;
    }
}

/* Sort the list's runs by first cluster in place (heapsort). 0 on success;
 * -1 when the pointer pages could not be had or the list is longer than one
 * page of pointer pages addresses (FAT32_RUN_CHUNK * 512 * 512 runs, more
 * than any FAT32 volume of 4 KiB clusters can fragment a file into). */
int fat32_run_list_sort(struct fat32_run_list *runs, uint32_t total)
{
    struct fat32_run_chunk ***top;
    struct fat32_run_chunk *c;
    uint32_t chunks = (total + FAT32_RUN_CHUNK - 1u) / FAT32_RUN_CHUNK, pages, i, end;
    int rc = -1;

    pages = (chunks + RUN_PTRS_PER_PAGE - 1u) / RUN_PTRS_PER_PAGE;
    if (pages > RUN_PTRS_PER_PAGE)
        return -1;
    top = (struct fat32_run_chunk ***)pmm_alloc_run(1u);
    if (!top)
        return -1;
    for (i = 0; i < pages; i++) {
        top[i] = (struct fat32_run_chunk **)pmm_alloc_run(1u);
        if (!top[i])
            goto out;
    }
    for (i = 0, c = runs->head; c; c = c->next, i++)
        top[i / RUN_PTRS_PER_PAGE][i % RUN_PTRS_PER_PAGE] = c;
    for (i = total / 2u; i-- > 0;)
        run_sift(top, i, total);
    for (end = total - 1u; end > 0; end--) {
        run_swap(run_at(top, 0), run_at(top, end));
        run_sift(top, 0, end);
    }
    rc = 0;
out:
    for (i = 0; i < pages && top[i]; i++)
        pmm_free_run(top[i], 1u);
    pmm_free_run(top, 1u);
    return rc;
}

/* Free a tail that a walk already validated (it ends, and links back to
 * nothing kept): from the runs it recorded, which reads no chain link, else
 * (a list that could not grow) by walking it from `tail`. The runs are freed
 * in cluster order, so each FAT sector (in each copy) is loaded once however
 * the chain wandered between sectors; freeing in chain order made a tail
 * spread over more FAT sectors than the cache holds evict and reload them
 * once per fragment. Stops at the first cluster it cannot free (the rest
 * stays allocated: lost clusters fsck reclaims). */
void fat32_release_tail(struct fat32_volume *vol, uint32_t tail, struct fat32_run_list *runs)
{
    const struct fat32_run_chunk *c;
    uint32_t r, k, total = 0;

    if (!runs || runs->failed || !runs->head || runs->head->runs[0].start != tail) {
        fat32_free_chain(vol, tail);
        return;
    }
    for (c = runs->head; c; c = c->next)
        total += c->n;
    if (total > 1u)
        (void)fat32_run_list_sort(runs, total);   /* unsorted: chain order, still complete */
    for (c = runs->head; c; c = c->next)
        for (r = 0; r < c->n; r++)
            for (k = 0; k < c->runs[r].len; k++)
                if (fat32_release_cluster(vol, c->runs[r].start + k) != 0)
                    return;
}

static void fat32_forget_file_chain(struct fat32_file *f, uint32_t head)
{
    if (f->first_cluster == head || f->chain_first == head || f->read_first == head) {
        f->chain_ok = 0;
        f->read_valid = 0;
        f->read_end_valid = 0;
    }
}

/* The chain from `head` is about to be freed: every node that proved a part of
 * it (its runs, reader places or the proof writes start from) forgets it. A
 * chain is freed whole only from its first cluster, or after the link before
 * it was rewritten (which moves fat_gen), so a node of another file keeps
 * what it proved. */
void fat32_forget_chain(struct fat32_volume *vol, uint32_t head)
{
    uint32_t i;

    if (head < 2 || head >= FAT32_EOC)
        return;
    fat32_forget_file_chain(&vol->root_file, head);
    for (i = 0; i < FAT32_MAX_DIR_ENTRIES; i++)
        fat32_forget_file_chain(&vol->dir_files[i], head);
    for (i = 0; i < FAT32_MAX_OPEN_FILES; i++)
        fat32_forget_file_chain(&vol->open_files[i], head);
}

/* Release a chain in chain order, link by link: the fallback when the runs of
 * a chain could not be recorded. */
static void fat32_free_chain_in_order(struct fat32_volume *vol, uint32_t cluster)
{
    struct fat32_chain_walk walk = FAT32_CHAIN_WALK_INIT;

    while (cluster >= 2 && cluster < FAT32_EOC) {
        uint32_t next;

        if (fat32_chain_visit(vol, cluster, &walk) != 0 ||
            fat32_read_fat_entry(vol, cluster, &next) != 0 || next == FAT32_FREE ||
            fat32_release_cluster(vol, cluster) != 0) {
            fat32_ask_repair(vol);
            break;
        }
        cluster = next;
    }
}

/* Release a chain to the end. The chain is walked first, read only, into runs
 * of consecutive clusters, then freed in cluster order (fat32_release_tail), so
 * each FAT sector in each copy is loaded and written back once however the
 * chain wandered: freed in chain order, a file spread over more FAT sectors than
 * the cache holds evicted and reloaded them once per fragment, under the volume
 * lock. A chain that does not end cleanly (a loop, an unreadable or free FAT
 * entry) is freed link by link to the break and marks the volume for repair, as
 * does a release that fails: no clean marker goes down this session and the
 * next mount reclaims the rest. */
void fat32_free_chain(struct fat32_volume *vol, uint32_t cluster)
{
    struct fat32_chain_walk walk = FAT32_CHAIN_WALK_INIT;
    struct fat32_run_list runs = FAT32_RUN_LIST_INIT;
    uint32_t c = cluster;
    int whole = 1;

    fat32_forget_chain(vol, cluster);

    while (c >= 2 && c < FAT32_EOC) {
        uint32_t next;

        if (fat32_chain_visit(vol, c, &walk) != 0 ||
            fat32_read_fat_entry(vol, c, &next) != 0 || next == FAT32_FREE) {
            whole = 0;
            break;
        }
        fat32_run_list_add(&runs, c);
        if (runs.failed)
            break;
        c = next;
    }
    /* A corrupt chain, or one whose runs could not be recorded, goes link by link:
     * a loop is found only after its clusters were recorded more than once, and the
     * in-order release stops at a cluster it already freed. */
    if (!whole || runs.failed)
        fat32_free_chain_in_order(vol, cluster);
    else if (runs.head)
        fat32_release_tail(vol, cluster, &runs);
    fat32_run_list_free(&runs);
}

/* Write the whole of `cluster`, which no file reaches yet, in one transfer:
 * `len` bytes of `data` at `off` and zeros everywhere else. 0 on success. A
 * fresh cluster filled this way is written once, not zeroed and then written.
 * `scratch`, when it holds a cluster, is used instead of a new buffer; only
 * the bytes the data does not cover are zeroed. */
int fat32_fill_fresh_cluster(struct fat32_volume *vol, uint32_t cluster, uint32_t off,
                             const uint8_t *data, uint32_t len, uint8_t *scratch, uint32_t scratch_len)
{
    uint32_t bpc = vol->bpb.sectors_per_cluster * 512u;
    uint32_t sector = cluster_to_sector(vol, cluster);
    uint8_t *buf = scratch;
    uint32_t k;
    int rc;

    if (off > bpc || len > bpc - off)
        return -1;
    if (len == bpc)     /* the data covers the cluster: no copy, no zeros */
        return fat32_write_sectors_multi(vol, sector, vol->bpb.sectors_per_cluster, data);
    if (!buf || scratch_len < bpc) {
        buf = (uint8_t *)kmalloc(bpc);
        if (!buf)
            return -1;
    }
    for (k = 0; k < off; k++)
        buf[k] = 0;
    for (k = 0; k < len; k++)
        buf[off + k] = data[k];
    for (k = off + len; k < bpc; k++)
        buf[k] = 0;
    rc = fat32_write_sectors_multi(vol, sector, vol->bpb.sectors_per_cluster, buf);
    if (buf != scratch)
        kfree(buf);
    return rc;
}

int fat32_zero_cluster(struct fat32_volume *vol, uint32_t cluster)
{
    uint32_t sector = cluster_to_sector(vol, cluster);
    uint32_t bpc = vol->bpb.sectors_per_cluster * 512u;
    uint8_t *buf = (uint8_t *)kmalloc(bpc);
    uint8_t zero[512];
    uint32_t si;
    uint32_t k;

    /* One transfer for the cluster; a sector at a time through the cache only
     * when no cluster-sized buffer can be had. A device that refuses the
     * transfer fails the call: staged, the zeros would be owed to it. */
    if (buf) {
        int rc = fat32_fill_fresh_cluster(vol, cluster, 0, (const uint8_t *)0, 0, buf, bpc);

        kfree(buf);
        return rc;
    }

    for (k = 0; k < 512; k++)
        zero[k] = 0;

    for (si = 0; si < vol->bpb.sectors_per_cluster; si++) {
        if (fat32_write_sector(vol, sector + si, zero) != 0)
            return -1;
    }
    return 0;
}

int fat32_flush_disk(struct fat32_volume *vol)
{
    int rc = 0;
    if (fat32_fsinfo_flush(vol) != 0)
        rc = -1;    /* the rest is still written */
    /* NOTE: deliberately NO fat32_set_clean_marker here. This runs on
     * every vfs_flush of a mounted, still-mutable volume; marking the
     * FAT clean mid-session would let a later crash skip dirty-volume
     * repair. Clean-marking belongs to fat32_mark_clean (unmount /
     * shutdown), after the last write. */
    if (scache_flush_all(vol) != 0)
        rc = -1;
    /* NOTE: no blkdev_sync here -- this runs under vol->lock, and the
     * device sync's sync_mutex is never taken under it (lock order). The
     * durability boundary that includes the device cache is fat32_vfs_flush,
     * which syncs AFTER dropping the lock. */
    return rc;
}
