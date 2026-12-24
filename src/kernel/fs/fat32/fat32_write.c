/* ============================================================================
 * fat32_write.c -- Write API
 *
 * File creation, writing, deletion, renaming, truncation, rmdir,
 * attribute setting, and timestamp setting.
 * ============================================================================ */

#include "fat32_internal.h"

/* ---- Public write API ---- */

int fat32_create_file(uint32_t dir_cluster, const char *name)
{
    /* Legacy wrapper -- not used in multi-volume path.
     * VFS ops extract vol from node->fs_data and call internal functions. */
    (void)dir_cluster;
    (void)name;
    return -1;
}

int fat32_create_dir(uint32_t parent_cluster, const char *name)
{
    (void)parent_cluster;
    (void)name;
    return -1;
}

int fat32_write_file(uint32_t dir_cluster, const char *name,
                     const void *data, uint32_t size)
{
    (void)dir_cluster;
    (void)name;
    (void)data;
    (void)size;
    return -1;
}

/* ---- Internal volume-aware write functions ---- */

/* Write `de` into the directory: with a long-name run when `name` needs one,
 * otherwise as a lone short entry. Reports where it went, so a caller undoing this
 * removes exactly that entry: a name could resolve to another file. An FAT32_ENTRY_ value. */
static int fat32_dir_publish(struct fat32_volume *vol, uint32_t dir_cluster,
                             const char *name, const struct fat32_dir_entry *de,
                             struct fat32_dirent_loc *loc)
{
    int rc;

    if (fat32_dir_stage(vol, dir_cluster, name, de, loc) != 0)
        return FAT32_ENTRY_NOT_LANDED;
    rc = fat32_dir_commit(vol, loc, 0);
    if (rc == FAT32_ENTRY_NOT_LANDED)
        (void)fat32_dir_discard_entries(vol, loc);
    else
        fat32_dir_names_changed(vol, dir_cluster);
    return rc;
}

/* A new entry that may be on the device keeps its chain and stays live in the cache, owed:
 * its name is taken and a delete of it works, so nothing else gets the name or the clusters
 * while a power loss could bring it back. One known absent gives the chain back. */
static void fat32_publish_failed(struct fat32_volume *vol, int rc, uint32_t chain)
{
    if (rc == FAT32_ENTRY_NOT_LANDED)
        fat32_free_chain(vol, chain);
    else
        klog(LOG_WARN, "fat32", "a new entry for cluster %u is not confirmed on the device; it stays",
             (uint64_t)chain);
}

int fat32_create_file_vol(struct fat32_volume *vol, uint32_t dir_cluster,
                           const char *name)
{
    struct fat32_dir_entry de;
    struct fat32_dirent_loc existing;
    uint32_t first_cluster;
    int i, rc;

    if (!name || !fat32_name_storable(name))
        return -1;

    /* A second entry for a name already taken would shadow nothing and leak on
     * every boot, so this refuses as fat32_create_dir_vol does: found, or absence
     * not proven. */
    if (fat32_dir_lookup(vol, dir_cluster, name, &existing) != 0)
        return -1;

    for (i = 0; i < 32; i++)
        ((uint8_t *)&de)[i] = 0;

    /* No 8.3 name left for it refuses the file before anything is written. */
    if (fat32_generate_sfn(vol, dir_cluster, name, NULL, de.name) != 0)
        return -1;

    first_cluster = fat32_alloc_cluster(vol);
    if (first_cluster == 0)
        return -1;

    if (fat32_zero_cluster(vol, first_cluster) != 0) {
        fat32_free_chain(vol, first_cluster);
        return -1;
    }

    de.attr = FAT32_ATTR_ARCHIVE;
    de.first_cluster_hi = (uint16_t)(first_cluster >> 16);
    de.first_cluster_lo = (uint16_t)(first_cluster & 0xFFFF);
    de.file_size = 0;
    fat32_stamp_create(&de);

    rc = fat32_dir_publish(vol, dir_cluster, name, &de, &existing);
    if (rc != FAT32_ENTRY_LANDED) {
        fat32_publish_failed(vol, rc, first_cluster);
        return -1;
    }
    return 0;
}

int fat32_create_dir_vol(struct fat32_volume *vol, uint32_t parent_cluster,
                          const char *name)
{
    struct fat32_dir_entry de;
    struct fat32_dirent_loc existing;
    uint32_t new_cluster, up, i;
    uint8_t dot_buf[512] __attribute__((aligned(4)));
    struct fat32_dir_entry *dot;
    int rc;

    if (!name || !fat32_name_storable(name))
        return -1;

    /* Idempotent guard: refuse to create a duplicate directory. Without
     * this, re-running (e.g. the BlackBox X:\ skeleton on every boot)
     * would allocate a fresh cluster and write a second dirent for an
     * already-present name, leaking clusters and dir slots on the volume
     * while logging false "created" success. A non-zero result means
     * either the child already exists (1) or absence could not be proven
     * (-1, I/O or malformed chain); in BOTH cases we refuse rather than
     * risk a duplicate. Callers that re-run for self-healing rely on -1
     * meaning "already there or could not create", never "created a
     * duplicate". */
    if (fat32_dir_lookup(vol, parent_cluster, name, &existing) != 0)
        return -1;

    for (i = 0; i < sizeof(de); i++)
        ((uint8_t *)&de)[i] = 0;
    if (fat32_generate_sfn(vol, parent_cluster, name, NULL, de.name) != 0)
        return -1;

    new_cluster = fat32_alloc_cluster(vol);
    if (new_cluster == 0)
        return -1;

    /* Its cluster is on the device, cleared and with its first entries, before its name is:
     * the search for a place for the name asks for that. */
    vol->clears_unstored = 1;
    if (fat32_zero_cluster(vol, new_cluster) != 0) {
        fat32_free_chain(vol, new_cluster);
        return -1;
    }

    /* The new directory's own "." and "..". A ".." that leads to the root holds 0, whatever
     * the root's cluster (Microsoft FAT specification, "Directory Creation"). */
    __builtin_memset(dot_buf, 0, 512);
    dot = (struct fat32_dir_entry *)dot_buf;
    up = parent_cluster == vol->bpb.root_cluster ? 0u : parent_cluster;
    for (i = 0; i < 2u; i++) {
        uint32_t to = i ? up : new_cluster;

        __builtin_memset(dot[i].name, ' ', sizeof(dot[i].name));
        __builtin_memset(dot[i].name, '.', i + 1u);
        dot[i].attr = FAT32_ATTR_DIRECTORY;
        dot[i].first_cluster_hi = (uint16_t)(to >> 16);
        dot[i].first_cluster_lo = (uint16_t)to;
        fat32_stamp_create(&dot[i]);
    }

    if (fat32_write_dir_sector(vol, cluster_to_sector(vol, new_cluster), dot_buf) != 0) {
        fat32_free_chain(vol, new_cluster);
        return -1;
    }

    /* The rest of the entry for the parent */
    de.attr = FAT32_ATTR_DIRECTORY;
    de.first_cluster_hi = (uint16_t)(new_cluster >> 16);
    de.first_cluster_lo = (uint16_t)(new_cluster & 0xFFFF);
    de.file_size = 0;
    fat32_stamp_create(&de);

    rc = fat32_dir_publish(vol, parent_cluster, name, &de, &existing);
    /* The new directory's cluster may have been a removed one's: no index
     * of that one may stand for it. */
    fat32_dir_names_changed(vol, new_cluster);
    if (rc != FAT32_ENTRY_LANDED) {
        fat32_publish_failed(vol, rc, new_cluster);
        return -1;
    }
    return 0;
}

/* The open-file slot of the file whose entry is at `loc` in directory `dir`, or NULL. */
static struct fat32_file *fat32_open_slot(struct fat32_volume *vol, uint32_t dir,
                                          const struct fat32_dirent_loc *loc)
{
    uint32_t i;

    for (i = 0; i < FAT32_MAX_OPEN_FILES; i++) {
        struct fat32_file *o = &vol->open_files[i];

        if (o->in_use && o->dir_cluster == dir && o->dirent_cluster == loc->cluster &&
            o->dirent_offset == loc->byte_offset && __builtin_memcmp(o->sfn, loc->de.name, 11) == 0)
            return o;
    }
    return (struct fat32_file *)0;
}

/* Whether the file of `loc` in directory `dir` is open. The VFS asks the same of the name it
 * was given, which may be another name of the file: an 8.3 name finds it here and not in a
 * listing. `closing` is the node whose last close deletes it, or NULL: the entry must be
 * that node's still, not one that took its name. Volume lock held. */
static int fat32_entry_in_use(struct fat32_volume *vol, uint32_t dir, const struct fat32_dirent_loc *loc,
                              const struct fat32_file *closing)
{
    const struct fat32_file *slot = fat32_open_slot(vol, dir, loc);

    if (closing)
        return slot != closing;
    return slot && slot->node.ref_count != 0;
}

/* The slot of a file that is gone names none from here on, so it is never handed out for
 * the next file of that name. The byte is the one that marks a deleted entry. */
static void fat32_open_slot_gone(struct fat32_volume *vol, uint32_t dir, const struct fat32_dirent_loc *loc)
{
    struct fat32_file *slot = fat32_open_slot(vol, dir, loc);

    if (slot)
        slot->sfn[0] = 0xE5;
}

static int fat32_delete_file_entry(struct fat32_volume *vol, uint32_t dir_cluster,
                                   const struct fat32_dirent_loc *loc, const struct fat32_file *closing)
{
    uint32_t first;

    if (loc->de.attr & FAT32_ATTR_DIRECTORY)
        return -1;           /* would orphan its tree; rmdir owns directories */
    if (fat32_entry_in_use(vol, dir_cluster, loc, closing))
        return -1;

    /* The entry leaves the disk before its clusters return to the free pool,
     * so no live entry ever points at freed clusters. */
    if (fat32_dir_remove_entries(vol, loc) != 0)
        return -1;
    fat32_open_slot_gone(vol, dir_cluster, loc);

    first = ((uint32_t)loc->de.first_cluster_hi << 16) | loc->de.first_cluster_lo;
    if (first >= 2)
        fat32_free_chain(vol, first);
    return 0;
}

int fat32_delete_file_vol(struct fat32_volume *vol, uint32_t dir_cluster, const char *name)
{
    struct fat32_dirent_loc loc;

    if (fat32_dir_lookup(vol, dir_cluster, name, &loc) != 1)
        return -1;
    return fat32_delete_file_entry(vol, dir_cluster, &loc, (const struct fat32_file *)0);
}

/* A renamed file's open node goes with it: a slot is found by its entry's place and short
 * name, so one left there would be handed out for the next file made there, whose
 * writes would land in this one; and a delete on close goes by the same place. `shown` is
 * the name the entry is listed by from here on. Volume lock held, at the point the file's
 * entry changes. */
static void fat32_open_slot_renamed(struct fat32_volume *vol, uint32_t dir,
                                    const struct fat32_dirent_loc *was,
                                    const struct fat32_dirent_loc *now, const char *shown)
{
    struct fat32_file *slot = fat32_open_slot(vol, dir, was);

    if (was->cluster != now->cluster || was->byte_offset != now->byte_offset)
        fat32_open_slot_gone(vol, dir, now);   /* the file replaced */
    if (!slot)
        return;
    __builtin_memcpy(slot->sfn, now->de.name, sizeof(slot->sfn));
    slot->dirent_cluster = now->cluster;
    slot->dirent_offset = now->byte_offset;
    fat32_strcpy(slot->node.name, shown, VFS_MAX_NAME);
}

/* Replace an existing file with `src`, keeping every failure and every crash
 * point on one side of "dst is the old file or the new one", with no point at
 * which two entries own one chain: a later truncate or delete through either name
 * would free the other's data, and a publisher reopens its temp with O_TRUNC.
 *
 * So the source entry goes first; an interruption there costs only the unpublished
 * data, as lost clusters fsck reclaims, and the caller was told it failed. The
 * source is therefore the unpublished side: a caller moving data it has already
 * published (a log rotation) deletes the target and renames to the free name,
 * which keeps the data under one name or both across a crash. The
 * switch is then one write: dst's own short entry takes src's first cluster, size
 * and attributes, in a single sector. dst keeps its slot and long name, so nothing
 * is allocated and no step can leave the name missing. The source keeps its long-name
 * slots until the switch has landed, so one that did not gives the source back whole by
 * one byte. The old chain is freed last.
 *
 * scache_flush hands the phases to the device in turn. One with a volatile cache may
 * still make them durable in another order: the two entries both ways round leave what a
 * crash between them does, so the switch waits for src's data and chain and then for the end
 * of src's entry, unless one sector holds both entries, and the free for the switch
 * (fat32_device_order).
 *
 * A case-only difference between the requested name and dst's stored long name
 * keeps the stored spelling. */
#define RENAME_REPLACE_SLOTS 16     /* src's run and dst: 4 sectors at most, and their FAT links */

static int fat32_rename_replace(struct fat32_volume *vol, uint32_t dir_cluster,
                                const struct fat32_dirent_loc *src,
                                const struct fat32_dirent_loc *dst, const char *new_name)
{
    struct fat32_dirent_loc switched = *dst;
    uint32_t src_first = ((uint32_t)src->de.first_cluster_hi << 16) |
                         src->de.first_cluster_lo;
    uint32_t old_first = ((uint32_t)dst->de.first_cluster_hi << 16) |
                         dst->de.first_cluster_lo;
    uint8_t sector_buf[512];
    char *kept = (char *)0;   /* dst's own name, for src's open node */
    int j, landed = FAT32_ENTRY_NOT_LANDED, rc = -1;

    if ((src->de.attr | dst->de.attr) & FAT32_ATTR_DIRECTORY) {
        klog(LOG_WARN, "fat32", "rename replace-existing: directory; refused");
        return -1;
    }

    if (fat32_entry_in_use(vol, dir_cluster, dst, (const struct fat32_file *)0))
        return -1;              /* in use: its handles would go on with a freed chain */

    /* The file goes by the name dst's entry keeps, which new_name may only be the 8.3
     * alias or another case of. */
    if (fat32_open_slot(vol, dir_cluster, src)) {
        kept = (char *)kmalloc(FAT32_MAX_NAME);
        if (!kept)
            return -1;
        if (fat32_dir_entry_name(vol, dst, kept) != 0)
            goto out;
    }

    /* src's data and chain must be on the device before anything can publish it. Sectors the
     * device keeps refusing hold their slots: with too few left, src's or dst's could be
     * thrown out between the steps below, and a switch that fails could not be undone. */
    if (scache_flush(vol) != 0 || !scache_has_room(vol, RENAME_REPLACE_SLOTS) || fat32_device_order(vol) != 0)
        goto out;

    /* Whatever can fail without losing anything fails here. Reading dst's sector now,
     * after the last walk of the directory and with no unwritten sector left to take every
     * slot, makes the switch below a write into the cache: removing src touches far fewer
     * sectors than the cache holds, so the sector cannot be evicted in between. */
    if (fat32_read_sector(vol, cluster_to_sector(vol, dst->cluster) +
                               dst->byte_offset / 512u, sector_buf) != 0)
        goto out;

    /* With dst's own entry still owed, a switch that did not land could not be told from a torn
     * one, and src would be gone for it. With a slot of its long name owed, the file would go by
     * dst's 8.3 name alone after a power cut. */
    if (fat32_dir_run_still_owed(vol, dst))
        goto out;

    if (fat32_dir_remove_short(vol, src) != FAT32_ENTRY_LANDED) {
        klog(LOG_WARN, "fat32", "rename: source entry not removed; nothing changed");
        goto out;
    }

    switched.de = src->de;
    for (j = 0; j < 11; j++)
        switched.de.name[j] = dst->de.name[j];
    if (fat32_dir_same_sector(src, dst) || fat32_device_order(vol) == 0) {
        landed = fat32_dir_rewrite_entry(vol, &switched) != 0 ? FAT32_ENTRY_NOT_LANDED
               : fat32_dir_flush_loc(vol, dst, &dst->de, &switched.de);
        if (landed == FAT32_ENTRY_NOT_LANDED)
            fat32_dir_put_back(vol, dst);
    }
    fat32_dir_names_changed(vol, src->dir);
    fat32_dir_names_changed(vol, dst->dir);
    if (landed == FAT32_ENTRY_NOT_LANDED) {
        struct fat32_dir_entry gone = src->de;

        gone.name[0] = 0xE5;
        if (fat32_dir_rewrite_entry(vol, src) == 0 &&
            fat32_dir_flush_loc(vol, src, &gone, &src->de) == FAT32_ENTRY_LANDED &&
            fat32_device_order(vol) == 0) {
            klog(LOG_WARN, "fat32", "rename: destination entry not switched; nothing changed");
            goto out;
        }
        fat32_ask_repair(vol);
        klog(LOG_WARN, "fat32", "rename: destination entry not switched, and the source entry "
             "may not be back on the device");
        goto out;
    }
    /* dst names src's chain from here on, on the device or not yet known to: a listing
     * still holding dst's old entry would open the old chain. */
    fat32_open_slot_renamed(vol, dir_cluster, src, &switched, kept ? kept : new_name);
    fat32_dir_remove_run(vol, src);
    if (landed == FAT32_ENTRY_UNKNOWN) {
        /* The switch stays in the cache, which writes it at the next flush;
         * once it lands nothing owns the old chain, which stays allocated. */
        fat32_ask_repair(vol);
        klog(LOG_WARN, "fat32", "rename: destination switch not yet on the device");
        goto out;
    }

    if (old_first >= 2 && old_first != src_first) {
        /* Freed only when the switch is durable: the other way round, a power cut leaves dst
         * its old entry and clusters another file may have. */
        if (fat32_device_order(vol) == 0) {
            fat32_free_chain(vol, old_first);
            scache_flush(vol);
        } else {
            fat32_ask_repair(vol);      /* which frees it */
        }
    }
    rc = 0;

out:
    kfree(kept);
    return rc;
}

/* Give `src` a name nothing else holds. The new entries reach the device before the
 * old ones go, so a crash leaves the file under both names rather than none, since
 * a file losing its only name is unrecoverable. Two entries in different sectors
 * cannot change together, so that window cannot be ordered away; fat32_fsck closes
 * it on the dirty mount that follows, keeping one name: two entries of one chain are
 * one file. An empty file with no chain keeps both, as two empty files, and the log
 * says so (struct fat32_rename_record). A publication that fails is taken back, and the
 * rename fails; one that can be neither taken back nor shown absent seals the volume.
 * A new short name and a new run are written together: a run is bound to its short
 * name by checksum. */

/* Both names of one file may be on the device: a change made through either (a
 * truncate, a delete) would leave the next mount a pair it cannot reconcile, or
 * free the other's data. So the volume takes no more writes this session. The
 * in-use marker went to the device before any of the rename's writes, so the next
 * mount repairs it, keeping one name. `gone` is the name lookups lose meanwhile:
 * only in the cache, and only its short entry, so a name the repair keeps is whole. What
 * the cache holds unwritten is this rename's alone, since it began with nothing owed: it
 * stays there for lookups and is owed to nobody, so the other files close as usual. */
static void fat32_rename_seal(struct fat32_volume *vol, const struct fat32_dirent_loc *gone)
{
    fat32_ask_repair(vol);
    (void)fat32_dir_hide_entry(vol, gone);
    scache_keep_in_memory(vol);
    vol->read_only = 1;   /* after the hiding, which writes only the cache */
}

/* Take back new entries that may have been published. The short entry goes first and alone,
 * then its slots; only a device known to hold no such entry leaves the old name the file's
 * only one. Known is durable, unless one sector holds both names: a device may make a later
 * change of the old entry durable before this removal, and a power cut would then leave two
 * entries that disagree, which no repair picks one of. */
static int fat32_rename_unpublish(struct fat32_volume *vol, const struct fat32_dirent_loc *src,
                                  const struct fat32_dirent_loc *pub, const char *new_name)
{
    if (fat32_dir_remove_entries(vol, pub) == FAT32_ENTRY_LANDED &&
        (fat32_dir_same_sector(src, pub) || fat32_device_order(vol) == 0)) {
        klog(LOG_WARN, "fat32", "rename: entries for '%s' did not reach the device; "
             "rolled back", new_name);
        return 0;
    }
    fat32_rename_seal(vol, pub);
    klog(LOG_ERROR, "fat32", "rename: entries for '%s' not confirmed taken back, "
         "volume read-only until repair", new_name);
    return -1;
}

static int fat32_rename_to_free_name(struct fat32_volume *vol, uint32_t dir_cluster,
                                     const struct fat32_dirent_loc *src,
                                     const char *new_name)
{
    struct fat32_dir_entry de = src->de;
    struct fat32_dirent_loc pub;
    uint8_t probe[512];
    char alias[FAT32_SFN_STR];
    int landed, recorded = fat32_entry_chainless(&de);

    /* The old entries' sectors come into the cache first: one that cannot be
     * read refuses the rename before anything is written, rather than after
     * the new name is published, when the old name could no longer be taken
     * away and both would name one chain. */
    if (fat32_read_sector(vol, cluster_to_sector(vol, src->cluster) + src->byte_offset / 512u, probe) != 0 ||
        fat32_read_sector(vol, cluster_to_sector(vol, src->run_cluster) + src->run_offset / 512u,
                          probe) != 0) {
        klog(LOG_WARN, "fat32", "rename: old entries of '%s' cannot be read; nothing changed", new_name);
        return -1;
    }
    /* A rename may have to stop every later write (fat32_rename_seal), and it copies the old
     * entry: both need the device to have all the cache owes, whoever was told of it. A
     * write that cannot land refuses the rename here, or in the staging. */
    if (scache_flush_all(vol) != 0 || fat32_generate_sfn(vol, dir_cluster, new_name, src, de.name) != 0 ||
        fat32_dir_stage(vol, dir_cluster, new_name, &de, &pub) != 0) {
        klog(LOG_WARN, "fat32", "rename: could not prepare entries for '%s'; nothing changed", new_name);
        return -1;
    }
    if (recorded)
        recorded = fat32_rename_record_write(vol, src, &pub);
    landed = fat32_dir_commit(vol, &pub, 1);
    if (landed == FAT32_ENTRY_NOT_LANDED) {
        (void)fat32_dir_discard_entries(vol, &pub);
        klog(LOG_WARN, "fat32", "rename: entries for '%s' did not reach the device; nothing changed", new_name);
        if (recorded)
            fat32_rename_record_clear(vol);
        return -1;
    }
    /* The old name goes only when the new one is durable: a device may make the removal durable
     * first, and a power cut would then leave the file no name. */
    if (landed == FAT32_ENTRY_UNKNOWN || fat32_device_order(vol) != 0) {
        if (fat32_rename_unpublish(vol, src, &pub, new_name) == 0 && recorded)
            fat32_rename_record_clear(vol);
        return -1;
    }
    if (!fat32_needs_lfn(new_name))
        fat32_short_name_to_str(pub.de.name, alias);
    fat32_open_slot_renamed(vol, dir_cluster, src, &pub, fat32_needs_lfn(new_name) ? new_name : alias);
    /* Nor may a change made through the new name become durable before the removal, unless one
     * sector holds both: the two entries would then disagree, and no repair picks one. */
    if (fat32_dir_remove_entries(vol, src) != FAT32_ENTRY_LANDED ||
        (!fat32_dir_same_sector(src, &pub) && fat32_device_order(vol) != 0)) {
        /* The removal may have reached the device although it reported failure, and
         * the new entries already have. Taking them back could land before the old
         * entry's restoration and leave the file with no name, so they stay. */
        fat32_rename_seal(vol, src);
        klog(LOG_ERROR, "fat32", "rename: old entries for '%s' not confirmed removed, "
             "volume read-only until repair", new_name);
        return 0;   /* the new name is on the device: the rename stands */
    }
    if (recorded)
        fat32_rename_record_clear(vol);
    return 0;
}

/* Rename the file of the entry `src`, which goes by `old_name`: read only before the
 * rename is made, which rewrites the name of an open node. */
static int fat32_rename_entry(struct fat32_volume *vol, uint32_t dir_cluster,
                              const struct fat32_dirent_loc *src, const char *old_name,
                              const char *new_name, uint32_t flags)
{
    struct fat32_dirent_loc dst;
    int rc, dst_rc;

    if (!new_name || !fat32_name_storable(new_name))
        return -1;

    dst_rc = fat32_dir_lookup(vol, dir_cluster, new_name, &dst);
    if (dst_rc < 0) {
        klog(LOG_WARN, "fat32", "rename: dst '%s' lookup failed", new_name);
        return -1;
    }

    /* The new name already resolves to this file: nothing to do if it is spelled
     * the same, otherwise this is a respelling and needs fresh entries. */
    if (dst_rc == 1 && dst.cluster == src->cluster &&
        dst.byte_offset == src->byte_offset) {
        const char *a = old_name, *b = new_name;
        char alias[FAT32_SFN_STR];

        while (*a && *a == *b) { a++; b++; }
        if (*a == *b)
            return 0;

        /* A disk written elsewhere can hold another file that goes by this name in
         * another case. Fresh entries land after it, and the name would then open that
         * file, so the respelling is refused as the taken name it is. */
        if (fat32_dir_name_taken(vol, dir_cluster, new_name, src) != 0) {
            klog(LOG_WARN, "fat32", "rename: another file goes by '%s' too; refused", new_name);
            return -1;
        }

        /* Its own short name needs no new entry, only losing the long one. Fresh
         * entries could not take it anyway: the file already holds that short name. */
        fat32_short_name_to_str(src->de.name, alias);
        if (!fat32_needs_lfn(new_name) && fat32_strcasecmp(alias, new_name)) {
            /* The short entry is all that is left of the name: the device must have it. */
            if (fat32_dir_run_still_owed(vol, src))
                return -1;
            rc = fat32_dir_drop_long_name(vol, src);
            if (rc == 0)
                fat32_open_slot_renamed(vol, dir_cluster, src, src, alias);
            return rc;
        }
        dst_rc = 0;
    }

    if (dst_rc == 1) {
        if (!(flags & VFS_RENAME_REPLACE_EXISTING))
            return -1;
        return fat32_rename_replace(vol, dir_cluster, src, &dst, new_name);
    }
    return fat32_rename_to_free_name(vol, dir_cluster, src, new_name);
}

int fat32_rename_vol(struct fat32_volume *vol, uint32_t dir_cluster,
                      const char *old_name, const char *new_name,
                      uint32_t flags)
{
    struct fat32_dirent_loc src;
    int rc = fat32_dir_lookup(vol, dir_cluster, old_name, &src);

    if (rc != 1) {
        klog(LOG_WARN, "fat32", "rename: source '%s' not found (lookup rc=%d)",
             old_name, (uint64_t)rc);
        return -1;
    }
    return fat32_rename_entry(vol, dir_cluster, &src, old_name, new_name, flags);
}

int fat32_rename_open(struct fat32_volume *vol, const struct fat32_file *f, const char *new_name,
                      uint32_t flags)
{
    struct fat32_dirent_loc src;

    if (fat32_dir_own_loc(vol, f, &src) != 0)
        return -1;
    return fat32_rename_entry(vol, f->dir_cluster, &src, f->node.name, new_name, flags);
}

/* Set the size of the file whose short entry is at `off` of `buf`, as read from `sector` of
 * the directory `dir_cluster`,
 * and free what a shrink leaves over. 0, or -1 with nothing changed. */
static int truncate_entry(struct fat32_volume *vol, uint32_t dir_cluster, uint32_t sector, uint32_t off,
                          uint8_t *buf, uint32_t new_size)
{
    uint32_t bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    struct fat32_dir_entry *de = (struct fat32_dir_entry *)&buf[off];
    struct fat32_dir_entry was = *de;
    uint32_t fc = ((uint32_t)de->first_cluster_hi << 16)
                | (uint32_t)de->first_cluster_lo;
    uint32_t keep_last = 0;   /* last kept cluster of a shrink, 0 = none */
    /* The validated tail as runs of consecutive clusters, so the
     * release frees it without walking the chain a second time.
     * It grows with the tail; one that could not grow makes the
     * release walk the chain instead. */
    struct fat32_run_list runs = FAT32_RUN_LIST_INIT;

    if (new_size < de->file_size && new_size > 0 && fc >= 2) {
        uint32_t clusters_needed =
            (new_size - 1) / bytes_per_cluster + 1;   /* new_size > 0 */
        uint32_t ci;

        struct fat32_chain_walk cut_walk = FAT32_CHAIN_WALK_INIT;
        uint32_t c, next = FAT32_EOC;
        int ended = 0;   /* the kept part already ends the chain */

        /* The checked reader: this walk decides what is freed, and
         * the unchecked one reads a failed sector as end of chain,
         * which would cut the file short. A failed read cuts nothing. */
        keep_last = fc;
        for (ci = 1; ci < clusters_needed; ci++) {
            if (fat32_chain_visit(vol, keep_last, &cut_walk) != 0 ||
                fat32_read_fat_entry(vol, keep_last, &next) != 0) {
                keep_last = 0;
                break;
            }
            if (next < 2 || next >= FAT32_EOC) {
                ended = 1;
                break;
            }
            keep_last = next;
        }
        /* The rest of the chain must end without coming back: a tail
         * that links into the kept clusters would free them with it,
         * and the entry would name a cluster the allocator hands out
         * again. A chain that does not end cleanly is cut by size
         * only, and nothing is freed (fsck owns a corrupt chain). */
        for (c = keep_last; !ended && c >= 2 && c < FAT32_EOC; c = next) {
            if (fat32_chain_visit(vol, c, &cut_walk) != 0 ||
                fat32_read_fat_entry(vol, c, &next) != 0 || next == FAT32_FREE) {
                klog(LOG_WARN, "fat32", "truncate: chain from cluster %u does not end "
                     "cleanly; nothing freed", (uint64_t)fc);
                keep_last = 0;
                break;
            }
            if (c != keep_last)
                fat32_run_list_add(&runs, c);
        }
    }

    /* The entry reaches the device BEFORE any cluster returns to the
     * free pool, as in fat32_delete_file_vol. Unless the device has the
     * change, the entry is put back as it was and nothing is freed. Its
     * success is the ordering point: the frees below only dirty the
     * cache, which reaches the device after this write. (A volatile
     * DEVICE cache can still reorder them: that barrier is the FAT32
     * metadata ordering work, since the device sync is not taken under
     * vol->lock.) */
    if (new_size == 0) {
        de->first_cluster_hi = 0;
        de->first_cluster_lo = 0;
    }
    de->file_size = new_size;
    if (fat32_dir_change_entry(vol, dir_cluster, sector, (uint32_t)((uint8_t *)de - buf), &was, buf) !=
        FAT32_ENTRY_LANDED) {
        fat32_run_list_free(&runs);
        return -1;
    }

    if (new_size == 0) {
        if (fc >= 2)
            fat32_free_chain(vol, fc);
    } else if (keep_last >= 2) {
        uint32_t tail;
        if (fat32_read_fat_entry(vol, keep_last, &tail) != 0)
            tail = FAT32_EOC;   /* unreadable: cut and free nothing */
        /* The cut is cached like any FAT write and flushes in
         * cache-slot order, so it must reach the device before the
         * tail is freed: otherwise the retained cluster can still
         * link to clusters another file is given. If the cut does
         * not land, the tail stays allocated (lost clusters fsck
         * reclaims) and the new size, already on disk, stands. */
        if (tail >= 2 && tail < FAT32_EOC) {
            if (fat32_cut_chain(vol, fc, keep_last) == 0 &&
                scache_flush(vol) == 0)
                fat32_release_tail(vol, tail, &runs);
            else {
                /* A later flush can still land the cut, which
                 * detaches the tail for good: only a repair
                 * finds it, so no clean marker may skip one. */
                fat32_ask_repair(vol);
                klog(LOG_WARN, "fat32", "truncate: chain cut not durable; "
                     "tail at cluster %u left allocated", (uint64_t)tail);
            }
        }
    }

    /* A size and a first cluster changed, no name: the indexes stay. */
    fat32_dir_listing_drop(vol);
    fat32_run_list_free(&runs);
    return 0;
}

int fat32_truncate(struct fat32_volume *vol, uint32_t dir_cluster,
                    const char *name, uint32_t new_size)
{
    struct fat32_dirent_loc loc;
    uint8_t *buf;
    uint32_t sector;
    int rc = -1;

    if (fat32_dir_lookup(vol, dir_cluster, name, &loc) != 1)
        return -1;
    buf = (uint8_t *)kmalloc(512);
    if (!buf)
        return -1;
    sector = cluster_to_sector(vol, loc.cluster) + loc.byte_offset / 512u;
    if (fat32_read_dir_sectors(vol, sector, 1, buf) == 0)
        rc = truncate_entry(vol, dir_cluster, sector, loc.byte_offset % 512u, buf, new_size);
    kfree(buf);
    return rc;
}

int fat32_truncate_file(struct fat32_volume *vol, struct fat32_file *f, uint32_t new_size)
{
    uint8_t *buf = (uint8_t *)kmalloc(512);
    uint32_t sector, off;
    int rc = -1;

    if (!buf)
        return -1;
    if (fat32_own_entry(vol, f, buf, &sector, &off) == 0)
        rc = truncate_entry(vol, f->dir_cluster, sector, off, buf, new_size);
    kfree(buf);
    return rc;
}

/* 1 = holds nothing but its dot entries, 0 = holds something, -1 = could not be
 * read to the end. Only a complete read may call a directory empty, because the
 * answer decides whether its clusters are freed. */
static int fat32_dir_is_empty(struct fat32_volume *vol, uint32_t cluster)
{
    uint32_t bytes_per_cluster = vol->bpb.sectors_per_cluster * 512;
    struct fat32_chain_walk walk = FAT32_CHAIN_WALK_INIT;
    uint8_t *buf = (uint8_t *)kmalloc(bytes_per_cluster);
    int result = -1;

    if (!buf)
        return -1;

    do {                          /* a first cluster that is an end mark is visited too, and refused */
        uint32_t i;

        if (fat32_chain_visit(vol, cluster, &walk) != 0 ||
            fat32_read_dir_sectors(vol, cluster_to_sector(vol, cluster),
                                     vol->bpb.sectors_per_cluster, buf) != 0)
            goto out;

        for (i = 0; i < bytes_per_cluster; i += 32) {
            const struct fat32_dir_entry *child =
                (const struct fat32_dir_entry *)&buf[i];

            int kind = fat32_dirent_kind(child);

            if (kind == FAT32_DE_END) { result = 1; goto out; }
            if (kind == FAT32_DE_FILE) { result = 0; goto out; }
        }
        if (fat32_next_cluster_checked(vol, cluster, &cluster) != 0)
            goto out;
    } while (cluster < FAT32_EOC);
    result = 1;

out:
    kfree(buf);
    return result;
}

static int fat32_delete_dir_entry(struct fat32_volume *vol, uint32_t parent_cluster,
                                  const struct fat32_dirent_loc *loc, const struct fat32_file *closing)
{
    uint32_t first;

    if (!(loc->de.attr & FAT32_ATTR_DIRECTORY) ||
        fat32_entry_in_use(vol, parent_cluster, loc, closing))
        return -1;

    first = ((uint32_t)loc->de.first_cluster_hi << 16) | loc->de.first_cluster_lo;
    if (fat32_dir_is_empty(vol, first) != 1)
        return -1;

    if (fat32_dir_remove_entries(vol, loc) != 0)
        return -1;
    fat32_open_slot_gone(vol, parent_cluster, loc);
    /* A listing of the directory just removed names a cluster that is free now
     * and may become another directory's: it must not be taken as that one's. */
    if (vol->dir_cached_cluster == first) {
        fat32_dir_listing_drop(vol);
        vol->dir_cached_cluster = FAT32_DIR_CACHE_NONE;
    }
    fat32_dir_names_changed(vol, first);
    if (first >= 2)
        fat32_free_chain(vol, first);
    scache_flush(vol);
    return 0;
}

int fat32_rmdir(struct fat32_volume *vol, uint32_t parent_cluster, const char *name)
{
    struct fat32_dirent_loc loc;

    if (fat32_dir_lookup(vol, parent_cluster, name, &loc) != 1)
        return -1;
    return fat32_delete_dir_entry(vol, parent_cluster, &loc, (const struct fat32_file *)0);
}

int fat32_delete_open(struct fat32_volume *vol, const struct fat32_file *f)
{
    struct fat32_dirent_loc loc;

    if (fat32_dir_own_loc(vol, f, &loc) != 0)
        return -1;
    return (f->node.type & VFS_DIRECTORY) ? fat32_delete_dir_entry(vol, f->dir_cluster, &loc, f)
                                          : fat32_delete_file_entry(vol, f->dir_cluster, &loc, f);
}

/* The attributes (0 = unchanged) and the times (NULL = unchanged) of the open file's own entry, in
 * one write of it: a caller never sees, and a failure never leaves, one half of the change. Only a
 * change the device took is reported done. Otherwise the entry goes back as it was, owed to the device,
 * which may hold part of the new one, and the call fails. */
int fat32_set_basic(struct fat32_volume *vol, const struct fat32_file *f, const filetime_t *ctime_p,
                    const filetime_t *mtime_p, const filetime_t *atime_p, uint32_t attributes)
{
    struct fat32_dir_entry *de;
    struct fat32_dir_entry was;
    uint8_t buf[512];
    uint32_t sector;
    uint16_t date, time;
    int tz_bias = (int)timezone_total_bias();
    int rc;

    de = fat32_dir_own_entry(vol, f, buf, &sector);
    if (!de)
        return -1;
    was = *de;

    if (attributes != 0)
        de->attr = (uint8_t)((de->attr & (FAT32_ATTR_DIRECTORY | FAT32_ATTR_VOLUME_ID)) |
                             (attributes & (FAT32_ATTR_READ_ONLY | FAT32_ATTR_HIDDEN |
                                            FAT32_ATTR_SYSTEM | FAT32_ATTR_ARCHIVE)));
    if (ctime_p) {
        filetime_to_dos_datetime(filetime_from_unix_seconds(ctime_p->seconds), tz_bias, &date, &time);
        de->create_date = date;
        de->create_time = time;
    }
    if (mtime_p) {
        filetime_to_dos_datetime(filetime_from_unix_seconds(mtime_p->seconds), tz_bias, &date, &time);
        de->modify_date = date;
        de->modify_time = time;
    }
    if (atime_p) {
        filetime_to_dos_datetime(filetime_from_unix_seconds(atime_p->seconds), tz_bias, &date, &time);
        de->access_date = date;
    }
    rc = fat32_dir_change_entry(vol, f->dir_cluster, sector, (uint32_t)((uint8_t *)de - buf), &was, buf) ==
         FAT32_ENTRY_LANDED ? 0 : -1;
    /* Attributes and times only: the names and their windows stand. */
    if (attributes != 0 && vol->dir_cached_cluster == f->dir_cluster)
        fat32_dir_listing_drop(vol);
    return rc;
}

int fat32_set_attr(struct fat32_volume *vol, const struct fat32_file *f, uint8_t new_attr)
{
    /* No attribute bit is "normal": 0x80 keeps set_basic from reading it as "unchanged". */
    return fat32_set_basic(vol, f, (const filetime_t *)0, (const filetime_t *)0, (const filetime_t *)0,
                           new_attr ? new_attr : 0x80u);
}

int fat32_set_times(struct fat32_volume *vol, const struct fat32_file *f, const filetime_t *ctime_p,
                    const filetime_t *mtime_p, const filetime_t *atime_p)
{
    return fat32_set_basic(vol, f, ctime_p, mtime_p, atime_p, 0);
}
