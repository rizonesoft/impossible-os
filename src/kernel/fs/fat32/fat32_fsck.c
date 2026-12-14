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
#include "libc/string.h"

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

/* 0, or -1 when the stack cannot grow (the caller marks the walk failed). */
static int dirq_push(struct fsck_dirq *q, uint32_t cluster)
{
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

/* The first clusters the directory being scanned has named so far, with the
 * size each name recorded: an open-addressed table of (cluster, size, gen)
 * triples. A slot is live only in the current generation, so moving on to the
 * next directory is one increment, and lookups and inserts are O(1) however
 * many names a directory holds. */
struct fsck_names {
    uint32_t *slots;
    uint32_t  cap;      /* slots, a power of two; 0 = none allocated */
    uint32_t  pages;
    uint32_t  used;     /* live slots in this generation */
    uint32_t  gen;      /* never 0: a zeroed slot is not live */
};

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
    for (k = names_hash(fc, n->cap); n->slots[3u * k + 2u] == n->gen; k = (k + 1u) & (n->cap - 1u))
        if (n->slots[3u * k] == fc)
            return (int32_t)k;
    return -1;
}

static void names_put(struct fsck_names *n, uint32_t fc, uint32_t size)
{
    uint32_t k = names_hash(fc, n->cap);

    while (n->slots[3u * k + 2u] == n->gen)
        k = (k + 1u) & (n->cap - 1u);
    n->slots[3u * k] = fc;
    n->slots[3u * k + 1u] = size;
    n->slots[3u * k + 2u] = n->gen;
    n->used++;
}

/* Record `fc` (not yet in the table) with its size. -1 when the table could
 * not grow. Kept at most half full, so every probe ends at a free slot. */
static int names_add(struct fsck_names *n, uint32_t fc, uint32_t size)
{
    if ((n->used + 1u) * 2u > n->cap) {
        struct fsck_names grown = { (uint32_t *)0, n->cap ? n->cap * 2u : 256u, 0, 0, n->gen };
        uint32_t k;

        grown.pages = (grown.cap * 12u + 4095u) / 4096u;
        grown.slots = (uint32_t *)pmm_alloc_run(grown.pages);
        if (!grown.slots)
            return -1;
        for (k = 0; k < grown.cap * 3u; k++)
            grown.slots[k] = 0;
        for (k = 0; k < n->cap; k++)
            if (n->slots[3u * k + 2u] == n->gen)
                names_put(&grown, n->slots[3u * k], n->slots[3u * k + 1u]);
        if (n->slots)
            pmm_free_run(n->slots, n->pages);
        *n = grown;
    }
    names_put(n, fc, size);
    return 0;
}

/* Forget every name: the next directory starts empty. */
static void names_next_dir(struct fsck_names *n)
{
    uint32_t k;

    n->used = 0;
    if (++n->gen == 0) {        /* wrapped: no stale slot may read as live */
        for (k = 0; k < n->cap * 3u; k++)
            n->slots[k] = 0;
        n->gen = 1;
    }
}

/* scan_directory: read one directory's entries (its own chain is already
 * marked in `visited`), marking every file chain it names and putting each
 * subdirectory reached for the first time on `q`. Returns the count of
 * cross-links detected. Sets *traversal_failed = 1 on ANY failure that left
 * the visited bitmap incomplete -- the caller MUST then skip the lost-cluster
 * recovery pass, which would otherwise claim every cluster the walk missed.
 *
 * A directory entry naming a directory already walked is a second path into
 * it: a cycle (an entry pointing back at an ancestor, or the root) or a
 * directory shared by two parents. It is never descended again, which is what
 * keeps a cyclic tree from walking forever; repair drops the entry, since the
 * directory and everything under it stay reachable through the first path. */
static uint32_t scan_directory(struct fat32_volume *vol, uint8_t *visited,
                               uint8_t *dir_seen, uint8_t *dir_chain,
                               struct fsck_names *names, uint32_t dir_cluster,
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
             * failed so fsck skips the lost-cluster recovery pass. */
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
                const struct fat32_lfn_entry *lfn =
                    (const struct fat32_lfn_entry *)de;
                int seq = lfn->seq & LFN_SEQ_MASK;

                if (lfn->seq & LFN_LAST_ENTRY) {
                    run.cluster = cur_cluster;
                    run.offset = i;
                    run.entries = (uint32_t)seq + 1u;
                    run.checksum = lfn->checksum;
                    run.next_seq = seq;
                }
                run.next_seq = (seq == run.next_seq && lfn->checksum == run.checksum)
                             ? seq - 1 : -1;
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
                if (!(de->attr & FAT32_ATTR_DIRECTORY) && de->file_size == 0)
                    continue;   /* no chain: an empty file */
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
                names->slots[3u * (uint32_t)slot + 1u] != de->file_size) {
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
                    int bound = (run.next_seq == 0 &&
                                 fat32_lfn_checksum(de->name) == run.checksum);

                    loc.de = *de;
                    loc.dir = FAT32_DIR_CACHE_NONE;
                    loc.ordinal = 0;
                    loc.cluster = cur_cluster;
                    loc.byte_offset = i;
                    loc.run_cluster = bound ? run.cluster : cur_cluster;
                    loc.run_offset = bound ? run.offset : i;
                    loc.run_entries = bound ? run.entries : 1u;
                    if (fat32_dir_remove_entries(vol, &loc) != 0) {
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
            run.next_seq = -1;

            if (!again) {
                if (names_add(names, fc, de->file_size) != 0) {
                    klog(LOG_ERROR, "fsck", "cannot grow the directory's name list");
                    *traversal_failed = 1;
                    return cross_links;
                }
            }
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
                if (dirq_push(q, fc) != 0) {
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
    struct fsck_names names = { (uint32_t *)0, 0, 0, 0, 1u };
    uint32_t seen_pages = ((max_cluster + 7u) / 8u + 4095u) / 4096u;
    uint32_t pmm_pages = 0;
    uint32_t cross_links = 0;
    uint32_t i;
    struct fsck_dirq q = { (uint32_t *)0, 0, 0, 0 };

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
    while (q.count > 0 && !*traversal_failed) {
        uint32_t dir = q.items[--q.count];

        cross_links += scan_directory(vol, visited, dir_seen, dir_chain, &names, dir,
                                      max_cluster, fix, traversal_failed, repair_failed, &q,
                                      cluster_buf);
        names_next_dir(&names);
    }
    if (names.slots)
        pmm_free_run(names.slots, names.pages);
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

/* Follow one lost chain from `head` through clusters of the lost set `lost`,
 * ending it where it would run into a free, live, already recovered or invalid
 * cluster. Returns its length, or 0 when a FAT read or write failed
 * (*fat_failed set on a failed write). */
static uint32_t fsck_salvage_chain(struct fat32_volume *vol, uint8_t *visited, const uint8_t *lost,
                                   uint32_t head, uint32_t max_cluster, int *fat_failed)
{
    uint32_t cur = head, n = 0, v;

    for (;;) {
        bitset_set(visited, cur);
        n++;
        if (fat32_read_fat_entry(vol, cur, &v) != 0)
            return 0;
        if (v >= FAT32_EOC)
            return n;
        if (v < 2 || v >= max_cluster || !bitset_test(lost, v) || bitset_test(visited, v)) {
            if (fat32_set_fat_entry(vol, cur, 0x0FFFFFFF) != 0) {
                klog(LOG_ERROR, "fsck", "end-of-chain write failed at cluster %u",
                     (uint64_t)cur);
                *fat_failed = 1;
                return 0;
            }
            return n;
        }
        cur = v;
    }
}

/* A recovered chain's file size: the whole chain, capped at the largest
 * size a FAT32 entry holds, so a 4 GiB chain keeps every byte a file could. */
uint32_t fsck_recovered_size(uint32_t clusters, uint32_t cluster_bytes)
{
    uint64_t b = (uint64_t)clusters * cluster_bytes;

    return b > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)b;
}

/* chkdsk's recovery of lost clusters: each lost chain becomes a file
 * FOUND.NNN\FILENNNN.CHK instead of free space, so data a torn directory
 * write orphaned (a replaced entry whose old chain no entry names any more)
 * can still be read back. The lost set is taken before anything is created,
 * so the clusters the recovery directory itself takes are never mistaken for
 * lost ones. A chain that cannot be published stays allocated: space is lost
 * until the next repair, never data. Returns 0 when every lost chain was
 * recovered, 1 when some stay allocated unrecovered (no memory, an
 * unreadable FAT sector, no room for the entry), -1 when a FAT write failed. */
static int fsck_salvage_lost(struct fat32_volume *vol, uint8_t *visited, uint32_t max_cluster,
                             uint32_t bitset_pages)
{
    uint32_t bpc = vol->bpb.sectors_per_cluster * 512u;
    uint32_t c, v, n, files = 0, kept = 0, found_dir = 0;
    uint8_t *lost, *pointed;
    int fat_failed = 0, no_dir = 0, unread = 0, pass;
    char name[16];

    lost = (uint8_t *)pmm_alloc_run(2u * bitset_pages);
    if (!lost) {
        klog(LOG_WARN, "fsck", "no memory to recover lost chains; they stay allocated");
        return 1;
    }
    pointed = lost + (size_t)bitset_pages * 4096u;
    __builtin_memset(lost, 0, (size_t)bitset_pages * 2u * 4096u);
    for (c = 2; c < max_cluster; c++) {
        if (bitset_test(visited, c))
            continue;
        if (fat32_read_fat_entry(vol, c, &v) != 0) {
            unread = 1;
            goto out;   /* unreadable: recover nothing, free nothing */
        }
        if (v == FAT32_FREE || (v >= FAT32_RESERVED_LO && v <= FAT32_BAD))
            continue;
        bitset_set(lost, c);
        if (v >= 2 && v < max_cluster)
            bitset_set(pointed, v);
    }
    /* Heads first (lost clusters no lost cluster links to); then what is
     * left, which is only cycles, entered anywhere. */
    for (pass = 0; pass < 2 && !fat_failed; pass++) {
        for (c = 2; c < max_cluster && !fat_failed; c++) {
            if (!bitset_test(lost, c) || bitset_test(visited, c) ||
                (pass == 0 && bitset_test(pointed, c)))
                continue;
            n = fsck_salvage_chain(vol, visited, lost, c, max_cluster, &fat_failed);
            if (n == 0) {
                kept++;
                continue;
            }
            if (!found_dir && !no_dir) {
                uint32_t k;
                struct fat32_dirent_loc loc;
                for (k = 0; k < 1000u && !found_dir; k++) {
                    int lr;
                    snprintf(name, sizeof(name), "FOUND.%03u", (unsigned)k);
                    lr = fat32_dir_lookup(vol, vol->bpb.root_cluster, name, &loc);
                    if (lr < 0)
                        break;
                    if (lr > 0)
                        continue;
                    if (fat32_create_dir_vol(vol, vol->bpb.root_cluster, name) != 0 ||
                        fat32_dir_lookup(vol, vol->bpb.root_cluster, name, &loc) != 1)
                        break;
                    found_dir = ((uint32_t)loc.de.first_cluster_hi << 16) | loc.de.first_cluster_lo;
                }
                if (!found_dir)
                    no_dir = 1;
            }
            snprintf(name, sizeof(name), "FILE%04u.CHK", (unsigned)files);
            if (no_dir || files > 9999u ||
                fat32_create_file_chain_vol(vol, found_dir, name, c,
                                            fsck_recovered_size(n, bpc)) != 0) {
                kept++;
                continue;
            }
            files++;
        }
    }
    if (files || kept)
        klog(LOG_WARN, "fsck", "lost chains: %u recovered to FOUND, %u left allocated",
             (uint64_t)files, (uint64_t)kept);
    if (files && scache_flush(vol) != 0)
        fat_failed = 1;
out:
    pmm_free_run((void *)lost, 2u * bitset_pages);
    if (fat_failed)
        return -1;
    return (kept || unread) ? 1 : 0;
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
         * a live file's tail would look lost and the recovery pass would claim
         * it. Stop before any repair touches the volume. */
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
     * unmarked file/subdir clusters; running the lost-cluster recovery
     * pass on an incomplete map would hand live data to a recovery
     * file, cross-linking it (deleting that file would then free a live
     * file's clusters). Read-only mode (fix=0) still scans to count
     * "lost-or-unwalked" clusters for the diagnostic, but does not
     * mutate the FAT. */
    if (traversal_failed) {
        klog(LOG_ERROR, "fsck",
             "directory traversal incomplete; SKIPPING lost-cluster "
             "recovery pass (would claim live data on a partial walk)");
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
            lost_clusters++;   /* recovered below, never freed */
        }
    }
    /* A lost chain may be the only copy of a file's data (a torn entry write
     * leaves the old chain named by nothing): repair recovers it to a file,
     * as chkdsk does, and frees nothing. A failed FAT write fails the mount. */
    /* This pass read every FAT entry: its count is the volume's free count,
     * so the mount (and the next query) need not scan the FAT again. A read
     * that failed leaves the count unknown. It is installed before the
     * recovery below, whose allocations then keep it exact. */
    vol->fsinfo_free_count = count_exact ? free_counted : FSINFO_UNKNOWN;
    vol->fsinfo_count_exact = count_exact;
    if (vol->fsinfo_valid)
        vol->fsinfo_dirty = 1;

    if (fix && !traversal_failed && lost_clusters) {
        int sr = fsck_salvage_lost(vol, visited, max_cluster, bitset_pages);

        if (sr < 0) {
            repair_failed = 1;
            vol->fsinfo_free_count = FSINFO_UNKNOWN;
            vol->fsinfo_count_exact = 0;
        } else if (sr > 0) {
            /* The volume mounts, but stays marked for repair: no clean
             * marker is written over a chain no file names yet, so the
             * next mount's repair tries again. */
            vol->needs_repair = 1;
        }
    }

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
    klog(LOG_INFO, "fsck",
         "%u errors, %u cross-links, %u lost clusters -- %s",
         (uint64_t)errors, (uint64_t)cross_links, (uint64_t)lost_clusters,
         traversal_failed ? "Errors remain (partial walk)" :
         (fix ? (errors ? "Fixed" : "Clean") :
                (errors ? "Errors remain" : "Clean")));

    /* Return contract:
     *   0  = filesystem is now consistent. In fix=1 mode this means
     *        the walk completed AND every repair write (truncate,
     *        end of chain, recovery) succeeded; the FS no longer has the errors fsck
     *        found. In fix=0 mode it means no errors were found.
     *   -1 = filesystem state is NOT trustworthy. Possible causes:
     *        (a) traversal_failed -- incomplete walk; no mutations
     *            possible without risking data loss.
     *        (b) repair_failed -- fix=1 attempted a FAT write
     *            (truncate, end of chain or recovery) that returned -1; the FS may now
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
