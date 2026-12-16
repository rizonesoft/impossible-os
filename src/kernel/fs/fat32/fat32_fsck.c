/* ============================================================================
 * fat32_fsck.c -- FAT32 filesystem consistency checker
 *
 * Validates BPB, compares FAT1/FAT2, detects cross-linked cluster chains
 * and lost clusters. When fix=1, repairs FAT2 from FAT1 and truncates
 * cross-linked chains.
 *
 * Uses a visited[] bitset (1 bit per cluster) allocated from PMM to track
 * which clusters are reachable from directory entries.
 * ============================================================================ */

#include "fat32_internal.h"
#include "kernel/mm/pmm.h"

/* Bitset helpers for the visited[] array */
static inline void bitset_set(uint8_t *bits, uint32_t idx)
{
    bits[idx / 8] |= (uint8_t)(1 << (idx % 8));
}

static inline int bitset_test(const uint8_t *bits, uint32_t idx)
{
    return (bits[idx / 8] >> (idx % 8)) & 1;
}

/* Did this walk itself mark `cluster` (one of the first `marked` clusters of
 * the chain from `start`)? A chain that comes back into itself is a loop its
 * own repair may cut; one that runs into another chain is a cross-link. An
 * unreadable link answers no: the caller then treats it as a cross-link,
 * which never frees anything. Only a corrupt chain reaches this. */
static int chain_holds(struct fat32_volume *vol, uint32_t start, uint32_t marked,
                       uint32_t cluster)
{
    uint32_t c = start;
    uint32_t k;

    for (k = 0; k < marked; k++) {
        if (c == cluster)
            return 1;
        if (fat32_read_fat_entry(vol, c, &c) != 0)
            return 0;
    }
    return 0;
}

/* Walk a cluster chain and mark all clusters in visited[] (and, for a
 * directory, in dir_chain[]). Returns the number of cross-links detected.
 * A FAT read failure sets *traversal_failed: the rest of the chain is unseen,
 * not absent.
 *
 * Where the chain meets a cluster already marked, ownership decides:
 *   - its own earlier cluster: a loop, cut at the cluster before;
 *   - a file chain meeting another file chain past its first cluster: the
 *     shared tail stays with the chain walked first and this one is cut;
 *   - anything else (a directory chain on either side, or two files from
 *     their first cluster on): which one owns the clusters cannot be told,
 *     and cutting either could orphan live data or a directory's entries.
 *     Nothing is cut, the walk counts as failed so no cluster is freed, and
 *     a repair reports failure, so a dirty mount refuses the volume.
 *
 * A file cut there keeps the clusters before it, so a cut that would leave
 * fewer than its size needs is refused too.
 *
 * Where the chain ends, its length decides. `need` is the clusters the
 * owner's size requires (a file), or FSCK_NEED_UNKNOWN (a directory, which
 * has no size). A chain ending in an end marker at or past `need` is whole.
 * A last cluster whose entry reads free or links off the volume, at or past
 * `need`, is repaired to an end marker: nothing of the file is lost. Every
 * other end (too short for the size, a directory's broken link, or a link
 * to a bad or reserved value, which a later write would take for a
 * cluster) cannot be repaired without guessing where the rest went, and is
 * refused as above. */
#define FSCK_NEED_UNKNOWN 0xFFFFFFFFu

static uint32_t walk_refuse(int fix, int *traversal_failed, int *repair_failed)
{
    *traversal_failed = 1;
    if (fix)
        *repair_failed = 1;
    return 1;
}

static uint32_t walk_chain(struct fat32_volume *vol, uint8_t *visited, uint8_t *dir_chain,
                           uint32_t start_cluster, uint32_t max_cluster, int is_dir,
                           uint32_t need, int fix, int *traversal_failed, int *repair_failed)
{
    uint32_t cluster = start_cluster;
    uint32_t prev = 0;
    uint32_t marked = 0;
    uint32_t cross_links = 0;

    while (cluster >= 2 && cluster < max_cluster) {
        uint32_t fat_val;

        if (bitset_test(visited, cluster)) {
            /* A file meeting a marked file cluster past its first is cut at
             * prev whether the cluster is its own (a loop) or another file's,
             * so only a directory chain needs to know which. */
            int ambiguous = is_dir ? !chain_holds(vol, start_cluster, marked, cluster)
                                   : (!prev || bitset_test(dir_chain, cluster) ||
                                      (need != FSCK_NEED_UNKNOWN && marked < need));

            /* Cross-link detected */
            cross_links++;
            klog(LOG_WARN, "fsck",
                 "cross-linked chain at cluster %u", (uint64_t)cluster);
            if (ambiguous) {
                klog(LOG_WARN, "fsck", "cluster %u has two owners that cannot be told apart; "
                     "nothing is cut or freed", (uint64_t)cluster);
                *traversal_failed = 1;
                if (fix)
                    *repair_failed = 1;
                break;
            }
            if (fix && prev) {
                /* Truncate the chain at the previous cluster.
                 * fat32_set_fat_entry returns nonzero on FAT sector R/W
                 * failure; without propagating, a torn truncate would
                 * declare the FS clean while the chain still aliases. */
                if (fat32_set_fat_entry(vol, prev, 0x0FFFFFFF) != 0) {
                    klog(LOG_ERROR, "fsck",
                         "truncate FAT write failed at cluster %u",
                         (uint64_t)prev);
                    /* The loop is still on disk: a directory scan following
                     * it would meet its own entries again and could take a
                     * live name for a second one. The walk stops here. */
                    *repair_failed = 1;
                    *traversal_failed = 1;
                }
                klog(LOG_INFO, "fsck",
                     "truncated chain at cluster %u", (uint64_t)prev);
            }
            break;
        }

        /* Read only now: a cluster already marked is decided above without
         * its entry. */
        if (fat32_read_fat_entry(vol, cluster, &fat_val) != 0) {
            klog(LOG_ERROR, "fsck", "FAT entry for cluster %u unreadable", (uint64_t)cluster);
            *traversal_failed = 1;
            break;
        }

        bitset_set(visited, cluster);
        if (is_dir)
            bitset_set(dir_chain, cluster);
        marked++;
        prev = cluster;

        if (fat_val >= FAT32_EOC) {
            if (need != FSCK_NEED_UNKNOWN && marked < need) {
                klog(LOG_WARN, "fsck", "chain at cluster %u ends after %u of the %u clusters "
                     "its size needs; nothing is freed", (uint64_t)start_cluster,
                     (uint64_t)marked, (uint64_t)need);
                cross_links += walk_refuse(fix, traversal_failed, repair_failed);
            }
            break;  /* end of chain */
        }
        if (fat_val >= FAT32_RESERVED_LO) {
            /* Bad or reserved: not a cluster, and a write would take it for one. */
            klog(LOG_WARN, "fsck", "chain cluster %u links to %x; nothing is freed",
                 (uint64_t)cluster, (uint64_t)fat_val);
            cross_links += walk_refuse(fix, traversal_failed, repair_failed);
            break;
        }
        if (fat_val < 2 || fat_val >= max_cluster) {
            /* A live cluster whose entry reads free (or links off the volume):
             * left so, the allocator would hand it out. Only where the size
             * shows the file ends here is the end marker a repair. */
            if (need == FSCK_NEED_UNKNOWN || marked < need) {
                klog(LOG_WARN, "fsck", "chain cluster %u has entry %x before its end; "
                     "nothing is freed", (uint64_t)cluster, (uint64_t)fat_val);
                cross_links += walk_refuse(fix, traversal_failed, repair_failed);
                break;
            }
            cross_links++;
            klog(LOG_WARN, "fsck", "chain cluster %u has entry %x; ending the chain there",
                 (uint64_t)cluster, (uint64_t)fat_val);
            if (fix && fat32_set_fat_entry(vol, cluster, 0x0FFFFFFF) != 0) {
                klog(LOG_ERROR, "fsck", "end-of-chain write failed at cluster %u",
                     (uint64_t)cluster);
                *repair_failed = 1;
                *traversal_failed = 1;
            }
            break;
        }

        cluster = fat_val;
    }

    return cross_links;
}

/* The entries of one file as a directory scan meets them: where its long-name run
 * started, and whether that run is still unbroken. */
struct fsck_run {
    uint32_t cluster;
    uint32_t offset;
    uint32_t entries;
    uint8_t  checksum;
    int      next_seq;
};

/* The rename on record, and which of its two entries the walk met: each only at its
 * place and byte for byte as recorded. */
struct fsck_rename {
    struct fat32_rename_record rec;
    int on_record, has_from, has_to;
};

static void fsck_rename_note(struct fsck_rename *rn, const struct fat32_dir_entry *de,
                             uint32_t cluster, uint32_t offset)
{
    if (!rn->on_record)
        return;
    if (cluster == rn->rec.from_cluster && offset == rn->rec.from_offset)
        rn->has_from = __builtin_memcmp(de, &rn->rec.from, sizeof(*de)) == 0;
    else if (cluster == rn->rec.to_cluster && offset == rn->rec.to_offset)
        rn->has_to = __builtin_memcmp(de, &rn->rec.to, sizeof(*de)) == 0;
}

/* Say what an interrupted rename of an empty file may have left, and forget it. Both entries
 * stay, as two empty files: that they match the record does not prove that they are
 * the two it was made for, and a second empty name costs less than a lost file. */
static void fsck_rename_report(struct fat32_volume *vol, const struct fsck_rename *rn, int fix)
{
    if (rn->has_from && rn->has_to) {
        char from[FAT32_MAX_NAME], to[FAT32_MAX_NAME];

        fat32_short_name_to_str(rn->rec.from.name, from);
        fat32_short_name_to_str(rn->rec.to.name, to);
        klog(LOG_WARN, "fsck", "two empty files may be one whose rename was cut off; "
             "both stay (8.3 names '%s' and '%s')", from, to);
    }
    /* A note is not worth the first write to a volume that is marked clean. */
    if (fix && rn->on_record && vol->in_use_marked && !vol->mounted_read_only)
        fat32_rename_record_clear(vol);
}

/* The directories still to scan, as a stack of first clusters that grows a
 * page at a time. Every directory enters it once, when its chain is first
 * marked, so it holds at most one entry per directory on the volume. */
struct fsck_dirq {
    uint32_t *items;
    uint32_t  count;
    uint32_t  cap;      /* entries the pages hold */
    uint32_t  pages;    /* 0 = none allocated */
};

static void dirq_release(struct fsck_dirq *q)
{
    if (q->pages > 0) {
        uintptr_t base = mm_hhdm_to_phys(q->items);
        uint32_t pg;

        for (pg = 0; pg < q->pages; pg++)
            pmm_free_frame(base + (uintptr_t)pg * 4096u);
    }
    q->items = (uint32_t *)0;
    q->count = q->cap = q->pages = 0;
}

#ifdef KERNEL_TESTS
uint32_t g_fsck_test_queue_refuses;  /* the next pushes of a directory under the root that fail */
#endif

/* 0, or -1 when the stack cannot grow (the caller marks the walk failed). */
static int dirq_push(struct fsck_dirq *q, uint32_t cluster)
{
#ifdef KERNEL_TESTS
    if (q->cap != 0 && g_fsck_test_queue_refuses != 0u) {
        g_fsck_test_queue_refuses--;
        return -1;
    }
#endif
    if (q->count == q->cap) {
        uint32_t pages = q->pages ? q->pages * 2u : 1u;
        uint32_t *grown = (uint32_t *)pmm_alloc_run(pages);
        uint32_t i;

        if (!grown)
            return -1;
        for (i = 0; i < q->count; i++)
            grown[i] = q->items[i];
        dirq_release(q);
        q->items = grown;
        q->pages = pages;
        q->cap = pages * (4096u / sizeof(uint32_t));
        q->count = i;
    }
    q->items[q->count++] = cluster;
    return 0;
}

/* The first clusters the directory being scanned has named so far: an open-addressed
 * table. A slot holds the cluster, the size the name recorded and the generation. It is
 * live only in the current generation, so moving on to the next directory is one
 * increment, and lookups and inserts are O(1) however many names a directory holds.
 * `places` says, slot by slot, where the name's run (or its own slot) starts, so the first
 * of two names is reached without walking the directory. Only a repair has it, and it costs
 * the walk nothing: it is a run of its own, given up when `slots` or the stack of
 * directories cannot grow beside it, and without it only that last resort is lost. */
enum { NAME_FC, NAME_SIZE, NAME_GEN, NAME_WORDS };
enum { PLACE_CLUSTER, PLACE_OFFSET, PLACE_WORDS };

struct fsck_names {
    uint32_t *slots;
    uint32_t *places;   /* or NULL */
    uint32_t  cap;      /* slots, a power of two; 0 = none allocated */
    uint32_t  used;     /* live slots in this generation */
    uint32_t  gen;      /* never 0: a zeroed slot is not live */
};

#ifdef KERNEL_TESTS
uint32_t g_fsck_test_names_max;     /* frames `slots` can grow to beside the places held; 0 = any */
uint32_t g_fsck_test_places_max;    /* frames `places` can have */
uint32_t g_fsck_test_places_runs;   /* how often it was given a run */
#define NAMES_RUN_REFUSED(pages, max)  ((max) != 0u && (pages) > (max))
#define NAMES_PLACES_TAKEN()           (g_fsck_test_places_runs++)
#else
#define NAMES_RUN_REFUSED(pages, max)  0
#define NAMES_PLACES_TAKEN()           ((void)0)
#endif

static uint32_t names_pages(uint32_t cap, uint32_t words)
{
    return (cap * words * 4u + 4095u) / 4096u;
}

/* Zero-filled slots for `cap` names while `n` still holds its own, or NULL. */
static uint32_t *names_slots(const struct fsck_names *n, uint32_t cap)
{
    uint32_t pages = names_pages(cap, NAME_WORDS), k;
    uint32_t *slots = (uint32_t *)0;

    if (!NAMES_RUN_REFUSED(pages + (n->places ? names_pages(n->cap, PLACE_WORDS) : 0u), g_fsck_test_names_max))
        slots = (uint32_t *)pmm_alloc_run(pages);
    for (k = 0; slots && k < cap * NAME_WORDS; k++)
        slots[k] = 0;
    return slots;
}

static void names_drop_places(struct fsck_names *n)
{
    if (n->places)
        pmm_free_run(n->places, names_pages(n->cap, PLACE_WORDS));
    n->places = (uint32_t *)0;
}

static void names_release(struct fsck_names *n)
{
    if (n->slots)
        pmm_free_run(n->slots, names_pages(n->cap, NAME_WORDS));
    names_drop_places(n);
}

static uint32_t names_hash(uint32_t fc, uint32_t cap)
{
    uint32_t h = fc * 0x9E3779B1u;

    return (h ^ (h >> 15)) & (cap - 1u);
}

/* The slot holding `fc` in this generation, or -1. */
static int32_t names_find(const struct fsck_names *n, uint32_t fc)
{
    uint32_t k;

    if (n->cap == 0)
        return -1;
    for (k = names_hash(fc, n->cap); n->slots[NAME_WORDS * k + NAME_GEN] == n->gen; k = (k + 1u) & (n->cap - 1u))
        if (n->slots[NAME_WORDS * k + NAME_FC] == fc)
            return (int32_t)k;
    return -1;
}

static void names_put(struct fsck_names *n, const uint32_t *name, const uint32_t *place)
{
    uint32_t k = names_hash(name[NAME_FC], n->cap), w;

    while (n->slots[NAME_WORDS * k + NAME_GEN] == n->gen)
        k = (k + 1u) & (n->cap - 1u);
    for (w = 0; w < NAME_WORDS; w++)
        n->slots[NAME_WORDS * k + w] = name[w];
    n->slots[NAME_WORDS * k + NAME_GEN] = n->gen;
    for (w = 0; n->places && w < PLACE_WORDS; w++)
        n->places[PLACE_WORDS * k + w] = place[w];
    n->used++;
}

/* Record a name (its cluster not yet in the table), and `place` unless NULL. -1 when the table could
 * not grow. Kept at most half full, so every probe ends at a free slot. */
static int names_add(struct fsck_names *n, const uint32_t *name, const uint32_t *place)
{
    if ((n->used + 1u) * 2u > n->cap) {
        struct fsck_names grown = { (uint32_t *)0, (uint32_t *)0, n->cap ? n->cap * 2u : 256u, 0, n->gen };
        uint32_t k, pages = names_pages(grown.cap, PLACE_WORDS);

        grown.slots = names_slots(n, grown.cap);
        if (!grown.slots && n->places) {
            names_drop_places(n);
            grown.slots = names_slots(n, grown.cap);
        }
        if (!grown.slots)
            return -1;
        if (place && (n->cap == 0 || n->places) && !NAMES_RUN_REFUSED(pages, g_fsck_test_places_max))
            grown.places = (uint32_t *)pmm_alloc_run(pages);
        if (grown.places)
            NAMES_PLACES_TAKEN();
        for (k = 0; k < n->cap; k++)
            if (n->slots[NAME_WORDS * k + NAME_GEN] == n->gen)
                names_put(&grown, &n->slots[NAME_WORDS * k], n->places ? &n->places[PLACE_WORDS * k] : place);
        names_release(n);
        *n = grown;
    }
    names_put(n, name, place);
    return 0;
}

/* Forget every name: the next directory starts empty. */
static void names_next_dir(struct fsck_names *n)
{
    uint32_t k;

    n->used = 0;
    if (++n->gen == 0) {        /* wrapped: no stale slot may read as live */
        for (k = 0; k < n->cap * NAME_WORDS; k++)
            n->slots[k] = 0;
        n->gen = 1;
    }
}

/* The long-name slot at `offset` of `cluster`, as the walk passes it: the run so far. */
static void run_slot(struct fsck_run *run, const struct fat32_lfn_entry *lfn, uint32_t cluster, uint32_t offset)
{
    int seq = lfn->seq & LFN_SEQ_MASK;

    if (lfn->seq & LFN_LAST_ENTRY) {
        run->cluster = cluster;
        run->offset = offset;
        run->entries = (uint32_t)seq + 1u;
        run->checksum = lfn->checksum;
        run->next_seq = seq;
    }
    run->next_seq = (seq == run->next_seq && lfn->checksum == run->checksum) ? seq - 1 : -1;
}

/* Where the short entry `de` is, with the run before it when that is its own. */
static void run_entry(const struct fsck_run *run, const struct fat32_dir_entry *de, uint32_t cluster,
                      uint32_t offset, struct fat32_dirent_loc *loc)
{
    int bound = run->next_seq == 0 && fat32_lfn_checksum(de->name) == run->checksum;

    loc->de = *de;
    loc->dir = FAT32_DIR_CACHE_NONE;
    loc->ordinal = 0;
    loc->cluster = cluster;
    loc->byte_offset = offset;
    loc->run_cluster = bound ? run->cluster : cluster;
    loc->run_offset = bound ? run->offset : offset;
    loc->run_entries = bound ? run->entries : 1u;
}

/* The entry that names cluster `fc` and whose run, or own slot, starts at `place`. */
static int name_entry(struct fat32_volume *vol, uint32_t fc, const uint32_t *place, struct fat32_dirent_loc *loc)
{
    struct fsck_run run = { 0, 0, 0, 0, -1 };
    uint32_t cluster = place[PLACE_CLUSTER], i = place[PLACE_OFFSET], n;
    uint8_t buf[512];

    for (n = 0; n <= FAT32_LFN_MAX_ENTRIES; n++, i += 32u) {
        const struct fat32_dir_entry *de = (const struct fat32_dir_entry *)&buf[i % 512u];

        if (i >= vol->bpb.sectors_per_cluster * 512u) {
            if (fat32_next_cluster_checked(vol, cluster, &cluster) != 0 || cluster < 2 || cluster >= FAT32_EOC)
                return -1;
            i = 0;
            de = (const struct fat32_dir_entry *)buf;
        }
        if ((n == 0 || i % 512u == 0) &&
            fat32_read_sector(vol, cluster_to_sector(vol, cluster) + i / 512u, buf) != 0)
            return -1;
        if (de->name[0] == 0x00 || de->name[0] == 0xE5)
            return -1;
        if (de->attr == FAT32_ATTR_LFN) {
            run_slot(&run, (const struct fat32_lfn_entry *)de, cluster, i);
            continue;
        }
        if ((((uint32_t)de->first_cluster_hi << 16) | de->first_cluster_lo) != fc)
            return -1;
        run_entry(&run, de, cluster, i, loc);
        return 0;
    }
    return -1;
}

/* Remove an entry, and where the device does not confirm it, ask: none there, it went. */
static int remove_or_gone(struct fat32_volume *vol, const struct fat32_dirent_loc *loc)
{
    if (fat32_dir_remove_entries(vol, loc) == 0)
        return 0;
    return fat32_dir_entry_on_device(vol, loc) ? -1 : fat32_dir_discard_entries(vol, loc);
}

/* Leave the chain that two entries name with one of them. The second goes; when it cannot,
 * and the device still has that very entry, the first goes instead: at `place`, in the
 * directory's table, or NULL when that is not known. -1: both may remain. */
static int drop_one_name(struct fat32_volume *vol, uint32_t *place, const struct fat32_dirent_loc *second)
{
    struct fat32_dirent_loc first;
    uint32_t fc = ((uint32_t)second->de.first_cluster_hi << 16) | second->de.first_cluster_lo;

    if (remove_or_gone(vol, second) == 0)
        return 0;
    if (!place || !fat32_dir_entry_intact(vol, second) || name_entry(vol, fc, place, &first) != 0 ||
        remove_or_gone(vol, &first) != 0)
        return -1;
    klog(LOG_WARN, "fsck", "the second name of cluster %u cannot be dropped; the first is", (uint64_t)fc);
    place[PLACE_CLUSTER] = second->run_cluster;
    place[PLACE_OFFSET] = second->run_offset;
    return 0;
}

/* scan_directory: read one directory's entries (its own chain is already
 * marked in `visited`), marking every file chain it names and putting each
 * subdirectory reached for the first time on `q`. Returns the count of
 * cross-links detected. Sets *traversal_failed = 1 on ANY failure that left
 * the visited bitmap incomplete -- the caller MUST then skip the lost-cluster
 * pass, which would otherwise count every cluster the walk missed as lost.
 *
 * A directory entry naming a directory already walked is a second path into
 * it: a cycle (an entry pointing back at an ancestor, or the root) or a
 * directory shared by two parents. It is never descended again, which is what
 * keeps a cyclic tree from walking forever; repair drops the entry, since the
 * directory and everything under it stay reachable through the first path. */
static uint32_t scan_directory(struct fat32_volume *vol, uint8_t *visited,
                               uint8_t *dir_seen, uint8_t *dir_chain,
                               struct fsck_names *names, struct fsck_rename *rn, uint32_t dir_cluster,
                               uint32_t max_cluster, int fix, int *traversal_failed,
                               int *repair_failed, struct fsck_dirq *q,
                               uint8_t *cluster_buf)
{
    uint32_t bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    uint32_t cur_cluster = dir_cluster;
    uint32_t cross_links = 0;
    struct fat32_chain_walk walk = FAT32_CHAIN_WALK_INIT;
    struct fsck_run run = { 0, 0, 0, 0, -1 };

    while (cur_cluster >= 2 && cur_cluster < max_cluster) {
        uint32_t sector = cluster_to_sector(vol, cur_cluster);
        uint32_t i;

        /* A directory chain that comes back round (walk_chain reported it,
         * and a repair that could not cut it left it) is scanned once, not
         * once per cluster of the volume. */
        if (fat32_chain_visit(vol, cur_cluster, &walk) != 0)
            break;

        if (fat32_read_sectors_multi(vol, sector, vol->bpb.sectors_per_cluster,
                                     cluster_buf) != 0) {
            /* Read failure mid-walk: the visited bitmap is incomplete
             * for any subdirectories not yet reached. Mark the walk
             * failed so fsck skips the lost-cluster pass. */
            *traversal_failed = 1;
            return cross_links;
        }

        for (i = 0; i < bytes_per_cluster; i += 32) {
            struct fat32_dir_entry *de =
                (struct fat32_dir_entry *)&cluster_buf[i];
            uint32_t fc;
            int owner;
            int again;
            int32_t slot;

            /* A failed walk frees nothing and is already reported: the rest
             * of the tree is not read (each entry could retry the same
             * unreadable FAT sector). */
            if (*traversal_failed) return cross_links;
            if (de->name[0] == 0x00) return cross_links;
            if (de->name[0] == 0xE5) { run.next_seq = -1; continue; }
            if (de->attr == FAT32_ATTR_LFN) {
                run_slot(&run, (const struct fat32_lfn_entry *)de, cur_cluster, i);
                continue;
            }
            if (de->attr & FAT32_ATTR_VOLUME_ID) { run.next_seq = -1; continue; }

            /* Skip . and .. */
            if (de->name[0] == '.' &&
                (de->name[1] == ' ' ||
                 (de->name[1] == '.' && de->name[2] == ' ')))
                continue;

            fc = ((uint32_t)de->first_cluster_hi << 16)
               | (uint32_t)de->first_cluster_lo;

            if (fc == 0 || fc >= FAT32_EOC) {
                run.next_seq = -1;
                if (fat32_entry_chainless(de)) {
                    fsck_rename_note(rn, de, cur_cluster, i);
                    continue;   /* no chain: an empty file */
                }
                /* A file with bytes, or a directory, has a chain somewhere:
                 * left unmarked, the lost pass would free it. */
                klog(LOG_WARN, "fsck", "an entry with data names no first cluster; "
                     "nothing is repaired");
                *traversal_failed = 1;
                if (fix)
                    *repair_failed = 1;
                return cross_links;
            }
            if (fc < 2 || fc >= max_cluster) {
                /* Cluster 1, a bad or reserved marker, or past the volume:
                 * not a chain, and a read or write would turn it into a
                 * sector outside the data area. */
                klog(LOG_WARN, "fsck", "an entry names cluster %x, outside the data area; "
                     "nothing is repaired", (uint64_t)fc);
                *traversal_failed = 1;
                if (fix)
                    *repair_failed = 1;
                return cross_links;
            }

            /* A second entry in one directory claiming a chain from its very first
             * cluster is what an interrupted rename leaves: one file or directory
             * under two names. walk_chain has no earlier cluster to cut at, and
             * left in place a delete or truncate through either name would free
             * the other's data. Dropping this name keeps the data and is a valid
             * outcome of the rename. */
            /* Without a same-directory owner this stays the old cross-link report:
             * a chain shared across directories is not a rename, and a directory
             * reached again must not count as its children's second owner. */
            owner = 0;
            again = bitset_test(visited, fc);
            /* `names` holds the first clusters this directory's earlier
             * entries named, so a second name in the same directory is known
             * without reading the directory again. An earlier entry of the
             * other kind (a directory's first cluster under a file's name, or
             * the reverse) cannot be told apart from live data: refused. */
            slot = again ? names_find(names, fc) : -1;
            if (slot >= 0) {
                int earlier_dir = bitset_test(dir_seen, fc);

                owner = (earlier_dir == ((de->attr & FAT32_ATTR_DIRECTORY) != 0)) ? 1 : -1;
                if (owner < 0)
                    klog(LOG_WARN, "fsck", "a file and a directory share cluster %u",
                         (uint64_t)fc);
            }
            /* An interrupted rename leaves two names of one size. A second
             * file name of another size cannot be told from the first (which
             * length is the file's?), and dropping either could hide data:
             * refused. The kept name's walk already proved the chain holds
             * that size, so nothing is read again. */
            if (owner > 0 && !(de->attr & FAT32_ATTR_DIRECTORY) &&
                names->slots[NAME_WORDS * (uint32_t)slot + NAME_SIZE] != de->file_size) {
                klog(LOG_WARN, "fsck", "two names of cluster %u record different sizes; "
                     "nothing is dropped", (uint64_t)fc);
                owner = -1;
            }
            if (owner < 0) {
                *traversal_failed = 1;
                if (fix)
                    *repair_failed = 1;
                return cross_links;
            }
            /* Only a second path to a directory already walked (its first
             * cluster is a walked directory's) is dropped; any other meeting
             * of a directory with a marked chain is walk_chain's to refuse. */
            if (owner > 0 || (owner == 0 && again && (de->attr & FAT32_ATTR_DIRECTORY) &&
                              bitset_test(dir_seen, fc))) {
                cross_links++;
                if (owner > 0)
                    klog(LOG_WARN, "fsck", "two names share the chain at cluster %u",
                         (uint64_t)fc);
                else
                    klog(LOG_WARN, "fsck", "directory at cluster %u reached twice "
                         "(a cycle or a shared directory)", (uint64_t)fc);
                if (fix) {
                    struct fat32_dirent_loc loc;

                    run_entry(&run, de, cur_cluster, i, &loc);
                    if (drop_one_name(vol, owner > 0 && names->places
                                           ? &names->places[PLACE_WORDS * (uint32_t)slot]
                                           : (uint32_t *)0, &loc) != 0) {
                        /* The mount fails either way: stop repairing (each
                         * further drop would wait on the same device). */
                        klog(LOG_ERROR, "fsck", "could not drop the second name");
                        *repair_failed = 1;
                        *traversal_failed = 1;
                        return cross_links;
                    }
                }
                run.next_seq = -1;
                continue;
            }
            if (!again) {
                struct fat32_dirent_loc at;
                uint32_t name[NAME_WORDS], place[PLACE_WORDS];

                run_entry(&run, de, cur_cluster, i, &at);
                name[NAME_FC] = fc;
                name[NAME_SIZE] = de->file_size;
                name[NAME_GEN] = 0;
                place[PLACE_CLUSTER] = at.run_cluster;
                place[PLACE_OFFSET] = at.run_offset;
                if (names_add(names, name, fix ? place : (uint32_t *)0) != 0) {
                    klog(LOG_ERROR, "fsck", "cannot grow the directory's name list");
                    *traversal_failed = 1;
                    return cross_links;
                }
            }
            run.next_seq = -1;
            /* Mark the chain now (directory or file); a directory's entries
             * are scanned when it comes off the stack. */
            {
                int is_dir = (de->attr & FAT32_ATTR_DIRECTORY) != 0;
                uint32_t need = is_dir ? FSCK_NEED_UNKNOWN :
                    (uint32_t)(((uint64_t)de->file_size + bytes_per_cluster - 1u) /
                               bytes_per_cluster);

                cross_links += walk_chain(vol, visited, dir_chain, fc, max_cluster, is_dir,
                                          need, fix, traversal_failed, repair_failed);
            }
            /* Only a directory whose first cluster the chain walk marked is
             * scanned: one it could not read is unseen, and queueing it again
             * on every pass would never end. */
            if ((de->attr & FAT32_ATTR_DIRECTORY) && !again && bitset_test(visited, fc)) {
                bitset_set(dir_seen, fc);
                if (dirq_push(q, fc) != 0 &&
                    (!names->places || (names_drop_places(names), dirq_push(q, fc) != 0))) {
                    klog(LOG_ERROR, "fsck", "cannot grow the directory stack");
                    *traversal_failed = 1;
                }
            }
            if (*traversal_failed)
                return cross_links;   /* before following the directory's link */
        }

        {
            uint32_t next;
            if (fat32_read_fat_entry(vol, cur_cluster, &next) != 0) {
                *traversal_failed = 1;
                break;
            }
            if (next < 2 || next >= 0x0FFFFFF8)
                break;
            cur_cluster = next;
        }
    }
    return cross_links;
}

/* walk_directory: walk the tree under `root` without recursion (a cyclic or
 * deep tree cannot exhaust the kernel stack), marking every reachable
 * cluster in `visited`. One cluster buffer serves every directory.
 *
 * Allocation note: `bytes_per_cluster = sectors_per_cluster * 512`
 * ranges 512..65536 across valid BPBs. CLAUDE.md mandates
 * pmm_alloc_contiguous for allocations > 4 KiB; use it when the
 * cluster spills past one page. Allocation failure is FATAL to the
 * walk, not a silent partial scan. */
static uint32_t walk_directory(struct fat32_volume *vol, uint8_t *visited,
                                uint32_t root, uint32_t max_cluster,
                                int fix, int *traversal_failed,
                                int *repair_failed)
{
    uint32_t bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    uint8_t *cluster_buf;
    uint8_t *dir_seen;   /* first clusters of the directories walked */
    uint8_t *dir_chain;  /* every cluster of the directory chains walked */
    struct fsck_names names = { (uint32_t *)0, (uint32_t *)0, 0, 0, 1u };
    uint32_t seen_pages = ((max_cluster + 7u) / 8u + 4095u) / 4096u;
    uint32_t pmm_pages = 0;
    uint32_t cross_links = 0;
    uint32_t i;
    struct fsck_dirq q = { (uint32_t *)0, 0, 0, 0 };
    struct fsck_rename rn;

    dir_seen = (uint8_t *)pmm_alloc_run(seen_pages * 2u);
    if (!dir_seen) {
        *traversal_failed = 1;
        return 0;
    }
    for (i = 0; i < seen_pages * 2u * 4096u; i++)
        dir_seen[i] = 0;
    dir_chain = dir_seen + seen_pages * 4096u;

    if (bytes_per_cluster <= 4096u) {
        cluster_buf = (uint8_t *)kmalloc(bytes_per_cluster);
    } else {
        pmm_pages = (bytes_per_cluster + 4095u) / 4096u;
        cluster_buf = (uint8_t *)pmm_alloc_run(pmm_pages);
    }
    if (!cluster_buf) {
        pmm_free_run(dir_seen, seen_pages * 2u);
        *traversal_failed = 1;
        return 0;
    }

    /* Mark the root's own chain, then scan directories until none is left.
     * A walk that failed anywhere frees nothing and reports failure, so the
     * rest of the tree is not read. */
    cross_links += walk_chain(vol, visited, dir_chain, root, max_cluster, 1,
                              FSCK_NEED_UNKNOWN, fix, traversal_failed, repair_failed);
    bitset_set(dir_seen, root);
    if (dirq_push(&q, root) != 0)
        *traversal_failed = 1;
    rn.has_from = rn.has_to = 0;
    rn.on_record = fat32_rename_record_read(vol, &rn.rec);
    while (q.count > 0 && !*traversal_failed) {
        uint32_t dir = q.items[--q.count];

        cross_links += scan_directory(vol, visited, dir_seen, dir_chain, &names, &rn, dir,
                                      max_cluster, fix, traversal_failed, repair_failed, &q,
                                      cluster_buf);
        names_next_dir(&names);
    }
    if (!*traversal_failed)
        fsck_rename_report(vol, &rn, fix);
    names_release(&names);
    dirq_release(&q);
    pmm_free_run(dir_seen, seen_pages * 2u);

    if (pmm_pages > 0) {
        uintptr_t base = mm_hhdm_to_phys(cluster_buf);
        uint32_t pg;
        for (pg = 0; pg < pmm_pages; pg++)
            pmm_free_frame(base + (uintptr_t)pg * 4096u);
    } else {
        kfree(cluster_buf);
    }
    return cross_links;
}

int fat32_fsck(struct fat32_volume *vol, int fix)
{
    uint32_t total_data_clusters;
    uint32_t max_cluster;
    uint32_t bitset_bytes;
    uint32_t bitset_pages;
    uint8_t *visited;
    uint32_t cross_links = 0;
    uint32_t lost_clusters = 0;
    uint32_t errors = 0;
    int fat_mirror;
    uint32_t cluster;
    uint32_t i;

    if (!vol) return -1;
    vol->fat_gen++;         /* fsck's repairs reach chains any open file has proven */

    klog(LOG_INFO, "fsck", "FAT32 fsck starting (%s mode)",
         fix ? "repair" : "read-only");

    /* Step 1: Validate BPB. Re-read sector 0 first -- callers reach fsck
     * via fat32_init's dirty-mount path, which calls fat32_read_dirty_marker
     * BEFORE invoking fsck. That read clobbers vol->sector_buf with FAT[1]
     * sector contents, so the validator (which reads sector_buf[0] for
     * jmpBoot) would otherwise see FAT[0]'s media descriptor byte (0xF8 on
     * fixed disks) and reject every dirty volume regardless of BPB validity. */
    if (fat32_read_sector(vol, 0, vol->sector_buf) != 0) {
        klog(LOG_ERROR, "fsck", "cannot re-read boot sector for BPB validation");
        return -1;
    }
    if (fat32_validate_bpb(vol) != 0) {
        klog(LOG_ERROR, "fsck", "BPB validation failed");
        return -1;
    }

    /* Step 2: Compare FAT1 vs FAT2. Read-only mode reports a stale mirror
     * as an error and leaves it on disk; repair mode rewrites FAT2. */
    fat_mirror = fat32_compare_repair_fats(vol, (fix ? FAT32_CMP_FIX : 0) | FAT32_CMP_STOP);
    if (fat_mirror < 0) {
        /* An unreadable FAT sector reads as end-of-chain in the walk below, so
         * a live file's tail would look lost and a repair would cut it. Stop before any repair touches the volume. */
        klog(LOG_ERROR, "fsck", "FAT mirror unreadable or unrepairable; refusing to walk or repair");
        return -1;
    }

    /* Step 3: Build visited bitset and walk all reachable clusters */
    total_data_clusters = (vol->bpb.total_sectors - vol->bpb.first_data_sector)
                        / vol->bpb.sectors_per_cluster;
    max_cluster = total_data_clusters + 2;

    bitset_bytes = (max_cluster + 7) / 8;
    bitset_pages = (bitset_bytes + 4095) / 4096;

    visited = (uint8_t *)pmm_alloc_run(bitset_pages);
    if (!visited) {
        klog(LOG_ERROR, "fsck", "cannot allocate visited bitset (%u pages)",
             (uint64_t)bitset_pages);
        return -1;
    }

    /* Zero the bitset */
    for (i = 0; i < bitset_pages * 4096; i++)
        visited[i] = 0;

    /* Mark clusters 0 and 1 as visited (reserved) */
    bitset_set(visited, 0);
    bitset_set(visited, 1);

    /* Walk from root directory */
    int traversal_failed = 0;
    int repair_failed = 0;
    uint32_t free_counted = 0;   /* free entries after this pass */
    int count_exact = 1;
    uint8_t snap[512];
    uint32_t snap_sector = 0;
    int have_snap = 0;
    cross_links = walk_directory(vol, visited, vol->bpb.root_cluster,
                                 max_cluster, fix, &traversal_failed,
                                 &repair_failed);

    /* Step 4: Detect lost clusters
     *
     * SAFETY GATE: only run this in fix mode if the directory walk
     * fully completed. A partial walk leaves the visited bitmap with
     * unmarked file/subdir clusters, so live data would count as lost.
     * The pass frees nothing in either case (lost chains stay allocated),
     * but a count taken over a partial walk would be wrong. Read-only mode (fix=0) still scans to count
     * "lost-or-unwalked" clusters for the diagnostic, but does not
     * mutate the FAT. */
    if (traversal_failed) {
        klog(LOG_ERROR, "fsck",
             "directory traversal incomplete; SKIPPING lost-cluster "
             "pass (a partial walk cannot tell live clusters from lost ones)");
    }
    /* A repair over a failed walk frees nothing, so it reads nothing more:
     * the count stays unknown and the mount refuses the volume anyway. A
     * read-only pass still counts, for the report. */
    if (fix && traversal_failed)
        count_exact = 0;
    for (cluster = 2; cluster < max_cluster && !(fix && traversal_failed); cluster++) {
        uint32_t fat_val;
        /* One checked read per FAT sector, as the free count takes it. */
        if (fat32_fat_entry_snap(vol, cluster, snap, &snap_sector, &have_snap, &fat_val) != 0) {
            /* Unknown, so never freed; the walk result is not trustworthy.
             * The rest of the sector is skipped: it would fail the same way. */
            traversal_failed = 1;
            count_exact = 0;
            cluster |= FAT32_ENTRIES_PER_SECTOR - 1u;
            continue;
        }
        if (fat_val == FAT32_FREE)
            free_counted++;
        /* A cluster marked bad (or holding a reserved value) belongs to no
         * chain by design: it is not lost, and freeing it would hand known
         * bad media to the allocator. */
        if (fat_val >= FAT32_RESERVED_LO && fat_val <= FAT32_BAD)
            continue;
        if (fat_val != FAT32_FREE && !bitset_test(visited, cluster)) {
            lost_clusters++;   /* reported, never freed */
        }
    }
    /* A lost chain is left allocated: it may be the only copy of a file's
     * data (a torn entry write leaves the old chain named by nothing), and
     * freeing it would hand that data to the next file. Space stays lost
     * until a repair that can prove what each chain is recovers it (the
     * FAT32 chain-trust repair), never data. chkdsk without /f
     * does the same. */
    if (fix && lost_clusters) {
        vol->needs_repair = 1;   /* as any other lost cluster: no clean marker over it */
        /* A marker the mount could not read may still say clean, and nothing
         * else in the session need write. One that cannot be written is a
         * failed repair, as any other write here. */
        if (!vol->read_only && !vol->in_use_marked && fat32_set_dirty_marker(vol) != 0)
            repair_failed = 1;
        klog(LOG_WARN, "fsck", "%u lost clusters left allocated, not freed",
             (uint64_t)lost_clusters);
    }

    /* This pass read every FAT entry: its count is the volume's free count,
     * so the mount (and the next query) need not scan the FAT again. A read
     * that failed leaves the count unknown. */
    vol->fsinfo_free_count = count_exact ? free_counted : FSINFO_UNKNOWN;
    vol->fsinfo_count_exact = count_exact;
    if (vol->fsinfo_valid)
        vol->fsinfo_dirty = 1;

    /* Free the bitset */
    {
        uint32_t pg;
        uintptr_t base = mm_hhdm_to_phys(visited);
        for (pg = 0; pg < bitset_pages; pg++)
            pmm_free_frame(base + pg * 4096);
    }

    errors = cross_links + lost_clusters;
    if (fat_mirror > 0) {
        errors += (uint32_t)fat_mirror;
        if (fix)
            repair_failed = 1;
    }

    /* Report */
    klog((traversal_failed || (fix && (repair_failed || lost_clusters))) ? LOG_WARN : LOG_INFO, "fsck",
         "%u errors, %u cross-links, %u lost clusters -- %s",
         (uint64_t)errors, (uint64_t)cross_links, (uint64_t)lost_clusters,
         traversal_failed ? "Errors remain (partial walk)" :
         (fix && repair_failed) ? "Errors remain (a repair could not be written)" :
         (fix ? (lost_clusters ? "Lost clusters kept for repair" : errors ? "Fixed" : "Clean") :
                (errors ? "Errors remain" : "Clean")));

    /* Return contract:
     *   0  = filesystem is safe to use. In fix=1 mode this means
     *        the walk completed AND every repair write succeeded; the
     *        only thing that may be left is lost clusters, which are
     *        kept allocated and set needs_repair, so the volume is
     *        usable but is not marked clean. In fix=0 mode it means no
     *        errors were found.
     *   -1 = filesystem state is NOT trustworthy. Possible causes:
     *        (a) traversal_failed -- incomplete walk; no mutations
     *            possible without risking data loss.
     *        (b) repair_failed -- fix=1 attempted a FAT write
     *            (truncate or free) that returned -1; the FS may now
     *            be in a torn state somewhere between original and
     *            repaired.
     *        (c) fix=0 reported errors that have not been repaired.
     *
     * The auto-fsck-on-dirty-mount path in fat32_init relies on this
     * split: returning -1 for "I just fixed N errors" would falsely
     * fail every dirty mount that fsck actually repaired (service-
     * outage regression for common power-loss recovery). Conversely,
     * returning 0 after a torn repair would expose a corrupt FAT to
     * normal VFS writes -- worse than the original dirty mount. */
    if (traversal_failed || (fix && repair_failed))
        return -1;
    if (!fix && errors > 0)
        return -1;
    return 0;
}
