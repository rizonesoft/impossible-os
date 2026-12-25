/* ============================================================================
 * test_fat32.c -- FAT32 directory-entry tests against an in-memory volume
 *
 * Every case formats its own RAM disk with ONE-SECTOR clusters, the geometry
 * the BlackBox partition really has. At 16 entries per cluster an LFN run
 * routinely crosses a cluster boundary, which no larger-cluster fixture hits.
 * Nothing here touches a mounted volume.
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/le_bytes.h"
#include "kernel/types.h"
#include "kernel/mm/pmm.h"
#include "kernel/timer.h"
#include "libc/string.h"
#include "kernel/nt/nt_types.h"
#include "kernel/nt/nt_file.h"
#include "kernel/nt/nt_unicode.h"   /* nt_utf8_to_wname: native names in tests */
#include "kernel/nt/nls_cp.h"
#include "kernel/env.h"
#include "../fs/fat32/fat32_internal.h"
#include "kernel/test/klog_suppress.h"   /* TEST_KLOG_EXPECT */
#include "kernel/nt/ssdt.h"
#include "kernel/nt/pledge.h"
#include "kernel/wer.h"
#include "kernel/klog.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/ob/ob.h"
#include "kernel/ob/handle_table.h"
#include "kernel/sched/task.h"
#include "kernel/sched/irql.h"
#include "kernel/sched/spinlock.h"
#include "registry.h"                 /* hive copies on a volume whose reads fail */
#include "registry_hive_files.h"
#include "kernel/kchecksum.h"         /* kcrc32: a version-1 hive header */

#define FX_SECTORS      4096u
#define FX_RESERVED     32u
#define FX_FAT_SECTORS  32u
#define FX_ROOT_CLUSTER 2u
#define FX_ENTRY_SIZE   32u
#define FX_DIR_ENTRIES  (512u / FX_ENTRY_SIZE)
#define FX_NO_FAULT     (~(uint64_t)0)
#define FX_NO_CRASH     (~(uint32_t)0)
/* 128 FAT entries per sector, so this cluster's entry is not in the root's. */
#define FX_FAR_CLUSTER  300u

struct fx_volume {
    struct fat32_volume *vol;
    uint8_t             *disk;
    struct blkdev        dev;
    uint64_t             vol_pages;
    uint64_t             disk_pages;
    uint32_t             sectors;           /* the disk's size */
    uint64_t             fail_read_lba;     /* FX_NO_FAULT when disarmed */
    uint32_t             fail_read_skip;    /* reads of that LBA to let through first */
    int                  fail_read_once;    /* the failing read disarms the fault */
    uint64_t             fail_write_lba;    /* FX_NO_FAULT when disarmed */
    uint32_t             fail_write_more;   /* and as many sectors after it */
    uint64_t             landed_fail_lba;   /* written, then reported failed; FX_NO_FAULT when disarmed */
    uint64_t             torn_fail_lba;     /* its first torn_bytes written, then reported failed */
    uint32_t             torn_bytes;
    uint64_t             fault_lba;         /* its writes [fault_from, fault_to) fail; FX_NO_FAULT when disarmed */
    uint32_t             fault_from, fault_to;
    uint32_t             fault_landed;      /* bit n: write n lands although it fails */
    uint32_t             fault_tear;        /* a failing write lands its first bytes, this many */
    uint32_t             fault_seen;        /* writes of that LBA so far */
    uint64_t             wrong_lba;         /* one read of it gives 0 in its byte wrong_at, without an error; */
    uint32_t             wrong_at;          /* 0 = none */
    uint8_t              wrong_as;          /* the value given in place of 0 */
    uint32_t             wrong_more;        /* and in how many bytes after it */
    const uint8_t       *wrong_from;        /* or these 512 bytes in place of the sector's, when set */
    uint32_t             wrong_skip;        /* reads of it to let through right first */
    int                  wrong_waits;       /* and not before its next write */
    int                  fault_reads;       /* from its first failed write on, its reads fail too; */
#define FX_READ_ONCE 2                      /* or only until the next write of that LBA */
    uint32_t             writes;            /* device writes that landed */
    uint64_t             paired_lba;        /* the read before, when the same one again confirms it: */
    uint32_t             paired_count;      /* the driver reads the FAT and folders until two agree. */
    int                  paired_skip;       /* A pair is one read to every count and skip below, */
    uint32_t             confirms;          /* and its second half is counted here */
    uint32_t             reads;             /* device reads served */
    uint32_t             data_reads;        /* of them, reads of the data area */
    uint64_t             watch_lo, watch_hi; /* sectors [lo, hi) whose reads are counted, */
    uint32_t             watch_sectors;     /* failed ones too */
    uint32_t             watch_writes;      /* sectors written in [lo, hi), failed ones too */
    uint32_t             watch_calls;       /* read calls reaching [lo, hi) */
    uint32_t             crash_after;       /* FX_NO_CRASH when disarmed */
    uint32_t             crash_tear;        /* bytes of the write the crash cut that still land */
    int                  crash_tail;        /* they are its last bytes, not its first */
    uint32_t             syncs;             /* device-cache syncs asked for */
    int                  fail_sync;         /* a sync reports failure */
#define FX_SYNC_ONCE 2                      /* or only the next one */
    uint32_t             fail_sync_skip;    /* syncs to let through first */
    uint8_t             *synced;            /* gets the disk as each good sync leaves it, when set */
    uint8_t             *early;             /* gets the last synced disk and, of all written since, */
    uint32_t             early_at;          /* only device write number early_at */
    uint32_t             synced_fat1[2];    /* FAT[1] of each copy as the last good sync left it */
    int                  clean_during_sync; /* an unmount marks the volume clean while a sync runs */
    int                  look_unmarked;     /* and that lookup's in-use marker meets a read error */
    uint32_t             look_skip;         /* after this many syncs, */
    struct vfs_node *look_during_sync;  /* the next one looks ROOTDIR up in this root first */
    int                  lock_watch;        /* count device I/O done outside the volume lock */
    uint32_t             io_irqs_off;       /* device I/O with interrupts off */
    uint32_t             io_unlocked;       /* device I/O without the volume lock held */
    int                  tick_wait;         /* the next device I/O waits for two timer ticks */
    int                  ticked;            /* they arrived while it waited, lock held */
};

static void fx_watch_io(struct fx_volume *fx)
{
    if (!fx->lock_watch)
        return;
    if (!irqs_enabled())
        fx->io_irqs_off++;
    if (!fat32_lock_held(fx->vol))
        fx->io_unlocked++;
    if (fx->tick_wait) {
        /* Bounded: a timer held off by the lock ends the wait, not the test. */
        uint64_t start = system_get_ticks(), spins;

        fx->tick_wait = 0;
        for (spins = 0; spins < 200000000ull && system_get_ticks() < start + 2u; spins++)
            __builtin_ia32_pause();
        fx->ticked = (system_get_ticks() >= start + 2u) && fat32_lock_held(fx->vol);
    }
}

static int fx_read(uint64_t lba, uint32_t count, void *buf, void *data)
{
    struct fx_volume *fx = (struct fx_volume *)data;
    const int confirms = fx->paired_count == count && fx->paired_lba == lba;
    const int let_through = confirms && fx->paired_skip;

    fx_watch_io(fx);
    fx->paired_count = 0;
    fx->paired_skip = 0;
    if (lba + count > fx->sectors)
        return -1;
    if (!confirms && lba < fx->watch_hi && lba + count > fx->watch_lo) {
        fx->watch_sectors += count;
        fx->watch_calls++;
    }
    if (!let_through && fx->fail_read_lba >= lba && fx->fail_read_lba < lba + count) {
        if (fx->fail_read_skip == 0) {
            if (fx->fail_read_once)
                fx->fail_read_lba = FX_NO_FAULT;
            return -1;
        }
        fx->fail_read_skip--;
        fx->paired_skip = 1;
    }
    memcpy(buf, fx->disk + lba * 512u, (size_t)count * 512u);
    if (fx->wrong_lba != 0 && !fx->wrong_waits && fx->wrong_lba >= lba && fx->wrong_lba < lba + count) {
        if (fx->wrong_skip != 0) {
            fx->wrong_skip--;
        } else {
            uint8_t *at = (uint8_t *)buf + (fx->wrong_lba - lba) * 512u;

            if (fx->wrong_from)
                memcpy(at, fx->wrong_from, 512u);
            else
                memset(at + fx->wrong_at, fx->wrong_as, 1u + fx->wrong_more);
            fx->wrong_lba = 0;
        }
    }
    if (confirms) {
        fx->confirms++;
        return 0;
    }
    fx->paired_lba = lba;
    fx->paired_count = count;
    fx->reads++;
    if (lba >= FX_RESERVED + 2u * FX_FAT_SECTORS)
        fx->data_reads++;
    return 0;
}

static int fx_write(uint64_t lba, uint32_t count, const void *buf, void *data)
{
    struct fx_volume *fx = (struct fx_volume *)data;

    fx_watch_io(fx);
    fx->paired_count = 0;
    if (lba < fx->watch_hi && lba + count > fx->watch_lo)
        fx->watch_writes += count;

    if (lba + count > fx->sectors)
        return -1;
    if (fx->wrong_lba >= lba && fx->wrong_lba < lba + count)
        fx->wrong_waits = 0;
    if (fx->fail_write_lba != FX_NO_FAULT && fx->fail_write_lba < lba + count &&
        lba <= fx->fail_write_lba + fx->fail_write_more)
        return -1;
    if (fx->torn_fail_lba >= lba && fx->torn_fail_lba < lba + count) {
        memcpy(fx->disk + fx->torn_fail_lba * 512u,
               (const uint8_t *)buf + (fx->torn_fail_lba - lba) * 512u, fx->torn_bytes);
        return -1;
    }
    if (fx->landed_fail_lba >= lba && fx->landed_fail_lba < lba + count) {
        memcpy(fx->disk + lba * 512u, buf, (size_t)count * 512u);
        return -1;
    }
    if (fx->fault_lba >= lba && fx->fault_lba < lba + count) {
        uint32_t n = fx->fault_seen++;

        if (fx->fault_reads == FX_READ_ONCE && fx->fail_read_lba == fx->fault_lba) {
            fx->fail_read_lba = FX_NO_FAULT;
            fx->fault_reads = 0;
        }
        if (n >= fx->fault_from && n < fx->fault_to) {
            if (fx->fault_reads)
                fx->fail_read_lba = fx->fault_lba;
            memcpy(fx->disk + fx->fault_lba * 512u, (const uint8_t *)buf + (fx->fault_lba - lba) * 512u,
                   fx->fault_tear);
            if (n < 32u && (fx->fault_landed & (1u << n)))
                memcpy(fx->disk + lba * 512u, buf, (size_t)count * 512u);
            return -1;
        }
    }
    /* A crash loses this write and every later one, with no error to react to. */
    if (fx->crash_after != FX_NO_CRASH && fx->writes >= fx->crash_after) {
        uint32_t at = fx->crash_tail ? count * 512u - fx->crash_tear : 0u;

        memcpy(fx->disk + lba * 512u + at, (const uint8_t *)buf + at, fx->crash_tear);
        fx->crash_tear = 0;
        return 0;
    }
    if (fx->early && fx->synced && fx->writes == fx->early_at) {
        memcpy(fx->early, fx->synced, (size_t)fx->sectors * 512u);
        memcpy(fx->early + lba * 512u, buf, (size_t)count * 512u);
    }
    fx->writes++;
    memcpy(fx->disk + lba * 512u, buf, (size_t)count * 512u);
    return 0;
}

static int fx_flush(void *data)
{
    struct fx_volume *fx = (struct fx_volume *)data;

    fx->syncs++;
    if (fx->clean_during_sync) {
        fx->clean_during_sync = 0;
        fat32_mark_clean(fx->vol);
    }
    if (fx->fail_sync && fx->fail_sync_skip != 0) {
        fx->fail_sync_skip--;
    } else if (fx->fail_sync) {
        if (fx->fail_sync == FX_SYNC_ONCE)
            fx->fail_sync = 0;
        return -1;
    }
    if (fx->synced)
        memcpy(fx->synced, fx->disk, (size_t)fx->sectors * 512u);
    if (fx->look_during_sync && fx->look_skip != 0) {
        fx->look_skip--;
    } else if (fx->look_during_sync) {
        struct vfs_node *root = fx->look_during_sync;

        fx->look_during_sync = (struct vfs_node *)0;
        if (fx->look_unmarked) {        /* the marker's first read fails, once */
            fx->look_unmarked = 0;
            fx->fail_read_lba = FX_RESERVED;
            fx->fail_read_once = 1;
        }
        (void)fat32_dir_ops.finddir(root, "ROOTDIR");
        return 0;                       /* what it changed is newer than this sync */
    }
    memcpy(&fx->synced_fat1[0], fx->disk + FX_RESERVED * 512u + 4u, 4u);
    memcpy(&fx->synced_fat1[1], fx->disk + (FX_RESERVED + FX_FAT_SECTORS) * 512u + 4u, 4u);
    return 0;
}

/* A volume of `sectors` sectors in clusters of `spc` sectors (the FAT's
 * FX_FAT_SECTORS hold the entries of every cluster it has). */
static int fx_open_sized(struct fx_volume *fx, uint32_t sectors, uint32_t spc)
{
    uint32_t *fat;

    memset(fx, 0, sizeof(*fx));
    fx->sectors = sectors;
    fx->vol_pages = (sizeof(struct fat32_volume) + 4095u) / 4096u;
    fx->disk_pages = ((uint64_t)sectors * 512u + 4095u) / 4096u;
    fx->vol = (struct fat32_volume *)pmm_alloc_run(fx->vol_pages);
    fx->disk = (uint8_t *)pmm_alloc_run(fx->disk_pages);
    if (fx->vol)
        memset(fx->vol, 0, sizeof(*fx->vol));   /* fx_close reads it even when the disk was refused */
    if (!fx->vol || !fx->disk)
        return -1;
    memset(fx->disk, 0, (size_t)sectors * 512u);

    fx->fail_read_lba = FX_NO_FAULT;
    fx->fail_write_lba = FX_NO_FAULT;
    fx->torn_fail_lba = FX_NO_FAULT;
    fx->landed_fail_lba = FX_NO_FAULT;
    fx->fault_lba = FX_NO_FAULT;
    fx->crash_after = FX_NO_CRASH;
    fx->dev.sector_size = 512u;
    fx->dev.sector_count = sectors;
    fx->dev.read = fx_read;
    fx->dev.write = fx_write;
    fx->dev.flush = fx_flush;
    fx->dev.driver_data = fx;
    fx->dev.active = 1;

    fx->vol->dev = &fx->dev;
    fx->vol->bpb.bytes_per_sector = 512u;
    fx->vol->bpb.sectors_per_cluster = spc;
    fx->vol->bpb.reserved_sectors = FX_RESERVED;
    fx->vol->bpb.fs_info_sector = 1u;
    fx->vol->bpb.num_fats = 2u;
    fx->vol->bpb.total_sectors = sectors;
    fx->vol->bpb.fat_size_sectors = FX_FAT_SECTORS;
    fx->vol->bpb.root_cluster = FX_ROOT_CLUSTER;
    fx->vol->bpb.first_fat_sector = FX_RESERVED;
    fx->vol->bpb.first_data_sector = FX_RESERVED + 2u * FX_FAT_SECTORS;
    fx->vol->fsinfo_free_count = FSINFO_UNKNOWN;
    fx->vol->in_use_marked = 1;   /* a volume in use, as the device says: FAT[1] bit 27 clear */

    fat = (uint32_t *)(fx->disk + FX_RESERVED * 512u);
    fat[0] = 0x0FFFFFF8u;
    fat[1] = 0x07FFFFFFu;
    fat[FX_ROOT_CLUSTER] = 0x0FFFFFFFu;
    memcpy(fat + FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR, fat, 3u * sizeof(uint32_t));
    fx->disk[0] = 0xEB;     /* the one boot-sector byte fsck's BPB check reads */
    ((uint32_t *)(fx->disk + 512u))[0] = FSINFO_LEAD_SIG;
    ((uint32_t *)(fx->disk + 512u))[121] = FSINFO_STRUCT_SIG;
    ((uint32_t *)(fx->disk + 512u))[127] = FSINFO_TRAIL_SIG;
    return 0;
}

/* The disk as a clean unmount leaves it: FAT[1] bit 27 set in both copies. */
static void fx_disk_clean(struct fx_volume *fx)
{
    uint32_t *fat = (uint32_t *)(fx->disk + FX_RESERVED * 512u);

    fat[1] |= 0x08000000u;
    fat[FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR + 1u] |= 0x08000000u;
}

static int fx_open(struct fx_volume *fx)
{
    return fx_open_sized(fx, FX_SECTORS, 1u);
}

static void fx_close(struct fx_volume *fx)
{
    if (fx->vol) {
        fat32_dir_index_release(fx->vol);
        pmm_free_run(fx->vol, fx->vol_pages);
    }
    if (fx->disk)
        pmm_free_run(fx->disk, fx->disk_pages);
    fx->vol = (struct fat32_volume *)0;
    fx->disk = (uint8_t *)0;
}

/* The disk bytes of entry `idx` of `cluster`, after flushing the cache. */
static const struct fat32_dir_entry *fx_entry(struct fx_volume *fx,
                                              uint32_t cluster, uint32_t idx)
{
    scache_flush(fx->vol);
    return (const struct fat32_dir_entry *)
        (fx->disk + (uint64_t)cluster_to_sector(fx->vol, cluster) * 512u +
         (uint64_t)idx * FX_ENTRY_SIZE);
}

/* Independent oracle, deliberately sharing no lookup code with the driver:
 * walks the directory chain and returns how many entries carry `name` as a
 * complete LFN run whose checksum binds to the SFN that follows it. */
static uint32_t fx_count_bound_long_name(struct fx_volume *fx, uint32_t dir,
                                         const char *name)
{
    uint16_t want[FAT32_LFN_MAX_UNITS], got[FAT32_LFN_MAX_ENTRIES * FAT32_LFN_CHARS + 1u];
    int want_len = fat32_name_to_units(name, want);
    uint32_t cluster = dir;
    uint32_t hits = 0;
    uint32_t steps = 0;
    int expect = 0;
    uint8_t chk = 0;

    if (want_len < 0)
        return 0;
    memset(got, 0, sizeof(got));
    while (cluster >= 2u && cluster < FAT32_EOC && steps++ < FX_SECTORS) {
        uint32_t i;

        for (i = 0; i < FX_DIR_ENTRIES; i++) {
            const struct fat32_dir_entry *de = fx_entry(fx, cluster, i);

            if (de->name[0] == 0x00)
                return hits;
            if (de->name[0] == 0xE5) {
                expect = 0;
            } else if (de->attr == FAT32_ATTR_LFN) {
                const struct fat32_lfn_entry *lfn =
                    (const struct fat32_lfn_entry *)de;
                int seq = lfn->seq & LFN_SEQ_MASK;

                if (lfn->seq & LFN_LAST_ENTRY) {
                    memset(got, 0, sizeof(got));
                    expect = seq <= FAT32_LFN_MAX_ENTRIES ? seq : -1;
                    chk = lfn->checksum;
                }
                if (expect == seq && seq > 0 && lfn->checksum == chk) {
                    uint16_t *at = &got[(seq - 1) * FAT32_LFN_CHARS];

                    memcpy(at, lfn->name1, sizeof(lfn->name1));
                    memcpy(at + 5, lfn->name2, sizeof(lfn->name2));
                    memcpy(at + 11, lfn->name3, sizeof(lfn->name3));
                    expect = seq - 1;
                } else {
                    expect = -1;
                }
            } else {
                if (expect == 0 && got[0] != 0u && fat32_lfn_checksum(de->name) == chk &&
                    memcmp(got, want, (uint32_t)want_len * 2u) == 0 && got[want_len] == 0u)
                    hits++;
                memset(got, 0, sizeof(got));
                expect = 0;
            }
        }
        cluster = fat32_get_fat_entry(fx->vol, cluster);
    }
    return hits;
}

/* A short-name-only entry takes exactly one slot, so these pad a directory
 * to a chosen fill level. */
static void fx_pad_short(struct fx_volume *fx, uint32_t dir, uint32_t count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        char name[9] = "PAD00";

        name[3] = (char)('0' + (i / 10u));
        name[4] = (char)('0' + (i % 10u));
        TEST_ASSERT_EQ(fat32_create_file_vol(fx->vol, dir, name), 0,
                       "pad entry created");
    }
}

/* The field defect: BlackBox `X:\Tools` first slot overwritten by another
 * directory's new file. Two slots remain in the parent's cluster and the new
 * run needs three, so its last entries belong in a freshly linked cluster, not
 * in whichever cluster happens to follow on disk. */
static void test_fat32_lfn_run_crossing_cluster(void)
{
    struct fx_volume fx;
    uint32_t victim;
    const struct fat32_dir_entry *dot;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "VICTIM"), 0,
                   "neighbour directory created");
    victim = FX_ROOT_CLUSTER + 1u;
    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 3u);

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER,
                                         "boot-reserved.json"), 0,
                   "file whose run crosses the cluster boundary created");

    dot = fx_entry(&fx, victim, 0u);
    TEST_ASSERT_EQ(dot->name[0], (uint8_t)'.',
                   "the neighbouring directory keeps its dot entry");
    TEST_ASSERT_EQ(dot->attr, FAT32_ATTR_DIRECTORY,
                   "the neighbouring dot entry is still a directory");
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER,
                                            "boot-reserved.json"), 1u,
                   "the crossing run reads back whole and bound to its SFN");
    fx_close(&fx);
}

/* A name longer than one cluster's worth of slots needs the directory extended
 * by more than one cluster. */
static void test_fat32_lfn_run_longer_than_cluster(void)
{
    struct fx_volume fx;
    char name[201];
    uint32_t i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    for (i = 0; i < 200u; i++)
        name[i] = (char)('a' + (i % 26u));
    name[200] = '\0';

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, name), 0,
                   "a 16-slot name fits by extending the directory");
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, name), 1u,
                   "the 17-entry run reads back whole across the extension");
    fx_close(&fx);
}

/* The numeric tail follows the base. A tail at fixed offset 6 after a short
 * base leaves spaces inside the name part, which FAT forbids. */
static void test_fat32_short_tail_follows_base(void)
{
    struct fx_volume fx;
    uint8_t sfn[11];

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_generate_sfn(fx.vol, FX_ROOT_CLUSTER, "abc.txt", NULL, sfn), 0,
                   "short name generated");
    TEST_ASSERT(memcmp(sfn, "ABC~1   TXT", 11) == 0,
                "a short base takes its tail directly after the base");

    TEST_ASSERT_EQ(fat32_generate_sfn(fx.vol, FX_ROOT_CLUSTER,
                                      "boot-reserved.json", NULL, sfn), 0,
                   "long base generated");
    TEST_ASSERT(memcmp(sfn, "BOOT-R~1JSO", 11) == 0,
                "a long base is cut to six characters for the tail");
    fx_close(&fx);
}

static void fx_root_dir(struct fx_volume *fx, struct fat32_file *dir);
static void fx_cold(struct fx_volume *fx);
static void fx_build_long_dir(struct fx_volume *fx, uint32_t dir, uint32_t clusters);
static void fx_write_boot_sector(struct fx_volume *fx);
static struct vfs_node *fx_populated(struct fx_volume *fx, struct fat32_file *root, const char *name,
                                     uint8_t attr);
static void fx_fsinfo_sector(struct fx_volume *fx, uint32_t count);
static void fx_file_from_entry(struct fx_volume *fx, const char *name, struct fat32_file *f);

static int fx_set_attr(struct fx_volume *fx, const char *name, uint8_t attr)
{
    struct fat32_file f;

    fx_file_from_entry(fx, name, &f);
    return fat32_set_attr(fx->vol, &f, attr);
}

/* A long name whose first 98 aliases are taken gets ~99 from one walk of the
 * directory, not one walk per tail tried; a directory that cannot be read
 * gives no alias at all. */
static void test_fat32_alias_tails_from_one_walk(void)
{
    struct fx_volume fx;
    uint32_t *fat;
    uint8_t sfn[11];
    uint32_t c, e, n = 0;
    const uint32_t deleted = 10u, live = 7u;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    for (c = 0; c < deleted + live; c++) {
        uint32_t cl = FX_ROOT_CLUSTER + c;
        struct fat32_dir_entry *de = (struct fat32_dir_entry *)
            (fx.disk + (uint64_t)cluster_to_sector(fx.vol, cl) * 512u);

        for (e = 0; e < 512u / sizeof(*de); e++) {
            if (c < deleted || n >= 98u) {
                de[e].name[0] = (c < deleted) ? 0xE5 : 0x00;
                continue;
            }
            n++;
            if (n < 10u) {
                memcpy(de[e].name, "LONGNA~0TXT", 11);
                de[e].name[7] = (uint8_t)('0' + n);
            } else {
                memcpy(de[e].name, "LONGN~00TXT", 11);
                de[e].name[6] = (uint8_t)('0' + n / 10u);
                de[e].name[7] = (uint8_t)('0' + n % 10u);
            }
            de[e].attr = FAT32_ATTR_ARCHIVE;
        }
        fat[cl] = (c + 1u < deleted + live) ? cl + 1u : 0x0FFFFFFFu;
    }

    fx.data_reads = 0;
    TEST_ASSERT_EQ(fat32_generate_sfn(fx.vol, FX_ROOT_CLUSTER, "longnamefile.txt", NULL, sfn), 0,
                   "the 99th alias is free");
    TEST_ASSERT(memcmp(sfn, "LONGN~99TXT", 11) == 0, "and it is the one generated");
    TEST_ASSERT(fx.data_reads <= deleted + live, "from one walk of the directory");

    fx.fail_read_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER + 3u);
    TEST_ASSERT(fat32_generate_sfn(fx.vol, FX_ROOT_CLUSTER, "longnamefile.txt", NULL, sfn) != 0,
                "an unreadable directory gives no alias");
    fx.fail_read_lba = FX_NO_FAULT;
    fx_close(&fx);
}

/* A base with a '~' of its own still sees its taken tails: two long names that
 * reduce to the same base get different aliases, and each keeps its bytes. */
static void test_fat32_alias_with_literal_tilde(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc la, lb;
    struct fat32_file root;
    struct vfs_node *a, *b;
    uint8_t buf[4];

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "a~bcdeone.txt"), 0, "first created");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "a~bcdetwo.txt"), 0, "second created");
    scache_flush(fx.vol);
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "a~bcdeone.txt", &la), 1, "first found");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "a~bcdetwo.txt", &lb), 1, "second found");
    TEST_ASSERT(memcmp(la.de.name, lb.de.name, 11) != 0, "the two get different aliases");

    fx_root_dir(&fx, &root);
    a = fat32_dir_ops.finddir(&root.node, "a~bcdeone.txt");
    b = fat32_dir_ops.finddir(&root.node, "a~bcdetwo.txt");
    TEST_ASSERT(a != NULL && b != NULL && a != b, "each opens as its own node");
    if (a && b && a != b) {
        TEST_ASSERT_EQ(fat32_file_ops.write(a, 0, 4, (const uint8_t *)"one!"), 4, "first written");
        TEST_ASSERT_EQ(fat32_file_ops.write(b, 0, 4, (const uint8_t *)"two!"), 4, "second written");
        TEST_ASSERT_EQ(fat32_file_ops.read(a, 0, 4, buf), 4, "first read back");
        TEST_ASSERT(memcmp(buf, "one!", 4) == 0, "and it keeps its own bytes");
    }
    fx_close(&fx);
}

/* Entries after the first 0x00 are free whatever they hold. A new run must stay
 * in front of them, where readers look, and must not bring them back to life. */
static void test_fat32_stale_bytes_after_terminator(void)
{
    struct fx_volume fx;
    struct fat32_dir_entry *root;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    root = (struct fat32_dir_entry *)
        (fx.disk + (uint64_t)cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u);
    root[0].name[0] = 0xE5;
    memcpy(root[2].name, "STALE   TXT", 11);
    root[2].attr = FAT32_ATTR_ARCHIVE;
    memcpy(root[3].name, "GHOST   TXT", 11);
    root[3].attr = FAT32_ATTR_ARCHIVE;

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER,
                                         "boot-trend.json"), 0,
                   "file created over the terminator");
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER,
                                            "boot-trend.json"), 1u,
                   "the file is in front of the terminator readers stop at");
    TEST_ASSERT_EQ(fx_entry(&fx, FX_ROOT_CLUSTER, 3u)->name[0], (uint8_t)0x00,
                   "a terminator follows the run, so stale bytes stay dead");
    fx_close(&fx);
}

/* The FAT link is flushed later from the write-back cache in slot order. A
 * recycled cluster's old bytes must already be gone from the disk by then. */
static void test_fat32_extension_zeroed_on_disk_before_link(void)
{
    struct fx_volume fx;
    uint8_t *raw;
    uint32_t sector, offset, cluster, i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES);
    fx.vol->fsinfo_valid = 1;
    fx.vol->fsinfo_next_free = FX_FAR_CLUSTER;
    raw = fx.disk + (uint64_t)cluster_to_sector(fx.vol, FX_FAR_CLUSTER) * 512u;
    memset(raw, 0xAA, 512u);

    TEST_ASSERT_EQ(fat32_find_free_dir_slots(fx.vol, FX_ROOT_CLUSTER, 1u, &sector,
                                             &offset, &cluster), 0,
                   "directory extended");
    TEST_ASSERT_EQ(cluster, FX_FAR_CLUSTER, "the recycled cluster was taken");
    for (i = 0; i < 512u && raw[i] == 0; i++)
        ;
    TEST_ASSERT_EQ(i, 512u, "its old bytes are gone from the disk, unflushed");
    fx_close(&fx);
}

/* FAT1 takes the link, then reading FAT2 fails. The chain may now reference the
 * new cluster, so returning it to the free pool would set up a cross-link. */
static void test_fat32_failed_link_retains_cluster(void)
{
    struct fx_volume fx;
    uint32_t sector, offset, cluster;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES);
    fx.vol->fsinfo_valid = 1;
    fx.vol->fsinfo_next_free = FX_FAR_CLUSTER;
    scache_invalidate(fx.vol);
    TEST_ASSERT_EQ(fx.vol->needs_repair, 0, "the volume starts clean");
    fx.fail_read_lba = FX_RESERVED + FX_FAT_SECTORS;

    TEST_ASSERT(fat32_find_free_dir_slots(fx.vol, FX_ROOT_CLUSTER, 1u, &sector,
                                          &offset, &cluster) != 0,
                "the extension reports the failed link");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, FX_FAR_CLUSTER) != FAT32_FREE,
                "the cluster the chain may reference stays allocated");
    TEST_ASSERT_EQ(fx.vol->needs_repair, 1, "a cluster kept by a failed link marks the volume for repair");
    fx_close(&fx);
}

/* A corrupt chain that loops back must fail without touching anything: the
 * second visit to a cluster would otherwise scrub it from offset 0. `second` is
 * 0 for a self-loop, or the other member of a two-cluster cycle. */
static void fx_cycle_case(uint32_t second)
{
    struct fx_volume fx;
    struct fat32_dir_entry *root;
    uint32_t *fat;
    uint32_t sector, offset, cluster;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    root = (struct fat32_dir_entry *)
        (fx.disk + (uint64_t)cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u);
    memcpy(root[0].name, "LIVE    TXT", 11);
    root[0].attr = FAT32_ATTR_ARCHIVE;
    if (second) {
        fat[FX_ROOT_CLUSTER] = second;
        fat[second] = FX_ROOT_CLUSTER;
    } else {
        fat[FX_ROOT_CLUSTER] = FX_ROOT_CLUSTER;
    }

    TEST_ASSERT(fat32_find_free_dir_slots(fx.vol, FX_ROOT_CLUSTER, 2u, &sector,
                                          &offset, &cluster) != 0,
                "a cyclic chain is refused");
    TEST_ASSERT(memcmp(root[0].name, "LIVE    TXT", 11) == 0,
                "the live entry survives on disk");
    scache_flush(fx.vol);
    TEST_ASSERT(memcmp(root[0].name, "LIVE    TXT", 11) == 0,
                "and survives a flush of the cache");
    fx_close(&fx);
}

static void test_fat32_cycle_self_loop(void)      { fx_cycle_case(0u); }
static void test_fat32_cycle_two_clusters(void)   { fx_cycle_case(3u); }

/* A directory whose chain loops back and holds no end-of-directory entry ends
 * every walk over it: the listing, the size update and a path lookup each fail
 * instead of following the loop forever. */
static void fx_dir_walk_cycle_case(uint32_t second)
{
    struct fx_volume fx;
    struct fat32_dir_entry *root;
    struct fat32_stat_info info;
    struct fat32_file missing;
    uint32_t *fat;
    uint32_t i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    root = (struct fat32_dir_entry *)
        (fx.disk + (uint64_t)cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u);
    for (i = 0; i < 512u / sizeof(*root); i++)
        root[i].name[0] = 0xE5;           /* deleted: no end marker anywhere */
    if (second) {
        uint32_t *sec = (uint32_t *)(fx.disk + (uint64_t)cluster_to_sector(fx.vol, second) * 512u);
        memcpy(sec, root, 512u);
        fat[FX_ROOT_CLUSTER] = second;
        fat[second] = FX_ROOT_CLUSTER;
    } else {
        fat[FX_ROOT_CLUSTER] = FX_ROOT_CLUSTER;
    }

    /* Each walk ends within a few visits of the loop (Brent), not after a
     * pass over every cluster of the volume. */
    fx.reads = 0;
    TEST_ASSERT(fat32_read_dir(fx.vol, FX_ROOT_CLUSTER) != 0, "the listing of a cyclic directory fails");
    TEST_ASSERT(fx.reads <= 16u, "after a few reads");
    TEST_ASSERT_EQ(fx.vol->dir_cached_cluster, (uint32_t)FAT32_DIR_CACHE_NONE, "and caches nothing");
    fx.reads = 0;
    memset(&missing, 0, sizeof(missing));
    missing.dir_cluster = FX_ROOT_CLUSTER;
    missing.first_cluster = 99u;
    TEST_ASSERT(fat32_update_dir_size(fx.vol, &missing, 1u) != 0, "a size update in it fails");
    TEST_ASSERT(fx.reads <= 16u, "after a few reads");
    fx.reads = 0;
    TEST_ASSERT(fat32_stat(fx.vol, "MISSING.TXT", &info) != 0, "a lookup in it fails");
    TEST_ASSERT(fx.reads <= 16u, "after a few reads");
    fx.reads = 0;
    TEST_ASSERT(fat32_truncate_file(fx.vol, &missing, 0u) != 0,
                "and so does a truncate of a file not in it");
    TEST_ASSERT(fx.reads <= 16u, "after a few reads");
    fx_close(&fx);
}

/* A directory longer than the listing cache: the listing stops reading once
 * the cache is full instead of reading and dropping every later cluster. */
static void test_fat32_full_listing_stops_reading(void)
{
    struct fx_volume fx;
    uint32_t *fat;
    uint32_t c, e, n = 0;
    const uint32_t clusters = 20u;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    for (c = 0; c < clusters; c++) {
        uint32_t cl = FX_ROOT_CLUSTER + c;
        struct fat32_dir_entry *de = (struct fat32_dir_entry *)
            (fx.disk + (uint64_t)cluster_to_sector(fx.vol, cl) * 512u);

        for (e = 0; e < 512u / sizeof(*de); e++, n++) {
            memcpy(de[e].name, "F000    TXT", 11);
            de[e].name[1] = (uint8_t)('0' + n / 100u);
            de[e].name[2] = (uint8_t)('0' + (n / 10u) % 10u);
            de[e].name[3] = (uint8_t)('0' + n % 10u);
            de[e].attr = FAT32_ATTR_ARCHIVE;
        }
        fat[cl] = (c + 1u < clusters) ? cl + 1u : 0x0FFFFFFFu;
    }

    fx.reads = 0;
    fx.data_reads = 0;
    TEST_ASSERT_EQ(fat32_read_dir(fx.vol, FX_ROOT_CLUSTER), 0, "a long directory lists");
    TEST_ASSERT_EQ(fx.vol->dir_file_count, (uint32_t)FAT32_MAX_DIR_ENTRIES, "and fills the cache");
    TEST_ASSERT_EQ(fx.data_reads, FAT32_MAX_DIR_ENTRIES / 16u, "reading only the clusters the cache holds");
    TEST_ASSERT(fx.reads <= 12u, "and few FAT sectors");
    fx_close(&fx);
}

/* A listed directory with no live entry is still a listing: a second lookup of
 * a missing name in a long run of deleted entries reads nothing again. */
static void test_fat32_empty_listing_is_cached(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    uint32_t *fat;
    uint32_t c, e;
    const uint32_t clusters = 20u;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    for (c = 0; c < clusters; c++) {
        uint32_t cl = FX_ROOT_CLUSTER + c;
        struct fat32_dir_entry *de = (struct fat32_dir_entry *)
            (fx.disk + (uint64_t)cluster_to_sector(fx.vol, cl) * 512u);

        for (e = 0; e < 512u / sizeof(*de); e++)
            de[e].name[0] = 0xE5;
        fat[cl] = (c + 1u < clusters) ? cl + 1u : 0x0FFFFFFFu;
    }
    fx_root_dir(&fx, &root);

    TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "MISSING.TXT") == NULL, "a missing name is not found");
    TEST_ASSERT_EQ(fx.vol->dir_cached_cluster, FX_ROOT_CLUSTER, "the listing names the directory listed");
    fx.data_reads = 0;
    TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "MISSING.TXT") == NULL, "nor the second time");
    TEST_ASSERT_EQ(fx.data_reads, 0u, "which reads no directory cluster");
    fx_close(&fx);
}

/* An append updates the size at the entry's recorded place, not by a walk of
 * its directory from the first cluster on every write. */
static void test_fat32_append_updates_size_in_place(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct fat32_dir_entry *de;
    struct vfs_node *log;
    uint32_t *fat;
    uint32_t c, e, k;
    const uint32_t deleted = 16u;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    for (c = 0; c <= deleted; c++) {
        uint32_t cl = FX_ROOT_CLUSTER + c;

        de = (struct fat32_dir_entry *)(fx.disk + (uint64_t)cluster_to_sector(fx.vol, cl) * 512u);
        for (e = 0; c < deleted && e < 512u / sizeof(*de); e++)
            de[e].name[0] = 0xE5;
        fat[cl] = (c < deleted) ? cl + 1u : 0x0FFFFFFFu;
    }
    memcpy(de[0].name, "LOG     TXT", 11);           /* the last cluster: the file, then the end */
    de[0].attr = FAT32_ATTR_ARCHIVE;
    de[0].first_cluster_lo = (uint16_t)FX_FAR_CLUSTER;
    fat[FX_FAR_CLUSTER] = 0x0FFFFFFFu;
    fx_root_dir(&fx, &root);

    log = fat32_dir_ops.finddir(&root.node, "LOG.TXT");
    TEST_ASSERT(log != NULL, "the log is found");
    if (!log) { fx_close(&fx); return; }
    fx.data_reads = 0;
    for (k = 0; k < 3u; k++)
        TEST_ASSERT_EQ(fat32_file_ops.write(log, k * 4u, 4, (const uint8_t *)"line"), 4, "an append lands");
    TEST_ASSERT(fx.data_reads <= 9u, "each append reads its entry's cluster, not the directory");
    TEST_ASSERT_EQ(de[0].file_size, 12u, "and the entry holds the final size");
    fx_close(&fx);
}

/* With clusters of several sectors, a size update moves the one sector that
 * holds the entry, and a read of it that fails fails the update without a walk
 * of the directory and without forgetting where the entry is. */
static void test_fat32_size_update_moves_one_sector(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct fat32_dir_entry *de;
    struct vfs_node *log;
    uint32_t *fat;
    uint32_t e, k, dir_sector;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.vol->bpb.sectors_per_cluster = 8u;

    fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    dir_sector = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    de = (struct fat32_dir_entry *)(fx.disk + (uint64_t)dir_sector * 512u);
    for (e = 0; e < 5u * 16u + 3u; e++)
        de[e].name[0] = 0xE5;
    memcpy(de[e].name, "LOG     TXT", 11);           /* sector 5 of the cluster, entry 3 */
    de[e].attr = FAT32_ATTR_ARCHIVE;
    de[e].first_cluster_lo = (uint16_t)(FX_ROOT_CLUSTER + 1u);
    fat[FX_ROOT_CLUSTER] = 0x0FFFFFFFu;
    fat[FX_ROOT_CLUSTER + 1u] = 0x0FFFFFFFu;
    fx_root_dir(&fx, &root);

    log = fat32_dir_ops.finddir(&root.node, "LOG.TXT");
    TEST_ASSERT(log != NULL, "the log is found");
    if (!log) { fx_close(&fx); return; }
    fx.watch_lo = dir_sector;
    fx.watch_hi = dir_sector + 8u;
    fx.watch_sectors = 0;
    fx.watch_writes = 0;
    fx.fail_write_lba = dir_sector + 6u;                  /* a directory sector the entry is not in */
    for (k = 0; k < 3u; k++)
        TEST_ASSERT_EQ(fat32_file_ops.write(log, k * 4u, 4, (const uint8_t *)"line"), 4, "an append lands");
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx.watch_sectors, 3u, "each size update reads the entry's sector alone");
    TEST_ASSERT_EQ(fx.watch_writes, 3u, "and writes it alone");
    TEST_ASSERT_EQ(de[e].file_size, 12u, "and the entry holds the final size");

    fx.watch_lo = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER + 1u);
    fx.watch_hi = fx.watch_lo + 8u;
    fx.watch_sectors = 0;
    fx.watch_writes = 0;
    TEST_ASSERT_EQ(fat32_file_ops.write(log, 12u, 4, (const uint8_t *)"line"), 4, "a small append lands");
    TEST_ASSERT_EQ(fx.watch_sectors, 1u, "reading one data sector, not the cluster");
    TEST_ASSERT_EQ(fx.watch_writes, 1u, "and writing one");

    /* Bytes 100..2099 span data sectors 0..4: only the two boundary sectors are
     * read, an interior one that cannot be read is never asked for, and the
     * bytes before the write survive. The gap from the old end (16) to 100 is
     * zeroed first: one more read and write of sector 0. */
    {
        static uint8_t big[2000];
        uint8_t head[4];

        memset(big, 'z', sizeof(big));
        fx.watch_sectors = 0;
        fx.watch_writes = 0;
        fx.fail_read_lba = fx.watch_lo + 2u;
        TEST_ASSERT_EQ(fat32_file_ops.write(log, 100u, sizeof(big), big), (int)sizeof(big),
                       "an unaligned write over five sectors lands");
        fx.fail_read_lba = FX_NO_FAULT;
        TEST_ASSERT_EQ(fx.watch_sectors, 3u, "reading the gap's sector and the two boundary sectors");
        TEST_ASSERT_EQ(fx.watch_writes, 6u, "and writing the gap and the five it touches");
        TEST_ASSERT_EQ(fat32_file_ops.read(log, 0, 4, head), 4, "the head reads back");
        TEST_ASSERT(memcmp(head, "line", 4) == 0, "with the bytes before the write kept");
        TEST_ASSERT_EQ(fat32_file_ops.read(log, 96, 4, head), 4, "the gap reads back");
        TEST_ASSERT(head[0] == 0 && head[3] == 0, "as zeros");

        /* A read fetches the sectors it needs, and a bad sector outside it
         * does not fail it. */
        fx.watch_sectors = 0;
        fx.fail_read_lba = fx.watch_lo + 5u;
        TEST_ASSERT_EQ(fat32_file_ops.read(log, 600u, 4, head), 4, "a small read lands");
        fx.fail_read_lba = FX_NO_FAULT;
        TEST_ASSERT_EQ(fx.watch_sectors, 1u, "reading one sector, not the cluster");
        TEST_ASSERT(memcmp(head, "zzzz", 4) == 0, "and the bytes are the ones written");

        /* Two partial boundary sectors with nothing between: one read. */
        fx.watch_sectors = 0;
        fx.watch_calls = 0;
        TEST_ASSERT_EQ(fat32_file_ops.write(log, 1u, 512u, big), 512, "a write across two sectors lands");
        TEST_ASSERT_EQ(fx.watch_calls, 1u, "with its two partial sectors in one read");
        TEST_ASSERT_EQ(fx.watch_sectors, 2u, "of both");
    }

    fx.watch_lo = dir_sector;
    fx.watch_hi = dir_sector + 8u;
    fx.fail_read_lba = dir_sector + 5u;
    fx.watch_sectors = 0;
    for (k = 0; k < 2u; k++)
        TEST_ASSERT_EQ(fat32_file_ops.write(log, 2100u + k * 4u, 4, (const uint8_t *)"line"), -1,
                       "an append whose size cannot be recorded fails");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx.watch_sectors, 2u, "a failed read of the entry is not followed by a walk");
    TEST_ASSERT_EQ(((struct fat32_file *)log->fs_data)->dirent_cluster, FX_ROOT_CLUSTER,
                   "and the entry's place is kept");
    TEST_ASSERT_EQ(de[e].file_size, 2100u, "the entry keeps the size it had");

    /* After a truncation to nothing, the first write fills its fresh cluster
     * once, then links it and records the size in one write of the entry's
     * sector. */
    TEST_ASSERT_EQ(fat32_file_ops.truncate(log, 0), 0, "the log is truncated");
    fx.watch_sectors = 0;
    fx.watch_writes = 0;
    {
        uint32_t data_writes = 0;
        uint64_t lo = fx.watch_lo, hi = fx.watch_hi;

        TEST_ASSERT_EQ(fat32_file_ops.write(log, 0, 4, (const uint8_t *)"next"), 4, "the first write after it lands");
        TEST_ASSERT_EQ(fx.watch_sectors, 1u, "reading the entry's sector once");
        TEST_ASSERT_EQ(fx.watch_writes, 1u, "and writing it once for the link and the size");
        TEST_ASSERT_EQ(de[e].file_size, 4u, "the entry holds the new size");
        TEST_ASSERT(de[e].first_cluster_lo != 0, "and names a first cluster");
        TEST_ASSERT_EQ(fat[de[e].first_cluster_lo] & 0x0FFFFFFFu, 0x0FFFFFFFu,
                       "which the FAT on disk already holds as allocated");

        /* Two clusters' worth into an empty file: each fresh cluster is written
         * once, never zeroed first. */
        TEST_ASSERT_EQ(fat32_file_ops.truncate(log, 0), 0, "the log is truncated again");
        fx.watch_lo = hi;
        fx.watch_hi = FX_SECTORS;
        fx.watch_writes = 0;
        {
            static uint8_t two[8192];

            memset(two, 'q', sizeof(two));
            TEST_ASSERT_EQ(fat32_file_ops.write(log, 0, sizeof(two), two), (int)sizeof(two),
                           "a two-cluster write lands");
        }
        data_writes = fx.watch_writes;
        TEST_ASSERT_EQ(data_writes, 16u, "writing each fresh cluster's 8 sectors once");
        {
            uint32_t slots = 0;
            int i;

            for (i = 0; i < SCACHE_SLOTS; i++)
                if (fx.vol->cache[i].valid && fx.vol->cache[i].sector >= hi)
                    slots++;
            TEST_ASSERT_EQ(slots, 0u, "with no zeroed sector taking a cache slot first");
        }
        TEST_ASSERT_EQ(de[e].file_size, 8192u, "and the entry holds the size");
        {
            uint32_t c1 = de[e].first_cluster_lo;
            uint32_t c2 = fat[c1] & 0x0FFFFFFFu;

            TEST_ASSERT(c2 >= 2u && c2 < 0x0FFFFFF8u, "the FAT on disk links the second cluster");
            if (c2 >= 2u && c2 < FX_SECTORS)
                TEST_ASSERT_EQ(fat[c2] & 0x0FFFFFFFu, 0x0FFFFFFFu, "and ends the chain there");
        }

        /* An append that starts a cluster fills it once too. */
        TEST_ASSERT_EQ(fat32_file_ops.truncate(log, 0), 0, "the log is truncated for appends");
        {
            static uint8_t one[4096];
            uint32_t slots = 0;
            int i;

            memset(one, 'r', sizeof(one));
            TEST_ASSERT_EQ(fat32_file_ops.write(log, 0, sizeof(one), one), (int)sizeof(one), "a first cluster lands");
            fx.watch_writes = 0;
            TEST_ASSERT_EQ(fat32_file_ops.write(log, 4096u, sizeof(one), one), (int)sizeof(one),
                           "an append at the cluster boundary lands");
            TEST_ASSERT_EQ(fx.watch_writes, 8u, "writing its fresh cluster's 8 sectors once");
            for (i = 0; i < SCACHE_SLOTS; i++)
                if (fx.vol->cache[i].valid && fx.vol->cache[i].sector >= hi)
                    slots++;
            TEST_ASSERT_EQ(slots, 0u, "with no zeroed sector taking a cache slot");
        }

        /* A first write whose entry cannot even be read leaves no cluster
         * behind, however often it is retried. */
        TEST_ASSERT_EQ(fat32_file_ops.truncate(log, 0), 0, "the log is truncated for the failure case");
        {
            uint32_t before = 0, after = 0, c, last = fat32_last_cluster(fx.vol);

            for (c = 2; c <= last; c++)
                before += fat32_get_fat_entry(fx.vol, c) == 0u;
            fx.fail_read_lba = lo + 5u;
            for (c = 0; c < 3u; c++)
                TEST_ASSERT_EQ(fat32_file_ops.write(log, 0, 4, (const uint8_t *)"lost"), -1,
                               "a first write whose entry cannot be read fails");
            fx.fail_read_lba = FX_NO_FAULT;
            for (c = 2; c <= last; c++)
                after += fat32_get_fat_entry(fx.vol, c) == 0u;
            TEST_ASSERT_EQ(after, before, "and every cluster it took is free again");
        }
        fx.watch_lo = lo;
        fx.watch_hi = hi;
    }

    /* A zero-length read reads nothing and fails nothing. */
    {
        uint8_t z[1];

        fx.watch_lo = 0;
        fx.watch_hi = FX_SECTORS;
        fx.watch_sectors = 0;
        TEST_ASSERT_EQ(fat32_file_ops.read(log, 0, 0, z), 0, "an aligned zero-length read returns 0");
        TEST_ASSERT_EQ(fat32_file_ops.read(log, 1, 0, z), 0, "an unaligned one too");
        TEST_ASSERT_EQ(fx.watch_sectors, 0u, "with no device read");
    }
    fx_close(&fx);
}

/* Without a usable FSInfo sector the allocator still starts from its own
 * next-free hint, instead of rescanning the FAT from cluster 2 every time. */
static void test_fat32_alloc_uses_hint_without_fsinfo(void)
{
    struct fx_volume fx;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.vol->fsinfo_valid = 0;
    fx.vol->fsinfo_next_free = 10u;
    TEST_ASSERT_EQ(fat32_alloc_cluster(fx.vol), 10u, "the allocation starts at the hint");
    TEST_ASSERT_EQ(fat32_alloc_cluster(fx.vol), 11u, "and the next one after it");
    fx_close(&fx);
}

/* A read near 4 GiB is cut at the end of the file: offset + size wraps in
 * 32 bits, and the cut must not wrap with it. */
static void test_fat32_read_cut_near_4gib(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct fat32_dir_entry *de;
    struct vfs_node *big;
    uint32_t *fat;
    static uint8_t out[512];
    uint32_t k, dir_sector, c;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.vol->bpb.sectors_per_cluster = 128u;     /* 64 KiB: 65,535 steps to the end */

    fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    dir_sector = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    de = (struct fat32_dir_entry *)(fx.disk + (uint64_t)dir_sector * 512u);
    c = FX_ROOT_CLUSTER + 1u;
    memcpy(de[0].name, "BIG     BIN", 11);
    de[0].attr = FAT32_ATTR_ARCHIVE;
    de[0].first_cluster_lo = (uint16_t)c;
    de[0].file_size = 0xFFFFFE01u;
    fat[FX_ROOT_CLUSTER] = 0x0FFFFFFFu;
    fat[c] = c;                                   /* every step lands on the same cluster */
    fx_root_dir(&fx, &root);

    big = fat32_dir_ops.finddir(&root.node, "BIG.BIN");
    TEST_ASSERT(big != NULL, "the big file is found");
    if (!big) { fx_close(&fx); return; }
    for (k = 0; k < sizeof(out); k++)
        out[k] = 0xAA;
    TEST_ASSERT_EQ(fat32_file_ops.read(big, 0xFFFFFE00u, sizeof(out), out), 1,
                   "a read one byte from the end returns that byte");
    for (k = 1; k < sizeof(out); k++)
        if (out[k] != 0xAA)
            break;
    TEST_ASSERT_EQ(k, (uint32_t)sizeof(out), "and nothing past the end of the file");
    fx_close(&fx);
}

/* An overwrite inside a file changes no directory entry, so it keeps the
 * listing; a write that grows the file changes its size and drops it. */
static void test_fat32_overwrite_keeps_listing(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *a;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "a.txt"), 0, "file created");
    scache_flush(fx.vol);
    fx_root_dir(&fx, &root);
    a = fat32_dir_ops.finddir(&root.node, "a.txt");
    TEST_ASSERT(a != NULL, "a.txt found");
    if (!a) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_file_ops.write(a, 0, 4, (const uint8_t *)"abcd"), 4, "the file is written");

    TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "MISSING.TXT") == NULL, "a missing name is listed once");
    TEST_ASSERT_EQ(fat32_file_ops.write(a, 1, 2, (const uint8_t *)"XY"), 2, "an overwrite inside it");
    TEST_ASSERT_EQ(fx.vol->dir_cache_valid, 1, "keeps the listing");
    fx.vol->dir_cached_cluster = FX_ROOT_CLUSTER + 7u;     /* another directory's listing */
    TEST_ASSERT_EQ(fat32_file_ops.write(a, 4, 2, (const uint8_t *)"ef"), 2, "a write past its end");
    TEST_ASSERT_EQ(fx.vol->dir_cache_valid, 1, "keeps another directory's listing");
    fx.vol->dir_cached_cluster = FX_ROOT_CLUSTER;
    TEST_ASSERT_EQ(fat32_file_ops.write(a, 6, 2, (const uint8_t *)"gh"), 2, "a write past its end");
    TEST_ASSERT_EQ(fx.vol->dir_cache_valid, 0, "drops its own directory's");
    fx_close(&fx);
}

static void test_fat32_dir_walk_self_loop(void)    { fx_dir_walk_cycle_case(0u); }
static void test_fat32_dir_walk_two_clusters(void) { fx_dir_walk_cycle_case(3u); }

/* A chain pointing out of the data area must be refused the same way. */
static void test_fat32_chain_out_of_range(void)
{
    struct fx_volume fx;
    struct fat32_dir_entry *root;
    uint32_t sector, offset, cluster;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    root = (struct fat32_dir_entry *)
        (fx.disk + (uint64_t)cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u);
    memcpy(root[0].name, "LIVE    TXT", 11);
    root[0].attr = FAT32_ATTR_ARCHIVE;
    ((uint32_t *)(fx.disk + FX_RESERVED * 512u))[FX_ROOT_CLUSTER] = FX_SECTORS;

    TEST_ASSERT(fat32_find_free_dir_slots(fx.vol, FX_ROOT_CLUSTER, 2u, &sector,
                                          &offset, &cluster) != 0,
                "a chain leaving the data area is refused");
    TEST_ASSERT(memcmp(root[0].name, "LIVE    TXT", 11) == 0,
                "the live entry survives");
    fx_close(&fx);
}

/* The bound is the tightest of three limits, including on geometry a forged BPB
 * can make arbitrarily large. */
static void test_fat32_last_cluster_bound(void)
{
    struct fx_volume fx;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_last_cluster(fx.vol), FX_SECTORS - fx.vol->bpb.first_data_sector + 1u,
                   "a healthy volume is bounded by its data area");

    fx.vol->bpb.fat_size_sectors = 1u;
    TEST_ASSERT_EQ(fat32_last_cluster(fx.vol), 127u,
                   "a short FAT bounds it to the entries the table has");

    fx.vol->bpb.fat_size_sectors = 0x00800000u;
    fx.vol->bpb.total_sectors = 0x20000000u;
    fx.vol->bpb.first_data_sector = 0x00010000u;
    TEST_ASSERT_EQ(fat32_last_cluster(fx.vol), FAT32_MAX_DATA_CLUSTER,
                   "values from the reserved range up are never clusters");
    fx_close(&fx);
}

/* A BAD link is refused whatever the geometry, and the last legal cluster is
 * still accepted. */
static void test_fat32_bad_link_and_last_cluster(void)
{
    struct fx_volume fx;
    uint32_t *fat;
    uint32_t sector, offset, cluster, last;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    last = fat32_last_cluster(fx.vol);
    fat[FX_ROOT_CLUSTER] = last;
    fat[last] = 0x0FFFFFFFu;
    TEST_ASSERT_EQ(fat32_find_free_dir_slots(fx.vol, FX_ROOT_CLUSTER, 1u, &sector,
                                             &offset, &cluster), 0,
                   "a chain ending on the last legal cluster is accepted");
    scache_flush(fx.vol);
    scache_invalidate(fx.vol);
    fat[FX_ROOT_CLUSTER] = FAT32_BAD;
    TEST_ASSERT(fat32_find_free_dir_slots(fx.vol, FX_ROOT_CLUSTER, 1u, &sector,
                                          &offset, &cluster) != 0,
                "a BAD link is refused");
    fx_close(&fx);
}

static void test_fat32_bpb_refuses_short_fat(void)
{
    struct fx_volume fx;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    fx.vol->sector_buf[0] = 0xEB;
    fat32_validate_set_quiet(1);
    TEST_ASSERT_EQ(fat32_validate_bpb(fx.vol), 0, "the fixture geometry is valid");
    fx.vol->bpb.fat_size_sectors = 1u;
    TEST_ASSERT(fat32_validate_bpb(fx.vol) != 0,
                "a FAT too short for the data area is refused at mount");
    fat32_validate_set_quiet(0);
    fx_close(&fx);
}

/* `second` as a rename that was cut off leaves it: all of `first` but the name. */
static void fx_same_file(struct fat32_dirent_loc *second, const struct fat32_dirent_loc *first)
{
    uint8_t name[11];

    memcpy(name, second->de.name, sizeof(name));
    second->de = first->de;
    memcpy(second->de.name, name, sizeof(name));
}

static uint32_t fx_first_cluster(const struct fat32_dirent_loc *loc)
{
    return ((uint32_t)loc->de.first_cluster_hi << 16) | loc->de.first_cluster_lo;
}

static uint32_t fx_cluster_of(struct fat32_volume *vol, uint32_t dir, const char *name)
{
    struct fat32_dirent_loc loc;

    return (fat32_dir_lookup(vol, dir, name, &loc) == 1) ? fx_first_cluster(&loc) : 0u;
}

static uint32_t fx_free_clusters(struct fx_volume *fx)
{
    uint32_t max = (fx->vol->bpb.total_sectors - fx->vol->bpb.first_data_sector)
                   / fx->vol->bpb.sectors_per_cluster + 2u;
    uint32_t n = 0;

    for (uint32_t c = 2; c < max; c++)
        if (fat32_get_fat_entry(fx->vol, c) == FAT32_FREE)
            n++;
    return n;
}

/* The field proof: both names reduce to BOOT-T~1JSO, so create gave the second
 * ~2. Every operation must reach the file it was named for. */
static void test_fat32_colliding_names_reach_their_own_file(void)
{
    struct fx_volume fx;
    uint32_t timeline, trend;
    filetime_t when;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-timeline.json"), 0,
                   "first colliding file created");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json"), 0,
                   "second colliding file created");
    timeline = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "boot-timeline.json");
    trend = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json");
    TEST_ASSERT(timeline >= 2u && trend >= 2u && timeline != trend,
                "each name resolves, and to its own file");

    TEST_ASSERT_EQ(fx_set_attr(&fx, "boot-trend.json", FAT32_ATTR_HIDDEN), 0, "set_attr by long name");
    {
        struct fat32_dirent_loc loc;
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "boot-timeline.json", &loc), 1,
                       "first file still found");
        TEST_ASSERT_EQ(loc.de.attr, FAT32_ATTR_ARCHIVE, "set_attr left the other file alone");
    }
    memset(&when, 0, sizeof(when));
    when.seconds = 1000000u;
    { struct fat32_file timed;
    fx_file_from_entry(&fx, "boot-trend.json", &timed);
    TEST_ASSERT_EQ(fat32_set_times(fx.vol, &timed,
                                   (filetime_t *)0, &when, (filetime_t *)0), 0,
                   "set_times by long name"); }

    TEST_ASSERT_EQ(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json"), 0,
                   "delete by long name");
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, "boot-timeline.json"), 1u,
                   "delete left the colliding file in place");
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, "boot-trend.json"), 0u,
                   "delete removed the named file");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, trend), FAT32_FREE, "its cluster is free");
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, timeline) != FAT32_FREE,
                "the other file's cluster is not");
    fx_close(&fx);
}

/* A guessed alias must never match. Only the alias actually on disk does, and a
 * real long name outranks an alias. */
static void test_fat32_lookup_alias_rules(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc loc;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-timeline.json"), 0,
                   "file created");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json", &loc), 0,
                   "a name that merely mangles to the same alias is absent");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "BOOT-T~1.JSO", &loc), 1,
                   "the on-disk alias resolves");

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "a-very-long-name.txt"), 0,
                   "second file created");
    {
        uint32_t expect = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "a-very-long-name.txt");
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "A-VERY-LONG-NAME.TXT", &loc), 1,
                       "long names match without regard to case");
        TEST_ASSERT_EQ(fx_first_cluster(&loc), expect, "and find the same file");
    }
    fx_close(&fx);
}

/* A run whose checksum does not bind to the following short entry names nothing,
 * so a crafted directory cannot alias a long name onto an unrelated file. */
static void test_fat32_lookup_ignores_unbound_run(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc loc;
    struct fat32_lfn_entry *lfn;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "report.json"), 0,
                   "file created");
    scache_flush(fx.vol);
    lfn = (struct fat32_lfn_entry *)
        (fx.disk + (uint64_t)cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u);
    TEST_ASSERT_EQ(lfn->attr, FAT32_ATTR_LFN, "the first entry is the run");
    lfn->checksum ^= 0x5Au;
    scache_invalidate(fx.vol);

    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "report.json", &loc), 0,
                   "an unbound run does not name the file");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "REPORT~1.JSO", &loc), 1,
                   "the file stays reachable by its short name");
    fx_close(&fx);
}

/* The long-name run state machine on its own: a run names the short entry
 * only when it starts at a LAST slot, counts down one at a time to slot 1
 * under one checksum, and that checksum is the short name's. */
static void fx_lfn(struct fat32_lfn_entry *e, uint8_t seq, uint8_t chk, char c)
{
    uint32_t i;
    memset(e, 0, sizeof(*e));
    e->seq = seq;
    e->attr = FAT32_ATTR_LFN;
    e->checksum = chk;
    for (i = 0; i < 5; i++) e->name1[i] = (uint16_t)c;
    for (i = 0; i < 6; i++) e->name2[i] = (uint16_t)c;
    for (i = 0; i < 2; i++) e->name3[i] = (uint16_t)c;
}

/* FSInfo is a hint: a free count above the volume's cluster count is forged
 * and becomes "unknown" so the driver rescans; a plausible one is kept. */
static void fx_put32(uint8_t *b, uint32_t v)
{
    b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24);
}

static void test_fat32_fsinfo_free_count_bounded(void)
{
    static uint8_t fsi[512];
    struct fat32_bpb bpb;
    uint32_t free_count, next_free;

    memset(fsi, 0, sizeof(fsi));
    memset(&bpb, 0, sizeof(bpb));
    bpb.total_sectors = 1000 + 64;
    bpb.first_data_sector = 64;
    bpb.sectors_per_cluster = 1;              /* 1000 data clusters */
    fx_put32(fsi + 0, FSINFO_LEAD_SIG);
    fx_put32(fsi + 484, FSINFO_STRUCT_SIG);
    fx_put32(fsi + 508, FSINFO_TRAIL_SIG);
    fx_put32(fsi + 492, 5);

    fx_put32(fsi + 488, 1000);
    TEST_ASSERT_EQ(fat32_parse_fsinfo(fsi, &bpb, &free_count, &next_free), 1, "FSInfo accepted");
    TEST_ASSERT_EQ(free_count, 1000, "a count equal to the cluster count is kept");
    TEST_ASSERT_EQ(next_free, 5, "an in-range hint is kept");

    fx_put32(fsi + 488, 1001);
    fat32_parse_fsinfo(fsi, &bpb, &free_count, &next_free);
    TEST_ASSERT_EQ(free_count, FSINFO_UNKNOWN, "a count above the cluster count is unknown");

    fx_put32(fsi + 488, FSINFO_UNKNOWN);
    fat32_parse_fsinfo(fsi, &bpb, &free_count, &next_free);
    TEST_ASSERT_EQ(free_count, FSINFO_UNKNOWN, "unknown stays unknown");
}

static void test_fat32_lfn_run_sequence_rules(void)
{
    static const uint8_t sfn[11] = { 'R','E','P','O','R','T','~','1','J','S','O' };
    uint8_t chk = fat32_lfn_checksum(sfn);
    fat32_lfn_run_t run;
    char name[FAT32_MAX_NAME];
    struct fat32_lfn_entry e;

    fat32_lfn_run_reset(&run);
    fx_lfn(&e, LFN_LAST_ENTRY | 2, chk, 'b'); fat32_lfn_run_feed(&run, &e);
    fx_lfn(&e, 1, chk, 'a');                  fat32_lfn_run_feed(&run, &e);
    TEST_ASSERT_EQ(fat32_lfn_slots_bind(&run.slots, sfn), 1, "a complete descending run binds");
    TEST_ASSERT_EQ(fat32_lfn_run_name(&run, name), 1, "and is a name");
    TEST_ASSERT(strcmp(name, "aaaaaaaaaaaaabbbbbbbbbbbbb") == 0, "slot 1's characters, then slot 2's");
    TEST_ASSERT_EQ(fat32_lfn_slots_bind(&run.slots, sfn), 0, "a run binds once");

    fat32_lfn_run_reset(&run);
    fx_lfn(&e, LFN_LAST_ENTRY | 2, chk, 'b'); fat32_lfn_run_feed(&run, &e);
    TEST_ASSERT_EQ(fat32_lfn_slots_bind(&run.slots, sfn), 0, "a run missing slot 1 does not bind");

    fat32_lfn_run_reset(&run);
    fx_lfn(&e, LFN_LAST_ENTRY | 3, chk, 'c'); fat32_lfn_run_feed(&run, &e);
    fx_lfn(&e, 1, chk, 'a');                  fat32_lfn_run_feed(&run, &e);
    TEST_ASSERT_EQ(fat32_lfn_slots_bind(&run.slots, sfn), 0, "a skipped slot breaks the run");

    fat32_lfn_run_reset(&run);
    fx_lfn(&e, LFN_LAST_ENTRY | 2, chk, 'b'); fat32_lfn_run_feed(&run, &e);
    fx_lfn(&e, 2, chk, 'b');                  fat32_lfn_run_feed(&run, &e);
    fx_lfn(&e, 1, chk, 'a');                  fat32_lfn_run_feed(&run, &e);
    TEST_ASSERT_EQ(fat32_lfn_slots_bind(&run.slots, sfn), 0, "a repeated slot breaks the run");

    fat32_lfn_run_reset(&run);
    fx_lfn(&e, LFN_LAST_ENTRY | 2, chk, 'b');          fat32_lfn_run_feed(&run, &e);
    fx_lfn(&e, 1, (uint8_t)(chk ^ 1u), 'a');           fat32_lfn_run_feed(&run, &e);
    TEST_ASSERT_EQ(fat32_lfn_slots_bind(&run.slots, sfn), 0, "a slot under another checksum breaks the run");

    fat32_lfn_run_reset(&run);
    fx_lfn(&e, LFN_LAST_ENTRY | 0, chk, 'a'); fat32_lfn_run_feed(&run, &e);
    TEST_ASSERT_EQ(fat32_lfn_slots_bind(&run.slots, sfn), 0, "sequence 0 never binds");

    fat32_lfn_run_reset(&run);
    fx_lfn(&e, LFN_LAST_ENTRY | (FAT32_LFN_MAX_ENTRIES + 1), chk, 'a');
    fat32_lfn_run_feed(&run, &e);
    TEST_ASSERT(run.slots.active == 0, "a sequence past the longest name is dropped");

    fat32_lfn_run_reset(&run);
    fx_lfn(&e, 1, chk, 'a');                  fat32_lfn_run_feed(&run, &e);
    TEST_ASSERT_EQ(fat32_lfn_slots_bind(&run.slots, sfn), 0, "a run that never started at a LAST slot does not bind");
}

/* The listing and stat use the same binding rule as lookup: a run whose
 * checksum does not match the short name that follows it names nothing, so
 * neither shows a long name that lookup would then refuse to open. */
static void test_fat32_listing_and_stat_ignore_unbound_run(void)
{
    struct fx_volume fx;
    struct fat32_stat_info info;
    struct fat32_lfn_entry *lfn;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "report.json"), 0,
                   "file created");
    scache_flush(fx.vol);
    fat32_read_dir(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT_EQ(fx.vol->dir_file_count, 1, "the listing holds the file");
    TEST_ASSERT_EQ(strcmp(fx.vol->dir_files[0].node.name, "report.json"), 0,
                   "a bound run gives the long name");

    lfn = (struct fat32_lfn_entry *)
        (fx.disk + (uint64_t)cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u);
    TEST_ASSERT_EQ(lfn->attr, FAT32_ATTR_LFN, "the first entry is the run");
    lfn->checksum ^= 0x5Au;
    scache_invalidate(fx.vol);
    fx.vol->dir_cached_cluster = 0xFFFFFFFFu;

    fat32_read_dir(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT_EQ(fx.vol->dir_file_count, 1, "the listing still holds the file");
    TEST_ASSERT_EQ(strcmp(fx.vol->dir_files[0].node.name, "report~1.jso"), 0,
                   "an unbound run leaves the short name in the listing");
    TEST_ASSERT(fat32_stat(fx.vol, "report.json", &info) != 0,
                "stat does not find the file by an unbound long name");
    TEST_ASSERT_EQ(fat32_stat(fx.vol, "REPORT~1.JSO", &info), 0,
                   "stat finds it by its short name");
    fx_close(&fx);
}

/* Delete and rmdir must clear a run that starts in an earlier directory cluster,
 * with no slot left behind to bind to a future short name. */
static void test_fat32_remove_run_across_clusters(void)
{
    struct fx_volume fx;
    uint32_t i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 2u);
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-reserved.json"), 0,
                   "file whose run crosses the boundary created");
    TEST_ASSERT_EQ(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-reserved.json"), 0,
                   "the crossing run is deleted");
    for (i = FX_DIR_ENTRIES - 2u; i < FX_DIR_ENTRIES; i++)
        TEST_ASSERT_EQ(fx_entry(&fx, FX_ROOT_CLUSTER, i)->name[0], (uint8_t)0xE5,
                       "the slots in the first cluster are gone");
    {
        uint32_t next = fat32_get_fat_entry(fx.vol, FX_ROOT_CLUSTER);
        TEST_ASSERT_EQ(fx_entry(&fx, next, 0u)->name[0], (uint8_t)0xE5,
                       "and so is the short entry in the second");
    }

    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "long-directory-name"), 0,
                   "long-named directory created");
    {
        struct fat32_dirent_loc loc;
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "long-directory-name", &loc), 1,
                       "directory found");
        TEST_ASSERT(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "long-directory-name") != 0,
                    "delete refuses a directory");
        TEST_ASSERT_EQ(fat32_rmdir(fx.vol, FX_ROOT_CLUSTER, "long-directory-name"), 0,
                       "rmdir removes it by long name");
        TEST_ASSERT_EQ(fx_entry(&fx, loc.run_cluster, loc.run_offset / FX_ENTRY_SIZE)->name[0],
                       (uint8_t)0xE5, "and clears its run, not only its short entry");
    }
    fx_close(&fx);
}

/* A read failure while checking a directory is not proof it is empty. */
static void test_fat32_rmdir_read_failure_keeps_directory(void)
{
    struct fx_volume fx;
    uint32_t dir;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "HOLDER"), 0,
                   "directory created");
    dir = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "HOLDER");
    scache_flush(fx.vol);
    scache_invalidate(fx.vol);
    fx.fail_read_lba = cluster_to_sector(fx.vol, dir);
    TEST_ASSERT(fat32_rmdir(fx.vol, FX_ROOT_CLUSTER, "HOLDER") != 0,
                "rmdir refuses what it cannot read");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "HOLDER"), dir, "the directory stays");
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, dir) != FAT32_FREE, "with its clusters");
    fx_close(&fx);
}

/* Attribute and time changes go to the directory holding the file. The ops layer
 * used to search the root whatever the file's parent was. */
static void test_fat32_set_attr_uses_parent_directory(void)
{
    struct fx_volume fx;
    struct fat32_file file;
    struct fat32_dirent_loc loc;
    uint32_t sub;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "SUB"), 0, "subdirectory created");
    sub = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "SUB");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, sub, "SHARED.DAT"), 0, "file in subdirectory");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "SHARED.DAT"), 0,
                   "same name in the root");

    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, sub, "SHARED.DAT", &loc), 1, "the subdirectory's file");
    memset(&file, 0, sizeof(file));
    file.volume = fx.vol;
    file.dir_cluster = sub;
    file.dirent_cluster = loc.cluster;
    file.dirent_offset = loc.byte_offset;
    memcpy(file.sfn, loc.de.name, sizeof(file.sfn));
    file.first_cluster = fx_first_cluster(&loc);
    file.node.fs_data = &file;
    fat32_strcpy(file.node.name, "SHARED.DAT", sizeof(file.node.name));

    TEST_ASSERT_EQ(fat32_file_ops.set_attr(&file.node, FAT32_ATTR_HIDDEN), 0,
                   "set_attr through the ops table");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, sub, "SHARED.DAT", &loc), 1, "subdirectory file found");
    TEST_ASSERT_EQ(loc.de.attr, FAT32_ATTR_HIDDEN, "the subdirectory's file changed");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "SHARED.DAT", &loc), 1, "root file found");
    TEST_ASSERT_EQ(loc.de.attr, FAT32_ATTR_ARCHIVE, "the root's file did not");
    fx_close(&fx);
}

/* Renaming writes a fresh run bound to a fresh short name. */
static void test_fat32_rename_rebinds_long_name(void)
{
    struct fx_volume fx;
    uint32_t data;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-timeline.json"), 0,
                   "colliding neighbour created");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp"), 0,
                   "source created");
    data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp");

    TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp",
                                    "boot-trend.json", 0u), 0, "rename to a free long name");
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, "boot-trend.json"), 1u,
                   "the new long name is bound to its short entry");
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, "boot-trend.json.tmp"), 0u,
                   "the old long name is gone");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json"), data,
                   "the renamed file keeps its data");
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, "boot-timeline.json"), 1u,
                   "the neighbour is untouched");

    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json",
                                 "boot-timeline.json", 0u) != 0,
                "rename onto an existing name needs the replace flag");
    TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json",
                                    "boot-trend.json", 0u), 0, "rename to itself is a no-op");
    TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json",
                                    "BOOT-TREND.json", 0u), 0, "a respelling succeeds");
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, "BOOT-TREND.json"), 1u,
                   "and takes the new spelling");
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, "boot-trend.json"), 0u,
                   "leaving no entry with the old one");
    fx_close(&fx);
}

/* The publish idiom a second boot exercises: write a temp, replace the real file,
 * again and again, with the old chain freed each time. */
static void test_fat32_replace_repeatedly(void)
{
    struct fx_volume fx;
    uint32_t round;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-timeline.json"), 0,
                   "colliding neighbour created");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json"), 0,
                   "destination created");
    for (round = 0; round < 8u; round++) {
        uint32_t old_data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json");
        uint32_t new_data;

        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp"), 0,
                       "temp created");
        new_data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp");
        TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp",
                                        "boot-trend.json", VFS_RENAME_REPLACE_EXISTING), 0,
                       "replace succeeds");
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json"), new_data,
                       "the destination holds the new data");
        TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, old_data), FAT32_FREE,
                       "the old chain was freed");
        TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, "boot-trend.json"), 1u,
                       "one bound destination");
        TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, "boot-trend.json.tmp"), 0u,
                       "no leftover temp");
    }
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, "boot-timeline.json"), 1u,
                   "the neighbour survived every round");
    fx_close(&fx);
}

/* A replace whose destination switch does not reach the device keeps the old
 * destination chain allocated while the switch stays queued in the cache: once a
 * later flush lands it, nothing owns that chain, so the volume needs repair and
 * no clean marker may cover it. */
static void fx_replace_switch_fails(int unknown)
{
    struct fx_volume fx;
    struct fat32_dirent_loc dst;
    struct fat32_file *slot;
    uint32_t newc, oldc;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT"), 0, "destination created");
    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES);   /* the source lands in another sector */
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "NEW.TMP"), 0, "source created");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT", &dst), 1, "destination found");
    newc = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "NEW.TMP");
    oldc = fx_first_cluster(&dst);
    TEST_ASSERT(fat32_dir_listing_find(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT") != NULL,
                "the destination is listed");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "everything before the rename is on the device");
    TEST_ASSERT_EQ(fx.vol->needs_repair, 0, "the volume starts clean");
    fx.fault_lba = cluster_to_sector(fx.vol, dst.cluster) + dst.byte_offset / 512u;
    fx.fault_from = 0u;
    fx.fault_to = ~0u;
    fx.fault_reads = unknown;
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "NEW.TMP", "OLD.TXT",
                                 VFS_RENAME_REPLACE_EXISTING) != 0,
                "the replace reports the switch it cannot confirm");
    fx.fail_read_lba = FX_NO_FAULT;
    slot = fat32_dir_listing_find(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT");
    TEST_ASSERT(slot != NULL && slot->first_cluster == (unknown ? newc : oldc),
                "an open of the destination reaches the chain its entry names");
    fx.fault_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "NEW.TMP"), unknown ? 0u : newc,
                   "the source is back only where the switch is known not to be on the device");
    TEST_ASSERT_EQ(fx.vol->needs_repair, unknown, "and a chain nothing may own marks the volume for repair");
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, oldc) != FAT32_FREE, "the old chain is kept");
    fx_close(&fx);
}

static void test_fat32_replace_unflushed_switch_needs_repair(void)
{
    fx_replace_switch_fails(0);
    fx_replace_switch_fails(1);
}

/* A rename whose old-entry removal reached the device but reported failure keeps the
 * new name: discarding it could land before the old entry's restoration, so a crash
 * (here, the old entry's sector never written again) left the file with no name. */
static void test_fat32_rename_keeps_a_name_after_unconfirmed_removal(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc src, loc;
    uint32_t src_sector;
    int found;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "SRC.LOG"), 0, "the log created");
    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES);   /* the new name lands in another sector */
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "SRC.LOG", &src), 1, "the log found");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "everything before the rename is on the device");
    src_sector = cluster_to_sector(fx.vol, src.cluster) + src.byte_offset / 512u;
    fx.fault_from = 0u;                                  /* landed, and cannot be read back */
    fx.fault_to = ~0u;
    fx.fault_landed = 1u;
    fx.fault_reads = 1;
    fx.fault_lba = src_sector;
    TEST_KLOG_EXPECT("fat32", "not confirmed removed, volume read-only until repair");
    TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "SRC.LOG", "DST.LOG", 0), 0,
                   "the rename stands: the new name is already on the device");
    fx.fault_lba = FX_NO_FAULT;
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx.vol->needs_repair, 1, "the unconfirmed removal marks the volume for repair");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "SRC.LOG", &loc), 0, "the old name is gone");
    /* Both names own the chain on the device until the old one's removal lands:
     * a truncate or delete through either would leave the next mount a pair it
     * cannot reconcile, or free the other's data. */
    TEST_ASSERT_EQ(fx.vol->read_only, 1, "the volume takes no more writes until repair");
    {
        struct fat32_file root;
        struct vfs_volume_info vi;

        fx_root_dir(&fx, &root);
        TEST_ASSERT_EQ(vfs_volume_info(&root.node, &vi, 0), 0, "the sealed volume answers");
        TEST_ASSERT(vi.fs_flags & VFS_FS_READ_ONLY, "and says it is read-only now");
    }
    TEST_ASSERT(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "LATER.LOG") != 0, "a later create is refused");
    fx.fail_write_lba = src_sector;                      /* the old entry's sector never lands again */
    fx_cold(&fx);
    fx.fail_write_lba = FX_NO_FAULT;
    found = fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "DST.LOG", &loc) == 1 ||
            fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "SRC.LOG", &loc) == 1;
    TEST_ASSERT(found, "the device still holds the file under a name");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "DST.LOG", &loc), 1, "the new one");
    fx_close(&fx);
}

/* A rename whose old entry's sector goes bad part way through, at each read
 * of it in turn: published first, the old name could not be taken away and
 * both names shared one chain, so deleting either freed the data the other
 * still named. Each try either refuses, renames, or stops the volume taking
 * writes; it never leaves two names on a volume that still takes them. */
static void test_fat32_rename_refuses_unreadable_old_entry(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc src, loc;
    uint32_t src_sector, skip;
    int rc, old_live, new_live;

    for (skip = 1u; skip <= 8u; skip++) {
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "SRC.LOG"), 0, "the log created");
        fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES);   /* the new name lands in another sector */
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "SRC.LOG", &src), 1, "the log found");
        TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "everything before the rename is on the device");
        src_sector = cluster_to_sector(fx.vol, src.cluster) + src.byte_offset / 512u;
        fx_cold(&fx);
        fx.fail_read_lba = src_sector;     /* every read of it after the first `skip` fails */
        fx.fail_read_skip = skip;
        rc = fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "SRC.LOG", "DST.LOG", 0);
        fx.fail_read_lba = FX_NO_FAULT;
        fx.fail_read_skip = 0;
        (void)scache_flush(fx.vol);
        fx_cold(&fx);
        old_live = fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "SRC.LOG", &loc) == 1;
        new_live = fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "DST.LOG", &loc) == 1;
        TEST_ASSERT(!(old_live && new_live) || fx.vol->read_only,
                    "no two names share the chain while the volume takes writes");
        TEST_ASSERT(old_live || new_live, "the file keeps a name");
        TEST_ASSERT(rc != 0 || new_live, "a rename reported done holds the new name");
        fx_close(&fx);
    }
}

/* A log record goes at the log's end even when the size check before it fails:
 * a directory read failing once made the stat miss an existing log, and the open
 * that followed found it and the record overwrote its head. */
static void test_fat32_log_record_survives_a_failed_stat(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *f;
    char path[] = "Z:\\EVENTS.LOG";
    uint8_t buf[8];
    char letter = 0, c;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    drv.name = "test-fat32-log";
    drv.ops = &fat32_dir_ops;
    drv.priv_data = (void *)0;
    for (c = 'Z'; c > 'C' && !letter; c--)
        if (vfs_mount(c, &drv, &root.node) == 0)
            letter = c;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        fx_close(&fx);
        return;
    }
    path[0] = letter;
    TEST_ASSERT_EQ(vfs_append_record(path, NULL, 0, (const uint8_t *)"OLD1", 4u), 4, "the first record");
    fx_cold(&fx);
    fx.fail_read_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    fx.fail_read_once = 1;
    TEST_ASSERT_EQ(vfs_append_record(path, NULL, 0, (const uint8_t *)"NEW", 3u), 3, "the second record");
    TEST_ASSERT(fx.fail_read_lba == FX_NO_FAULT, "a directory read failed on the way");
    fx.fail_read_lba = FX_NO_FAULT;
    fx.fail_read_once = 0;
    f = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(f != NULL, "the log opens");
    if (f) {
        TEST_ASSERT_EQ(f->size, 7u, "both records are in the log");
        TEST_ASSERT_EQ(vfs_read(f, 0, 7u, buf), 7, "and read back");
        TEST_ASSERT(memcmp(buf, "OLD1NEW", 7u) == 0, "the first record is intact, the second after it");
        vfs_close(f);
    }
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* A cleanup that lists a directory and deletes as it goes (the BlackBox
 * low-space cleanup) reads the directory once for the listing: each delete
 * keeps the listing current instead of throwing it away, and goes through the
 * open directory with no path walk from the root, whose listing would replace
 * it. Every name comes back in order and the directory ends empty. */
static void test_fat32_cleanup_keeps_the_listing(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *big, *held;
    struct vfs_dirent de;
    char name[9] = "F00.TXT", path[] = "Z:\\BIG";
    char letter = 0, c;
    uint32_t i, built, big_first, deleted = 0, in_order = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "BIG", VFS_DIRECTORY), 0, "a directory");
    drv.name = "test-fat32-cleanup";
    drv.ops = &fat32_dir_ops;
    drv.priv_data = (void *)0;
    for (c = 'Z'; c > 'C' && !letter; c--)
        if (vfs_mount(c, &drv, &root.node) == 0)
            letter = c;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        fx_close(&fx);
        return;
    }
    path[0] = letter;
    big = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(big != NULL, "the directory opens");
    if (!big) { (void)vfs_unmount(letter); fx_close(&fx); return; }
    for (i = 0; i < 40u; i++) {                        /* three clusters of entries */
        name[1] = (char)('0' + i / 10u);
        name[2] = (char)('0' + i % 10u);
        TEST_ASSERT_EQ(fat32_dir_ops.create(big, name, VFS_FILE), 0, "filled");
    }
    built = fx.vol->dir_listings_built;
    held = fat32_dir_ops.finddir(big, "F39.TXT");
    if (held)
        held->ref_count++;                             /* an open file stays */
    TEST_ASSERT_EQ(vfs_unlink_in(big, "F39.TXT"), -1, "an open file is refused");
    TEST_ASSERT_EQ(vfs_unlink_in(big, "..\\F00.TXT"), -1, "a path is refused");
    while (vfs_readdir_entry(big, 0, &de) == VFS_DIR_ENTRY) {
        name[1] = (char)('0' + deleted / 10u);
        name[2] = (char)('0' + deleted % 10u);
        in_order &= fat32_strcasecmp(de.name, name);
        if (vfs_unlink_in(big, de.name) != 0)
            break;
        deleted++;
    }
    TEST_ASSERT(in_order, "the listing gives the names in order as files go");
    TEST_ASSERT_EQ(deleted, 39u, "every closed file is deleted");
    TEST_ASSERT_EQ(fx.vol->dir_listings_built - built, 1u, "after reading the directory once");
    if (held)
        held->ref_count--;
    TEST_ASSERT_EQ(vfs_unlink_in(big, "F39.TXT"), 0, "closed, the last file goes too");
    TEST_ASSERT_EQ(vfs_readdir_entry(big, 0, &de), VFS_DIR_END, "the directory lists empty");
    big_first = ((struct fat32_file *)big->fs_data)->first_cluster;
    vfs_close(big);
    TEST_ASSERT_EQ(fat32_dir_ops.rmdir(&root.node, "BIG"), 0, "the empty directory is removed");
    TEST_ASSERT(!(fx.vol->dir_cache_valid && fx.vol->dir_cached_cluster == big_first),
                "and its freed cluster keeps no listing another directory could inherit");
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* A read-only fsck reports a stale FAT mirror and leaves it on disk; only a
 * repair run rewrites FAT2. Before 2026-11-09 fix=0 rewrote FAT2 and still
 * reported the volume clean. */
static void test_fat32_fsck_readonly_reports_fat_mirror(void)
{
    struct fx_volume fx;
    uint8_t *fat2;
    uint8_t saved;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT(fx.vol->bpb.num_fats >= 2u, "the fixture keeps a FAT mirror");
    scache_flush(fx.vol);
    scache_invalidate(fx.vol);
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "a fresh volume is clean");

    fat2 = fx.disk + ((uint64_t)fx.vol->bpb.first_fat_sector + fx.vol->bpb.fat_size_sectors) * 512u;
    saved = fat2[8];
    fat2[8] = (uint8_t)(saved ^ 0x5Au);
    TEST_ASSERT(fat32_fsck(fx.vol, 0) != 0, "a read-only fsck reports the stale mirror");
    TEST_ASSERT_EQ(fat2[8], (uint8_t)(saved ^ 0x5Au), "and does not write it");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "a repair run fixes it");
    TEST_ASSERT_EQ(fat2[8], saved, "FAT2 now matches FAT1");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "and the volume reads clean again");
    fx_close(&fx);
}

/* An unreadable FAT sector truncates every chain through it, so a repair run
 * must stop before its lost-cluster pass frees what it could not see. */
static void test_fat32_fsck_unreadable_fat_repairs_nothing(void)
{
    TEST_KLOG_EXPECT("fsck", "FAT mirror unreadable or unrepairable; refusing to walk or repair");
    struct fx_volume fx;
    uint64_t fat_off, fat_len, i;
    uint8_t *fat1, *fat2;
    uint32_t sum_before = 0, sum_after = 0;
    const uint32_t lost = 100u;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    scache_flush(fx.vol);
    scache_invalidate(fx.vol);
    fat_off = (uint64_t)fx.vol->bpb.first_fat_sector * 512u;
    fat_len = (uint64_t)fx.vol->bpb.fat_size_sectors * 512u * fx.vol->bpb.num_fats;
    TEST_ASSERT(fx.vol->bpb.fat_size_sectors >= 2u, "the FAT spans more than one sector");
    fat1 = fx.disk + fat_off;
    fat2 = fat1 + (uint64_t)fx.vol->bpb.fat_size_sectors * 512u;

    /* A lost cluster in FAT sector 0, in both copies, which a repair would report. */
    *(uint32_t *)(fat1 + lost * 4u) = FAT32_EOC;
    *(uint32_t *)(fat2 + lost * 4u) = FAT32_EOC;
    for (i = 0; i < fat_len; i++) sum_before = sum_before * 31u + fat1[i];

    fx.fail_read_lba = fx.vol->bpb.first_fat_sector + 1u;
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "fsck reports the unreadable FAT");
    fx.fail_read_lba = FX_NO_FAULT;
    scache_flush(fx.vol);
    for (i = 0; i < fat_len; i++) sum_after = sum_after * 31u + fat1[i];
    TEST_ASSERT_EQ(sum_after, sum_before, "and writes nothing to either FAT");
    TEST_ASSERT_EQ(*(uint32_t *)(fat1 + lost * 4u), FAT32_EOC, "the lost cluster is untouched");
    fx_close(&fx);
}

/* A FAT sector that passes the mirror compare and then fails during the walk
 * must not turn a live chain's tail into lost clusters. Chain: c -> 200 -> 100,
 * with entry 200 in FAT sector 1 and the tail's entry in readable sector 0, so
 * the lost-cluster scan reaches the tail before it reaches the bad sector. */
static void test_fat32_fsck_walk_read_failure_keeps_live_tail(void)
{
    TEST_KLOG_EXPECT("fsck", "FAT entry for cluster 200 unreadable");
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    uint8_t *fat1, *fat2;
    uint32_t c, f;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "live.dat"), 0, "file created");
    c = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "live.dat");
    TEST_ASSERT(c >= 2u && c < 100u, "its first cluster is in FAT sector 0, below the tail");
    TEST_ASSERT(fx.vol->bpb.fat_size_sectors >= 2u, "the FAT spans two sectors");
    scache_flush(fx.vol);
    scache_invalidate(fx.vol);

    fat1 = fx.disk + (uint64_t)fx.vol->bpb.first_fat_sector * 512u;
    for (f = 0; f < fx.vol->bpb.num_fats; f++) {
        fat2 = fat1 + (uint64_t)f * fx.vol->bpb.fat_size_sectors * 512u;
        *(uint32_t *)(fat2 + c * 4u) = 200u;
        *(uint32_t *)(fat2 + 200u * 4u) = 100u;
        *(uint32_t *)(fat2 + 100u * 4u) = 0x0FFFFFFFu;
    }
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "the hand-built chain is consistent");
    scache_invalidate(fx.vol);

    /* The compare's read of FAT sector 1 passes; every later read fails. */
    fx.fail_read_lba = fx.vol->bpb.first_fat_sector + 1u;
    fx.fail_read_skip = 1u;
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "fsck reports the incomplete walk");
    fx.fail_read_lba = FX_NO_FAULT;
    fx.fail_read_skip = 0u;
    scache_flush(fx.vol);
    TEST_ASSERT_EQ(*(uint32_t *)(fat1 + 100u * 4u), 0x0FFFFFFFu, "the live tail stays allocated");
    TEST_ASSERT_EQ(*(uint32_t *)(fat1 + 200u * 4u), 100u, "and so does its link");
    fx_close(&fx);
}

/* The BlackBox audit rotation (`audit_append_file()` in boot_audit.c): the
 * current history.jsonl replaces the previous generation history.1.jsonl, whose
 * two-slot long name begins in the directory's first cluster and ends in its
 * second. One generation must survive every rotation, with the old data freed. */
static void test_fat32_audit_rotation_replaces_generation_across_clusters(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc loc;
    uint32_t second, round;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 2u);
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "history.1.jsonl"), 0,
                   "previous generation created");
    second = fat32_get_fat_entry(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT(second >= 2u && second < FAT32_EOC, "the directory spans two clusters");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "history.1.jsonl", &loc), 1,
                   "previous generation found");
    TEST_ASSERT(loc.run_cluster == FX_ROOT_CLUSTER && loc.cluster == second && loc.run_entries == 3u,
                "its long-name run starts in the first cluster and ends in the second");

    for (round = 0; round < 4u; round++) {
        uint32_t old_data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "history.1.jsonl");
        uint32_t cur_data;

        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "history.jsonl"), 0,
                       "current history created");
        cur_data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "history.jsonl");
        TEST_ASSERT(cur_data != 0u && old_data != 0u && cur_data != old_data,
                    "both generations own distinct data");
        scache_flush(fx.vol);
        scache_invalidate(fx.vol);
        TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "history.jsonl", "history.1.jsonl",
                                        VFS_RENAME_REPLACE_EXISTING), 0,
                       "the rotation rename succeeds");
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "history.1.jsonl"), cur_data,
                       "the previous generation now holds the rotated data");
        TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, old_data), FAT32_FREE,
                       "the replaced generation's data was freed");
        TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, "history.1.jsonl"), 1u,
                       "exactly one previous generation");
        TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, "history.jsonl"), 0u,
                       "the current file is gone until the next append creates it");
    }
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "a read-only fsck finds no errors");
    fx_close(&fx);
}

/* Crash at every device write of a rename, then look at what a fresh mount of
 * that disk would see. `replace` picks the replace path. */
static void fx_rename_crash_sweep(int replace)
{
    uint32_t crash_at = 0;
    uint32_t total = FX_NO_CRASH;

    while (total == FX_NO_CRASH || crash_at <= total) {
        struct fx_volume fx, after;
        uint32_t old_data = 0, new_data;
        uint32_t seen_new, seen_tmp;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        TEST_ASSERT_EQ(fx_open(&after), 0, "second view allocated");
        if (!fx.vol || !fx.disk || !after.vol || !after.disk) {
            fx_close(&fx);
            fx_close(&after);
            return;
        }

        /* Pad so runs cross a cluster boundary, as they do on the BlackBox. */
        fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 2u);
        if (replace) {
            fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json");
            old_data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json");
        }
        fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp");
        new_data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp");
        scache_flush(fx.vol);

        fx.writes = 0;
        if (total != FX_NO_CRASH)
            fx.crash_after = crash_at - 1u;     /* the cut falls on each write in turn */
        (void)fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp",
                               "boot-trend.json",
                               replace ? VFS_RENAME_REPLACE_EXISTING : 0u);
        if (total == FX_NO_CRASH) {
            total = fx.writes;
            TEST_ASSERT(total > 0u, "the rename reached the device");
        }

        memcpy(after.disk, fx.disk, FX_SECTORS * 512u);
        seen_new = fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "boot-trend.json");
        seen_tmp = fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp");

        if (replace) {
            TEST_ASSERT(seen_new == old_data || seen_new == new_data,
                        "the destination is the old file or the new one at every crash point");
            TEST_ASSERT(seen_new != 0u &&
                        fat32_get_fat_entry(after.vol, seen_new) != FAT32_FREE,
                        "and its data was not returned to the free pool");
            TEST_ASSERT(seen_new != seen_tmp, "two names never own one chain");
        } else {
            TEST_ASSERT(seen_new == new_data || seen_tmp == new_data,
                        "the file has a name at every crash point");
            /* The dirty mount after a crash must leave one owner. */
            TEST_ASSERT_EQ(fat32_fsck(after.vol, 1), 0, "fsck repairs the volume");
            seen_new = fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "boot-trend.json");
            seen_tmp = fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp");
            TEST_ASSERT((seen_new == new_data) != (seen_tmp == new_data),
                        "after fsck exactly one name owns the file");
            TEST_ASSERT(fat32_get_fat_entry(after.vol, new_data) != FAT32_FREE,
                        "and its data is still allocated");
        }

        fx_close(&fx);
        fx_close(&after);
        crash_at++;
    }
}

/* Creating a name that exists must not add a second entry: unconditional callers
 * grew X:\\Diag by one hwdump.txt on every boot. */
static void test_fat32_create_refuses_existing_name(void)
{
    struct fx_volume fx;
    uint32_t data;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "hwdump.txt"), 0,
                   "file created");
    data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "hwdump.txt");
    TEST_ASSERT(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "hwdump.txt") != 0,
                "creating it again is refused");
    TEST_ASSERT(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "HWDUMP.TXT") != 0,
                "whatever the case");
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, "hwdump.txt"), 1u,
                   "one entry remains");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "hwdump.txt"), data,
                   "still holding its data");
    fx_close(&fx);
}

/* A rename that fails before the new entries are on the device must not leave two
 * live names: truncating the source would free the chain the other still holds. */
static void test_fat32_failed_rename_rolls_back(void)
{
    struct fx_volume fx;
    uint32_t data;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp"), 0,
                   "source created");
    data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp");
    scache_flush(fx.vol);
    fx.fail_write_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);

    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp",
                                 "report.json", 0u) != 0, "rename reports the failed write");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "report.json"), 0u,
                   "the new name is gone");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp"), data,
                   "the source still owns the file");

    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp"), 0,
                   "the source can be deleted once the device recovers");
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, "report.json"), 0u,
                   "and no name was left holding the freed chain");
    fx_close(&fx);
}

/* Rollback must remove the entry it wrote, whatever else its names resolve to. In
 * the first case the published alias is another file's long name; in the second the
 * new name is a respelling that also resolves to the source. The write of the directory's
 * sector numbered `publishes` makes the new short entry live: it lands and is reported
 * failed, so the entries to take back are there. */
static void fx_rollback_case(const char *neighbour, const char *source,
                             const char *target, uint32_t publishes)
{
    struct fx_volume fx;
    uint32_t data, i, beside = 0;
    uint32_t live = 0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    if (neighbour)
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, neighbour), 0,
                       "neighbour created");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, source), 0, "source created");
    data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, source);
    if (neighbour)
        beside = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, neighbour);
    scache_flush(fx.vol);
    fx.fault_seen = 0u;
    fx.fault_from = publishes;
    fx.fault_to = publishes + 1u;
    fx.fault_landed = 1u << publishes;
    fx.fault_reads = FX_READ_ONCE;          /* landed, and not known to have */
    fx.fault_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);

    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, source, target, 0u) != 0,
                "rename reports the failed write");
    TEST_ASSERT(fx.fault_seen > publishes + 1u, "the entry was published and taken back");
    TEST_ASSERT_EQ(fx.vol->read_only, 0, "with nothing left to repair");
    fx.fault_lba = FX_NO_FAULT;
    fx_cold(&fx);

    /* Count live short entries holding the chain, on the device. */
    {
        uint8_t sector_buf[512];

        TEST_ASSERT_EQ(fat32_read_sector(fx.vol, cluster_to_sector(fx.vol, FX_ROOT_CLUSTER),
                                         sector_buf), 0, "directory read");
        for (i = 0; i < FX_DIR_ENTRIES; i++) {
            const struct fat32_dir_entry *de =
                (const struct fat32_dir_entry *)&sector_buf[i * FX_ENTRY_SIZE];

            if (de->name[0] != 0x00 && de->name[0] != 0xE5 &&
                de->attr != FAT32_ATTR_LFN &&
                (((uint32_t)de->first_cluster_hi << 16) | de->first_cluster_lo) == data)
                live++;
        }
    }
    TEST_ASSERT_EQ(live, 1u, "exactly one entry owns the chain after the failed rename");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, source), data,
                   "and it is the source");
    if (neighbour)
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, neighbour), beside,
                       "the neighbour keeps its file");
    fx_close(&fx);
}

static void test_fat32_rollback_alias_is_a_long_name(void)
{
    fx_rollback_case("report~2.jso", "report.json.tmp", "report.json", 2u);   /* staged, long name, short */
}

static void test_fat32_rollback_respelling(void)
{
    fx_rollback_case((const char *)0, "report.txt", "REPORT.TXT", 1u);   /* staged, short */
}

/* A new directory's dot entries are dated and lead to itself and to its parent, the root
 * as 0: any other value is an error other systems' checkers rewrite. */
static void test_fat32_new_directory_dot_entries(void)
{
    struct fx_volume fx;
    const struct fat32_dir_entry *e;
    uint32_t dir[2], i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "ONE"), 0, "a directory in the root");
    dir[0] = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "ONE");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, dir[0], "TWO"), 0, "and one in that");
    dir[1] = fx_cluster_of(fx.vol, dir[0], "TWO");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    for (i = 0; i < 2u; i++) {
        e = fx_entry(&fx, dir[i], 0u);
        TEST_ASSERT(memcmp(e[0].name, ".          ", 11) == 0 && memcmp(e[1].name, "..         ", 11) == 0,
                    "dot, then dotdot");
        TEST_ASSERT_EQ(((uint32_t)e[0].first_cluster_hi << 16) | e[0].first_cluster_lo, dir[i], "dot is itself");
        TEST_ASSERT_EQ(((uint32_t)e[1].first_cluster_hi << 16) | e[1].first_cluster_lo, i ? dir[0] : 0u,
                       "dotdot is the parent, the root as 0");
        TEST_ASSERT(e[0].create_date != 0u && e[1].modify_date != 0u, "both are dated");
    }
    fx_close(&fx);
}

/* Dot entries belong to the directory's structure and are nothing to act on by
 * name: removing one frees a cluster the parent still points at. */
static void test_fat32_dot_names_are_refused(void)
{
    struct fx_volume fx;
    uint32_t sub;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "SUB"), 0, "subdirectory created");
    sub = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "SUB");

    TEST_ASSERT(fat32_rmdir(fx.vol, sub, ".") != 0, "rmdir refuses the dot entry");
    TEST_ASSERT(fat32_rmdir(fx.vol, sub, "..") != 0, "rmdir refuses the dotdot entry");
    TEST_ASSERT(fat32_rename_vol(fx.vol, sub, ".", "HERE", 0u) != 0, "rename refuses dot as source");
    TEST_ASSERT(fat32_rename_vol(fx.vol, sub, "..", "UP", 0u) != 0, "rename refuses dotdot as source");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, sub, "FILE.DAT"), 0, "file created");
    TEST_ASSERT(fat32_rename_vol(fx.vol, sub, "FILE.DAT", ".",
                                 VFS_RENAME_REPLACE_EXISTING) != 0, "rename refuses dot as target");
    TEST_ASSERT(fat32_create_file_vol(fx.vol, sub, "..") != 0, "create refuses dotdot");

    TEST_ASSERT_EQ(fx_entry(&fx, sub, 0u)->name[0], (uint8_t)'.', "the dot entry is intact");
    TEST_ASSERT_EQ(fx_entry(&fx, sub, 1u)->name[1], (uint8_t)'.', "the dotdot entry is intact");
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, sub) != FAT32_FREE, "the directory keeps its cluster");
    fx_close(&fx);
}

/* If fsck cannot drop the second name of a shared chain, it must not report the
 * volume clean: it would then mount writable with two owners of one chain. The
 * duplicate is known without reading the directory again, and its size from the first
 * name's sector; the drop's own read, of the second name's sector, is the one that fails. */
static void test_fat32_fsck_owner_scan_failure_is_not_clean(void)
{
    TEST_KLOG_EXPECT("fsck", "could not drop the second name");
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    struct fat32_dirent_loc first, second;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "first-long-name.dat"), 0,
                   "first name created");
    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES);
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "second-long-name.dat"), 0,
                   "second name created");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "first-long-name.dat", &first), 1,
                   "first found");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "second-long-name.dat", &second), 1,
                   "second found");
    fat32_free_chain(fx.vol, fx_first_cluster(&second));
    fx_same_file(&second, &first);
    TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx.vol, &second), 0, "second name shares the chain");
    scache_flush(fx.vol);
    scache_invalidate(fx.vol);

    /* The walk's own read of the directory succeeds; the drop's does not. */
    TEST_ASSERT(second.run_cluster != first.cluster, "the names are in two sectors");
    fx.fail_read_lba = cluster_to_sector(fx.vol, second.cluster);
    fx.fail_read_skip = 1u;
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "fsck does not report the volume clean");
    fx.fail_read_lba = FX_NO_FAULT;
    fx_close(&fx);
}

/* A file and a directory on one chain is corruption, not a rename. Dropping the
 * directory would hand its children to the lost-cluster pass. */
static void test_fat32_fsck_file_directory_conflict(void)
{
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    struct fat32_dirent_loc file, dir;
    uint32_t child, dir_cluster;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "FIRST.DAT"), 0, "file created");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "SECOND"), 0, "directory created");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "FIRST.DAT", &file), 1, "file found");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "SECOND", &dir), 1, "directory found");
    dir_cluster = fx_first_cluster(&dir);
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, dir_cluster, "CHILD.DAT"), 0, "child created");
    child = fx_cluster_of(fx.vol, dir_cluster, "CHILD.DAT");
    fat32_free_chain(fx.vol, fx_first_cluster(&file));
    file.de.first_cluster_hi = dir.de.first_cluster_hi;
    file.de.first_cluster_lo = dir.de.first_cluster_lo;
    TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx.vol, &file), 0, "file shares the directory's chain");

    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "fsck does not call this clean");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "SECOND"), dir_cluster,
                   "the directory keeps its name");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, dir_cluster, "CHILD.DAT"), child, "the child keeps its entry");
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, child) != FAT32_FREE, "and its clusters");
    fx_close(&fx);
}

/* A cold destination sector that cannot be read must stop the replace before the
 * source goes, or the file loses its only name. */
/* A data cluster that cannot be read is a device error, never the end of
 * the file: the read used to return 0, which callers take for EOF. */
static void test_fat32_read_failure_is_not_eof(void)
{
    struct fx_volume fx;
    static struct fat32_file f;
    static uint8_t buf[1024];
    const uint32_t c1 = FX_FAR_CLUSTER, c2 = FX_FAR_CLUSTER + 1u;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT(fat32_set_fat_entry(fx.vol, c1, c2) == 0 && fat32_set_fat_entry(fx.vol, c2, 0x0FFFFFFFu) == 0,
                "a two-cluster chain");
    memset(&f, 0, sizeof(f));
    f.volume = fx.vol;
    f.first_cluster = c1;
    f.file_size = 1024u;
    f.node.fs_data = &f;
    f.node.ops = &fat32_file_ops;
    f.node.type = VFS_FILE;
    f.node.size = 1024u;
    scache_flush(fx.vol);
    scache_invalidate(fx.vol);

    fx.fail_read_lba = cluster_to_sector(fx.vol, c2);
    TEST_ASSERT_EQ(vfs_read(&f.node, 512u, 512u, buf), -1, "a read that starts at the unreadable cluster fails");
    TEST_ASSERT_EQ(vfs_read(&f.node, 0u, 1024u, buf), 512, "a read across it returns the cluster before it");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(vfs_read(&f.node, 512u, 512u, buf), 512, "and the cluster reads once the device does");
    /* A chain that ends inside the recorded length is damage, not the end. */
    TEST_ASSERT_EQ(fat32_set_fat_entry(fx.vol, c1, 0x0FFFFFFFu), 0, "the chain now ends after one cluster");
    TEST_ASSERT_EQ(vfs_read(&f.node, 512u, 512u, buf), -1, "a read past the chain's end inside the file fails");
    TEST_ASSERT_EQ(vfs_read(&f.node, 0u, 1024u, buf), 512, "a read across it returns the cluster there is");
    TEST_ASSERT_EQ(vfs_read(&f.node, 1024u, 512u, buf), 0, "and a read at the recorded end is the end");
    fx_close(&fx);
}

static void test_fat32_replace_cold_destination_read_failure(void)
{
    struct fx_volume fx;
    uint32_t src_data, dst_data, next;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp"), 0,
                   "source created in the first cluster");
    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 3u);
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "report.json"), 0,
                   "destination created in the second cluster");
    src_data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp");
    dst_data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "report.json");
    next = fat32_get_fat_entry(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT(next >= 2u && next < FAT32_EOC, "the directory spans two clusters");
    scache_flush(fx.vol);
    scache_invalidate(fx.vol);

    /* The destination lookup's read succeeds; the next read of that sector fails. */
    fx.fail_read_lba = cluster_to_sector(fx.vol, next);
    fx.fail_read_skip = 1u;
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp", "report.json",
                                 VFS_RENAME_REPLACE_EXISTING) != 0,
                "the replace reports the failed read");
    fx.fail_read_lba = FX_NO_FAULT;
    fx.fail_read_skip = 0u;
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp"), src_data,
                   "the source keeps its long name and its data");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "report.json"), dst_data,
                   "the destination is unchanged");
    TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp", "report.json",
                                    VFS_RENAME_REPLACE_EXISTING), 0,
                   "and a retry succeeds");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "report.json"), src_data,
                   "publishing the new data");
    fx_close(&fx);
}

/* Build: PADs, then a source run whose slots end one cluster and whose short entry
 * opens the next, then a destination after it. */
static void fx_source_across_clusters(struct fx_volume *fx, uint32_t *src_data,
                                      uint32_t *dst_data, uint32_t *second)
{
    fx_pad_short(fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 2u);
    fat32_create_file_vol(fx->vol, FX_ROOT_CLUSTER, "report.json.tmp");
    fat32_create_file_vol(fx->vol, FX_ROOT_CLUSTER, "report.json");
    *src_data = fx_cluster_of(fx->vol, FX_ROOT_CLUSTER, "report.json.tmp");
    *dst_data = fx_cluster_of(fx->vol, FX_ROOT_CLUSTER, "report.json");
    *second = fat32_get_fat_entry(fx->vol, FX_ROOT_CLUSTER);
    scache_flush(fx->vol);
    scache_invalidate(fx->vol);
}

/* Once the source's short entry is gone it has no name, so a failed slot cleanup
 * must not stop the switch that gives its data one. */
static void test_fat32_replace_survives_slot_cleanup_failure(void)
{
    struct fx_volume fx;
    uint32_t src_data, dst_data, second;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    fx_source_across_clusters(&fx, &src_data, &dst_data, &second);
    TEST_ASSERT(second >= 2u && second < FAT32_EOC, "the directory spans two clusters");

    /* Two lookups read the slot sector; the cleanup's read of it fails. */
    fx.fail_read_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    fx.fail_read_skip = 2u;
    TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp", "report.json",
                                    VFS_RENAME_REPLACE_EXISTING), 0,
                   "the replace completes");
    fx.fail_read_lba = FX_NO_FAULT;
    fx.fail_read_skip = 0u;
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "report.json"), src_data,
                   "the destination holds the new data");
    fx_close(&fx);
}

/* If the source's removal cannot reach the device, a returned error must leave the
 * source named, or a retry has nothing to find. */
/* A truncate whose directory write fails must leave the file as it was: the old
 * entry over its still-allocated chain, never an entry pointing at clusters the
 * free pool can hand to another file. The FAT sectors stay writable, which is
 * the case where freeing first used to corrupt. */
static void test_fat32_truncate_dir_write_failure_keeps_chain(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc loc;
    uint32_t data;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "evidence.json"), 0,
                   "file created");
    data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "evidence.json");
    TEST_ASSERT(data >= 2u, "the file owns a data cluster");
    scache_flush(fx.vol);
    scache_invalidate(fx.vol);

    fx.fail_write_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT(fat32_truncate(fx.vol, FX_ROOT_CLUSTER, "evidence.json", 0u) != 0,
                "the truncate reports the failed directory write");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, data) != 0u, 1,
                   "the data cluster is still allocated");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "evidence.json"), data,
                   "the cached entry still names its chain");

    fx.fail_write_lba = FX_NO_FAULT;
    scache_flush(fx.vol);
    scache_invalidate(fx.vol);
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "evidence.json"), data,
                   "on disk too, the entry still names its chain");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, data) != 0u, 1,
                   "and on disk the cluster is not free");

    TEST_ASSERT_EQ(fat32_truncate(fx.vol, FX_ROOT_CLUSTER, "evidence.json", 0u), 0,
                   "a retry succeeds");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "evidence.json", &loc), 1,
                   "the file remains");
    TEST_ASSERT_EQ(fx_first_cluster(&loc), 0u, "with no chain");
    TEST_ASSERT_EQ(loc.de.file_size, 0u, "and no bytes");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, data), 0u, "its old cluster is free");
    fx_close(&fx);
}

/* A shrink cuts the chain in the cache, and the cache flushes in slot order, so
 * with the retained cluster and the tail in different FAT sectors the tail could
 * reach the disk free while the retained cluster still links to it. The cut must
 * land first; when it cannot, the tail stays allocated. */
static void test_fat32_shrink_keeps_tail_until_cut_lands(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc loc;
    uint32_t head;
    const uint32_t *fat1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "two.bin"), 0,
                   "file created");
    head = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "two.bin");
    TEST_ASSERT(head >= 2u && head / FAT32_ENTRIES_PER_SECTOR !=
                FX_FAR_CLUSTER / FAT32_ENTRIES_PER_SECTOR,
                "head and tail clusters sit in different FAT sectors");
    TEST_ASSERT_EQ(fat32_set_fat_entry(fx.vol, head, FX_FAR_CLUSTER), 0, "head links to tail");
    TEST_ASSERT_EQ(fat32_set_fat_entry(fx.vol, FX_FAR_CLUSTER, 0x0FFFFFFFu), 0, "tail ends");
    TEST_ASSERT_EQ(fat32_truncate(fx.vol, FX_ROOT_CLUSTER, "two.bin", 1024u), 0,
                   "the entry records two clusters");
    scache_flush(fx.vol);
    scache_invalidate(fx.vol);

    /* The FAT1 sector holding the head's entry refuses writes; the tail's is fine. */
    fx.fail_write_lba = FX_RESERVED + head / FAT32_ENTRIES_PER_SECTOR;
    TEST_ASSERT_EQ(fat32_truncate(fx.vol, FX_ROOT_CLUSTER, "two.bin", 512u), 0,
                   "the new size is committed");
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, FX_FAR_CLUSTER) != 0u,
                "the tail is not freed while the cut is not on the device");
    scache_flush(fx.vol);
    fat1 = (const uint32_t *)(fx.disk + FX_RESERVED * 512u);
    TEST_ASSERT_EQ(fat1[head] & 0x0FFFFFFFu, FX_FAR_CLUSTER, "on disk the head still links");
    TEST_ASSERT(fat1[FX_FAR_CLUSTER] != 0u, "and on disk the tail it links to is allocated");

    fx.fail_write_lba = FX_NO_FAULT;
    scache_flush(fx.vol);
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "two.bin", &loc), 1, "file remains");
    TEST_ASSERT_EQ(loc.de.file_size, 512u, "at its new size");
    TEST_ASSERT_EQ(fat1[head] & 0x0FFFFFFFu, 0x0FFFFFFFu, "the cut lands once the sector writes");
    TEST_ASSERT_EQ(fx.vol->needs_repair, 1, "and the detached tail marks the volume for repair");
    fx_close(&fx);
}

/* A size near the largest a file can have needs its clusters counted without a
 * wrap: a count of none would cut the chain after the first. */
static void test_fat32_shrink_near_largest_size_keeps_chain(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc loc;
    uint32_t head;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "big.bin"), 0, "file created");
    head = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "big.bin");
    TEST_ASSERT_EQ(fat32_set_fat_entry(fx.vol, head, FX_FAR_CLUSTER), 0, "head links to tail");
    TEST_ASSERT_EQ(fat32_set_fat_entry(fx.vol, FX_FAR_CLUSTER, 0x0FFFFFFFu), 0, "tail ends");
    TEST_ASSERT_EQ(fat32_truncate(fx.vol, FX_ROOT_CLUSTER, "big.bin", 0xFFFFFFFFu), 0, "the largest size");
    TEST_ASSERT_EQ(fat32_truncate(fx.vol, FX_ROOT_CLUSTER, "big.bin", 0xFFFFFF00u), 0, "a little less");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, head) & 0x0FFFFFFFu, FX_FAR_CLUSTER, "the chain is whole");
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, FX_FAR_CLUSTER) != 0u, "and its tail is not freed");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "big.bin", &loc), 1, "the file remains");
    TEST_ASSERT_EQ(loc.de.file_size, 0xFFFFFF00u, "at its new size");
    fx_close(&fx);
}

static void test_fat32_replace_failed_removal_keeps_source(void)
{
    struct fx_volume fx;
    uint32_t src_data, dst_data, second;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    fx_source_across_clusters(&fx, &src_data, &dst_data, &second);
    TEST_ASSERT(second >= 2u && second < FAT32_EOC, "the directory spans two clusters");

    fx.fail_write_lba = cluster_to_sector(fx.vol, second);
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp", "report.json",
                                 VFS_RENAME_REPLACE_EXISTING) != 0,
                "the replace reports the failed write");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp"), src_data,
                   "the source keeps its name and data");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "report.json"), dst_data,
                   "the destination is unchanged");
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp", "report.json",
                                    VFS_RENAME_REPLACE_EXISTING), 0, "a retry succeeds");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "report.json"), src_data,
                   "publishing the new data");
    fx_close(&fx);
}

/* A crash must never publish a short entry ahead of its long-name slots: with the
 * new run in a hole before the source, fsck would keep that bare alias and drop the
 * source, leaving the file under neither requested name. */
static void test_fat32_rename_into_hole_crash_sweep(void)
{
    uint32_t crash_at = 0;
    uint32_t total = FX_NO_CRASH;

    while (total == FX_NO_CRASH || crash_at <= total) {
        struct fx_volume fx, after;
        uint32_t data, seen_new, seen_tmp;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        TEST_ASSERT_EQ(fx_open(&after), 0, "second view allocated");
        if (!fx.vol || !fx.disk || !after.vol || !after.disk) {
            fx_close(&fx);
            fx_close(&after);
            return;
        }

        /* A deleted run spanning the cluster boundary, then the source after it. */
        fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 2u);
        fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "hole-maker.json");
        fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp");
        fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "hole-maker.json");
        data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp");
        scache_flush(fx.vol);
        scache_invalidate(fx.vol);
        /* Cache the short entry's sector first, so a slot-order flush writes it
         * first. Lookups read around the cache, so this has to be a direct read. */
        {
            uint8_t sector_buf[512];
            uint32_t second = fat32_get_fat_entry(fx.vol, FX_ROOT_CLUSTER);

            scache_invalidate(fx.vol);
            TEST_ASSERT_EQ(fat32_read_sector(fx.vol, cluster_to_sector(fx.vol, second),
                                             sector_buf), 0, "short entry's sector cached");
        }

        fx.writes = 0;
        if (total != FX_NO_CRASH)
            fx.crash_after = crash_at - 1u;     /* the cut falls on each write in turn */
        (void)fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp",
                               "boot-trend.json", 0u);
        if (total == FX_NO_CRASH)
            total = fx.writes;

        memcpy(after.disk, fx.disk, FX_SECTORS * 512u);
        TEST_ASSERT_EQ(fat32_fsck(after.vol, 1), 0, "fsck repairs the volume");
        seen_new = fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "boot-trend.json");
        seen_tmp = fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp");
        TEST_ASSERT((seen_new == data) != (seen_tmp == data),
                    "exactly one requested name owns the file at every crash point");

        fx_close(&fx);
        fx_close(&after);
        crash_at++;
    }
}

static int fx_has_name(struct fat32_volume *vol, const char *name)
{
    struct fat32_dirent_loc loc;

    return fat32_dir_lookup(vol, FX_ROOT_CLUSTER, name, &loc) == 1;
}

/* Ten clusters of empty files under the root: more than one listing holds. */
static void fx_fill_root(struct fx_volume *fx)
{
    uint32_t *fat = (uint32_t *)(fx->disk + FX_RESERVED * 512u);
    uint32_t c, e;

    for (c = FX_ROOT_CLUSTER; c < FX_ROOT_CLUSTER + 10u; c++) {
        struct fat32_dir_entry *de = (struct fat32_dir_entry *)
            (fx->disk + (uint64_t)cluster_to_sector(fx->vol, c) * 512u);

        for (e = 0; e < FX_DIR_ENTRIES; e++) {
            memcpy(de[e].name, "FILL00  TXT", 11);
            de[e].name[4] = (uint8_t)('A' + c);
            de[e].name[5] = (uint8_t)('A' + e);
            de[e].attr = FAT32_ATTR_ARCHIVE;
        }
        fat[c] = fat[c + FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR] =
            (c + 1u < FX_ROOT_CLUSTER + 10u) ? c + 1u : 0x0FFFFFFFu;
    }
}

/* How often a directory's enumeration gives a name. */
static uint32_t fx_listed(struct vfs_node *dir, const char *name)
{
    struct vfs_dirent de;
    uint32_t i = 0, n = 0;

    while (vfs_readdir_entry(dir, i++, &de) == VFS_DIR_ENTRY)
        n += strcmp(de.name, name) == 0;
    return n;
}

/* A volume a failed rename sealed, its device well again: the file `other` closes, nothing
 * is written, the name `gone` stays gone however much else is read, and the volume is not
 * marked clean. */
static void fx_check_sealed_goes_on(struct fx_volume *fx, struct vfs_node *root, const char *other,
                                    const char *gone)
{
    struct vfs_node *n = fat32_dir_ops.finddir(root, other);
    uint8_t buf[512];
    uint32_t i;

    TEST_ASSERT(n != NULL, "another file is found");
    if (n)
        TEST_ASSERT_EQ(fat32_file_ops.close(n), 0, "and closes");
    TEST_ASSERT(fat32_dir_ops.create(root, "late.txt", VFS_FILE) != 0, "no file is made");
    for (i = 0; i < 2u * SCACHE_SLOTS; i++)
        TEST_ASSERT_EQ(fat32_read_sector(fx->vol, FX_SECTORS - 1u - i, buf), 0, "other sectors are read");
    TEST_ASSERT(!fx_has_name(fx->vol, gone), "the name stays gone");
    (void)fat32_mark_clean(fx->vol);
    TEST_ASSERT_EQ(((const uint32_t *)(fx->disk + FX_RESERVED * 512u))[1] & 0x08000000u, 0u,
                   "and the volume is not marked clean");
}

/* A publication that fails is taken back, whether it landed or not, and the volume
 * goes on; when it landed and cannot be taken back, both names own one chain and the
 * volume stops taking writes. The new run lies in a hole before the source, across
 * two sectors: a rollback that took its slots first would leave fsck a bare alias. */
static void test_fat32_rename_failed_publication(void)
{
    /* The short entry's sector: write 0 stages it, 1 publishes it, 2 takes it back. */
    static const struct {
        uint32_t from, to, landed;
        int sealed, reads;
    } cases[] = {
        { 1u, ~0u, 2u, 1, 1 },              /* landed, and no rollback write lands */
        { 1u, 2u,  2u, 0, 1 },              /* landed, taken back */
        { 1u, 2u,  0u, 0, 0 },              /* did not land */
        { 1u, 2u,  0u, 0, 1 },              /* nor is that known */
        { 1u, ~0u, 0u, 0, 0 },              /* nothing of it ever lands */
        { 1u, 3u,  6u, 0, FX_READ_ONCE },   /* both landed though both reported failure */
        { 0u, ~0u, 1u, 0, 0 },              /* staged only */
    };
    uint32_t c;

    for (c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        struct fx_volume fx, after;
        struct fat32_file root;
        uint32_t data, second;
        int seen_new, seen_old;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        TEST_ASSERT_EQ(fx_open(&after), 0, "second view allocated");
        if (!fx.vol || !fx.disk || !after.vol || !after.disk) {
            fx_close(&fx);
            fx_close(&after);
            return;
        }
        fx_fill_root(&fx);              /* longer than one listing, so lookups use the index */
        fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 2u);
        fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "hole-maker.json");
        fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp");
        fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "hole-maker.json");
        data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp");
        TEST_ASSERT(data >= 2u, "the source owns a chain");
        TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "everything before the rename is on the device");
        fx_disk_clean(&fx);             /* the rename is the mount's first write */
        fx.vol->in_use_marked = 0;

        second = FX_ROOT_CLUSTER;       /* the directory's last cluster */
        while (fat32_get_fat_entry(fx.vol, second) < FAT32_EOC)
            second = fat32_get_fat_entry(fx.vol, second);
        fx_root_dir(&fx, &root);            /* the listing is warm, as a program leaves it */
        TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "boot-trend.json") == NULL, "the new name is free");
        TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "boot-trend.json.tmp") != NULL, "the source is listed");
        TEST_ASSERT(fx.vol->dir_index[0] && fx.vol->dir_index[0]->dir == FX_ROOT_CLUSTER,
                    "through the directory's index");
        TEST_ASSERT_EQ(fx_listed(&root.node, "boot-trend.json.tmp"), 1u, "and enumerated");
        fx.fault_from = cases[c].from;
        fx.fault_to = cases[c].to;
        fx.fault_landed = cases[c].landed;
        fx.fault_reads = cases[c].reads;
        fx.fault_lba = cluster_to_sector(fx.vol, second);
        if (cases[c].sealed)
            TEST_KLOG_EXPECT("fat32", "not confirmed taken back, volume read-only until repair");
        TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp",
                                     "boot-trend.json", 0u) != 0, "the rename reports the failed write");
        TEST_ASSERT(fx.fault_seen > cases[c].from, "the write meant to fail did");
        fx.fault_lba = FX_NO_FAULT;
        fx.fail_read_lba = FX_NO_FAULT;
        fx.fail_read_once = 0;

        TEST_ASSERT_EQ(fx.vol->read_only, cases[c].sealed, "read-only only when both names may remain");
        TEST_ASSERT(!fx_has_name(fx.vol, "boot-trend.json"), "the new name is gone");
        TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "boot-trend.json") == NULL, "for a program too");
        TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "boot-trend.json.tmp") != NULL, "which still finds the source");
        TEST_ASSERT_EQ(fx_listed(&root.node, "boot-trend.json"), 0u, "the listing has no new name");
        TEST_ASSERT_EQ(fx_listed(&root.node, "boot-trend.json.tmp"), 1u, "and has the source once");
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp"), data,
                       "the source keeps its data");
        if (cases[c].sealed) {
            TEST_ASSERT_EQ(fx.vol->needs_repair, 1, "and the volume waits for repair");
            fx_check_sealed_goes_on(&fx, &root.node, "PAD00", "boot-trend.json");
            TEST_ASSERT(fat32_truncate(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp", 0u) != 0,
                        "a truncate through the source is refused");
            TEST_ASSERT(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp") != 0,
                        "and so is its deletion");
            TEST_ASSERT_EQ(((const uint32_t *)(fx.disk + FX_RESERVED * 512u))[1] & 0x08000000u, 0u,
                           "the device says the volume was in use, so the next mount repairs it");
        } else {
            TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "the device takes writes again");
        }

        memcpy(after.disk, fx.disk, FX_SECTORS * 512u);
        TEST_ASSERT_EQ(fat32_fsck(after.vol, 1), 0, "a fresh mount repairs the volume");
        seen_new = fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "boot-trend.json") == data;
        seen_old = fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp") == data;
        TEST_ASSERT_EQ(seen_new + seen_old, 1, "exactly one requested name owns the file");
        if (!cases[c].sealed) {
            TEST_ASSERT_EQ(seen_old, 1, "the old one");
            TEST_ASSERT_EQ(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "boot-trend.json.tmp"), 0,
                           "the source deletes cleanly");
            TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device too");
            TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "with nothing left to repair");
        }
        fx_close(&fx);
        fx_close(&after);
    }
}

/* A directory sector that takes no more writes: what fails in it fails alone. While it goes
 * on failing, another file closes, one in another directory is renamed, and nothing is owed. */
static void test_fat32_bad_directory_sector_stops_no_other_file(void)
{
    enum { RENAME_TO_IT, CREATE_IN_IT, RENAME_OUT_OF_IT, DELETE_IN_IT, UNLINK_ENTRY, RMDIR_ENTRY };
    static const struct {
        int op;
        uint32_t from;
        int done;
        int read_fails;                 /* so do its reads, until the operation returns */
    } cases[] = {
        { RENAME_TO_IT, 0u, 0, 0 },        /* staging */
        { RENAME_TO_IT, 1u, 0, 0 },        /* the long-name slots go live */
        { RENAME_TO_IT, 2u, 0, 0 },        /* the short entry goes live */
        { CREATE_IN_IT, 0u, 0, 0 },
        { CREATE_IN_IT, 1u, 0, 0 },
        { RENAME_TO_IT, 0u, 0, 1 },
        { RENAME_TO_IT, 1u, 0, 1 },     /* never published, so nothing is in doubt */
        { CREATE_IN_IT, 1u, 0, 1 },
        { RENAME_OUT_OF_IT, 0u, 1, 0 },    /* only the old long-name slots are in it */
        { DELETE_IN_IT, 0u, 1, 0 },
        { UNLINK_ENTRY, 0u, 0, 0 },        /* the short entry itself */
        { RMDIR_ENTRY, 0u, 0, 0 },
        { UNLINK_ENTRY, 0u, 0, 1 },
        { RMDIR_ENTRY, 0u, 0, 1 },
    };
    static const char *const long_name = "a longer file name.txt";
    uint32_t c, i;

    for (c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        int op = cases[c].op, has_long = op == RENAME_OUT_OF_IT || op == DELETE_IN_IT, rc;
        struct fx_volume fx;
        struct fat32_file root;
        struct vfs_node *other;
        uint32_t sub, bad;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "SUB"), 0, "another directory");
        sub = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "SUB");
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, sub, "IN.TXT"), 0, "with a file");
        fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "SRC.TXT");
        fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "HOLE.TXT");
        /* The first sector full; then three entries, or all but the long name's two slots. */
        fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 3u + (has_long ? FX_DIR_ENTRIES - 2u : 3u));
        if (has_long) {
            TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, long_name), 0, "a long name");
            fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "HOLE.TXT");
        } else {
            TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "KEPT"), 0, "a directory in it");
        }
        TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "all of it on the device");
        bad = fat32_get_fat_entry(fx.vol, FX_ROOT_CLUSTER);
        TEST_ASSERT(bad >= 2u && bad < FAT32_EOC, "a second sector");
        fx_root_dir(&fx, &root);

        fx.fault_from = cases[c].from;
        fx.fault_to = ~0u;
        fx.fault_landed = 0u;
        fx.fault_seen = 0u;
        fx.fault_lba = cluster_to_sector(fx.vol, bad);
        fx.fault_reads = cases[c].read_fails;
        if (op == RENAME_TO_IT)
            rc = fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "SRC.TXT", long_name, 0u);
        else if (op == CREATE_IN_IT)
            rc = fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, long_name);
        else if (op == RENAME_OUT_OF_IT)
            rc = fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, long_name, "NEW.TXT", 0u);
        else if (op == UNLINK_ENTRY)
            rc = fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "PAD15");
        else if (op == RMDIR_ENTRY)
            rc = fat32_rmdir(fx.vol, FX_ROOT_CLUSTER, "KEPT");
        else
            rc = fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, long_name);
        TEST_ASSERT_EQ(rc == 0, cases[c].done, "only what needs the sector fails");
        TEST_ASSERT(fx.fault_seen > cases[c].from, "the write meant to fail did");
        fx.fault_reads = 0;
        fx.fail_read_lba = FX_NO_FAULT;
        TEST_ASSERT_EQ(fx.vol->read_only, 0, "the volume goes on");

        other = fat32_dir_ops.finddir(&root.node, "PAD00");
        TEST_ASSERT(other != NULL, "another file is found");
        if (other)
            TEST_ASSERT_EQ(fat32_file_ops.close(other), 0, "and closes");
        TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, sub, "IN.TXT", "OUT.TXT", 0u), 0,
                       "a file elsewhere is renamed");
        TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "and nothing is owed");
        for (i = 0; i < 2u; i++) {              /* here, then as the device has it */
            TEST_ASSERT(!fx_has_name(fx.vol, long_name), "the long name is not there");
            TEST_ASSERT_EQ(fx_has_name(fx.vol, "SRC.TXT"), 1, "the source is");
            TEST_ASSERT_EQ(fx_has_name(fx.vol, "NEW.TXT"), op == RENAME_OUT_OF_IT, "and the new name");
            TEST_ASSERT_EQ(fx_has_name(fx.vol, "PAD15"), 1, "the sector's other entries stay");
            TEST_ASSERT_EQ(fx_has_name(fx.vol, "KEPT"), !has_long, "the directory too");
            scache_invalidate(fx.vol);
            fat32_dir_cache_invalidate(fx.vol);
        }
        fx_close(&fx);
    }
}

/* What a file system owes after a directory write fails, for every operation and every such
 * write: not at all on the device, all of it there, or its first half; read back, or not;
 * once, or from then on. While the fault lasts, files elsewhere go on. After a power loss at
 * that point each file has one whole name. With the device well again the cache's answer is
 * the device's, and a repair finds at most a chain without a name. */
enum { OP_CREATE, OP_MKDIR, OP_RENAME, OP_REPLACE, OP_UNLINK, OP_RMDIR, OP_BASIC, OP_REPAIR, OPS };

static const char *const fx_src_name = "a source file.txt";
static const char *const fx_new_name = "a new file name.txt";

struct fx_table_volume {
    uint32_t sub, kept, src, target, sector[2];
    struct fat32_dir_entry entry;       /* the source's, and where in its cluster */
    uint32_t entry_at;
};

/* The root fills one sector and six entries of a second; `split` puts the target there. A new
 * long name then has its two slots in the first half of that sector and its entry in the other. */
static void fx_table_setup(struct fx_volume *fx, struct fx_table_volume *tv, int op, int split)
{
    struct fat32_dirent_loc a, b;

    TEST_ASSERT_EQ(fat32_create_dir_vol(fx->vol, FX_ROOT_CLUSTER, "SUB"), 0, "another directory");
    tv->sub = fx_cluster_of(fx->vol, FX_ROOT_CLUSTER, "SUB");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx->vol, tv->sub, "IN.TXT"), 0, "with a file");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx->vol, FX_ROOT_CLUSTER, fx_src_name), 0, "the source");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx->vol, FX_ROOT_CLUSTER, "KEPT"), 0, "a directory");
    if (!split)
        fat32_create_file_vol(fx->vol, FX_ROOT_CLUSTER, "TARGET.TXT");
    fx_pad_short(fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES);
    if (split)
        fat32_create_file_vol(fx->vol, FX_ROOT_CLUSTER, "TARGET.TXT");
    if (op == OP_REPAIR) {
        TEST_ASSERT_EQ(fat32_dir_lookup(fx->vol, FX_ROOT_CLUSTER, fx_src_name, &a), 1, "found");
        TEST_ASSERT_EQ(fat32_dir_lookup(fx->vol, FX_ROOT_CLUSTER, "TARGET.TXT", &b), 1, "found too");
        fat32_free_chain(fx->vol, fx_first_cluster(&b));
        fx_same_file(&b, &a);
        TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx->vol, &b), 0, "two names of one file");
    }
    TEST_ASSERT_EQ(fat32_dir_lookup(fx->vol, FX_ROOT_CLUSTER, fx_src_name, &a), 1, "the source is found");
    tv->entry = a.de;
    tv->entry_at = a.byte_offset;
    tv->kept = fx_cluster_of(fx->vol, FX_ROOT_CLUSTER, "KEPT");
    tv->src = fx_cluster_of(fx->vol, FX_ROOT_CLUSTER, fx_src_name);
    tv->target = fx_cluster_of(fx->vol, FX_ROOT_CLUSTER, "TARGET.TXT");
    tv->sector[0] = cluster_to_sector(fx->vol, FX_ROOT_CLUSTER);
    tv->sector[1] = cluster_to_sector(fx->vol, fat32_get_fat_entry(fx->vol, FX_ROOT_CLUSTER));
    fx_cold(fx);
}

static const filetime_t fx_table_time = { .seconds = 1000000000 };

static int fx_table_run(struct fx_volume *fx, int op)
{
    struct fat32_file f;

    switch (op) {
    case OP_CREATE:  return fat32_create_file_vol(fx->vol, FX_ROOT_CLUSTER, fx_new_name);
    case OP_MKDIR:   return fat32_create_dir_vol(fx->vol, FX_ROOT_CLUSTER, fx_new_name);
    case OP_RENAME:  return fat32_rename_vol(fx->vol, FX_ROOT_CLUSTER, fx_src_name, fx_new_name, 0u);
    case OP_REPLACE: return fat32_rename_vol(fx->vol, FX_ROOT_CLUSTER, fx_src_name, "TARGET.TXT",
                                             VFS_RENAME_REPLACE_EXISTING);
    case OP_UNLINK:  return fat32_delete_file_vol(fx->vol, FX_ROOT_CLUSTER, fx_src_name);
    case OP_RMDIR:   return fat32_rmdir(fx->vol, FX_ROOT_CLUSTER, "KEPT");
    case OP_BASIC:
        fx_file_from_entry(fx, fx_src_name, &f);
        return fat32_set_basic(fx->vol, &f, NULL, &fx_table_time, NULL, FAT32_ATTR_HIDDEN);
    default:         return fat32_fsck(fx->vol, 1) == 0 ? 0 : -1;
    }
}

/* What the source's entry is after a change of its attributes and time: all of it, or none. */
static void fx_table_basic(struct fat32_volume *vol, const struct fx_table_volume *tv, int rc)
{
    struct fat32_dirent_loc at;

    TEST_ASSERT_EQ(fat32_dir_lookup(vol, FX_ROOT_CLUSTER, fx_src_name, &at), 1, "the changed file is found");
    TEST_ASSERT_EQ((at.de.attr & FAT32_ATTR_HIDDEN) != 0, rc == 0, "the attribute is there only if reported");
    TEST_ASSERT_EQ(at.de.modify_date != tv->entry.modify_date, rc == 0, "and so is the time");
    if (rc != 0)
        TEST_ASSERT_EQ(__builtin_memcmp(&at.de, &tv->entry, sizeof(at.de)), 0, "and no other byte differs");
}

/* The names of a volume after `op`; `rc` its result, or 1 when only what no fault may break is asked. */
static void fx_table_names(struct fat32_volume *vol, const struct fx_table_volume *tv, int op, int rc)
{
    uint32_t src = fx_cluster_of(vol, FX_ROOT_CLUSTER, fx_src_name);
    uint32_t made = fx_cluster_of(vol, FX_ROOT_CLUSTER, fx_new_name);
    uint32_t target = fx_cluster_of(vol, FX_ROOT_CLUSTER, "TARGET.TXT");
    uint32_t kept = fx_cluster_of(vol, FX_ROOT_CLUSTER, "KEPT");

    TEST_ASSERT_EQ(fx_cluster_of(vol, FX_ROOT_CLUSTER, "SUB"), tv->sub, "the other directory stays");
    TEST_ASSERT(fx_has_name(vol, "PAD00") && fx_has_name(vol, "PAD15"), "and the other files");
    TEST_ASSERT(!fx_has_name(vol, "ASOURC~1.TXT") || src != 0u, "no bare alias of the source");
    TEST_ASSERT(!fx_has_name(vol, "ANEWFI~1.TXT") || made != 0u, "nor of the new name");
    if (op != OP_RMDIR || rc < 0)
        TEST_ASSERT_EQ(kept, tv->kept, "a directory not removed is there");
    else if (rc == 0)
        TEST_ASSERT_EQ(kept, 0u, "a removed one is not");
    switch (op) {
    case OP_CREATE:
    case OP_MKDIR:
        TEST_ASSERT(rc != 0 || made != 0u, "what was reported made is there");
        break;
    case OP_RENAME:
        TEST_ASSERT_EQ((src == tv->src) + (made == tv->src), 1, "one whole name owns the file");
        TEST_ASSERT(rc != 0 || made == tv->src, "the new one when that was reported");
        TEST_ASSERT(rc >= 0 || src == tv->src, "the old one when not");
        break;
    case OP_REPLACE:
        TEST_ASSERT(target == tv->target || target == tv->src, "the target opens, old or new");
        TEST_ASSERT(src == 0u || (src == tv->src && target == tv->target), "and no chain has two names");
        TEST_ASSERT(rc != 0 || target == tv->src, "the new one when that was reported");
        TEST_ASSERT(rc >= 0 || src == tv->src || target == tv->src, "the source is not lost");
        break;
    case OP_UNLINK:
        TEST_ASSERT(rc == 0 ? src == 0u : rc > 0 || src == tv->src, "deleted when that was reported");
        break;
    case OP_REPAIR:
        TEST_ASSERT(rc != 0 || (src == 0u) != (target == 0u), "one name after a repair that reports it");
        TEST_ASSERT(src == tv->src || target == tv->src, "and never none");
        break;
    default:
        TEST_ASSERT_EQ(src, tv->src, "the source stays");
        break;
    }
}

/* The power goes: the next mount has the device's bytes alone. The cluster its new name had
 * before the repair, 0 for none. */
/* The same after a power cut: what was reported done is there. What was reported failed may be
 * there too, whole, where the device kept it, said it had not and could not be read. */
static void fx_table_basic_cut(struct fat32_volume *vol, const struct fx_table_volume *tv, int rc)
{
    struct fat32_dirent_loc at;
    int hidden, dated;

    TEST_ASSERT_EQ(fat32_dir_lookup(vol, FX_ROOT_CLUSTER, fx_src_name, &at), 1, "the changed file is found");
    hidden = (at.de.attr & FAT32_ATTR_HIDDEN) != 0;
    dated = at.de.modify_date != tv->entry.modify_date;
    TEST_ASSERT_EQ(hidden, dated, "all of the change or none of it is on the disk");
    TEST_ASSERT(rc != 0 || hidden, "one reported done is on the disk");
    if (!hidden)
        TEST_ASSERT_EQ(__builtin_memcmp(&at.de, &tv->entry, sizeof(at.de)), 0, "and none changes no byte");
}

static uint32_t fx_table_power_off(struct fx_volume *after, const struct fx_volume *fx,
                                   const struct fx_table_volume *tv, int op, int rc)
{
    uint32_t made;

    memcpy(after->disk, fx->disk, FX_SECTORS * 512u);
    scache_invalidate(after->vol);
    fat32_dir_cache_invalidate(after->vol);
    after->vol->dir_cached_cluster = FAT32_DIR_CACHE_NONE;
    after->vol->read_only = 0;
    after->vol->mounted_read_only = 0;
    made = fx_cluster_of(after->vol, FX_ROOT_CLUSTER, fx_new_name);
    TEST_ASSERT_EQ(fat32_fsck(after->vol, 1), 0, "the next mount's repair succeeds");
    fx_table_names(after->vol, tv, op, rc == 0 && !fx->vol->read_only ? 0 : 1);     /* sealed: either name */
    after->vol->fsinfo_free_count = FSINFO_UNKNOWN;
    return made;
}

static void fx_table_case(struct fx_volume *after, int op, int split, uint32_t which, uint32_t from,
                          int mode, int reads, int lasts, int *fired)
{
    struct fx_volume fx;
    struct fx_table_volume tv;
    struct fat32_file root;
    struct vfs_node *n;
    uint32_t made, there;
    int rc, owed;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_table_setup(&fx, &tv, op, split);
    fx_root_dir(&fx, &root);
    fx.fault_from = from;
    fx.fault_to = lasts ? ~0u : from + 1u;
    fx.fault_landed = mode == 1 ? ~0u : 0u;
    /* A tear falls inside the entry when it is one entry that changes. */
    fx.fault_tear = mode != 2 ? 0u : op == OP_BASIC && which == 0u ? tv.entry_at + 16u : 256u;
    fx.fault_reads = reads;
    fx.fault_seen = 0u;
    fx.fault_lba = tv.sector[which];
    rc = fx_table_run(&fx, op) == 0 ? 0 : -1;
    *fired = fx.fault_seen > from;
    fx.fault_reads = 0;                 /* the writes go on failing alone */
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT(op == OP_RENAME || op == OP_REPAIR || !fx.vol->read_only, "the volume goes on");
    if (op != OP_REPAIR)
        fx_table_names(fx.vol, &tv, op, rc);
    made = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, fx_new_name);
    there = fx_table_power_off(after, &fx, &tv, op, rc);
    if (op == OP_BASIC && (mode != 2 || rc == 0))       /* a tear inside one entry is let be */
        fx_table_basic_cut(after->vol, &tv, rc);
    if (op == OP_CREATE || op == OP_MKDIR)
        TEST_ASSERT(there == 0u || made == there, "a name the device has is not hidden, though not reported");

    if (made != 0u && op != OP_RENAME)
        TEST_ASSERT(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, fx_new_name) != 0, "a name in use is taken");

    if (!fx.vol->read_only) {
        n = fat32_dir_ops.finddir(&root.node, which ? "PAD00" : "PAD15");
        TEST_ASSERT(n != NULL, "a file of the other sector opens");
        if (n) {
            TEST_ASSERT_EQ(fat32_file_ops.write(n, 0, 5, (const uint8_t *)"hello"), 5, "is written");
            TEST_ASSERT_EQ(fat32_file_ops.close(n), 0, "and closes");
        }
        owed = scache_flush_all(fx.vol) != 0;
        TEST_ASSERT(!owed || lasts, "nothing is owed once the device takes writes");
        TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, tv.sub, "IN.TXT", "OUT.TXT", 0u) != 0, owed,
                       "one elsewhere is renamed unless an entry waits for the device");
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, tv.sub, "MORE.TXT"), 0, "and another made");
        TEST_ASSERT(made == 0u || fx_cluster_of(fx.vol, tv.sub, "MORE.TXT") != made, "from clusters of its own");
    }

    if (lasts)                          /* else the device is well: read below */
        (void)fx_table_power_off(after, &fx, &tv, op, rc);

    fx.fault_lba = FX_NO_FAULT;
    if (!fx.vol->read_only) {
        TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "a device well again takes all that is owed");
        fx_cold(&fx);
        if (op == OP_REPAIR && rc != 0)
            TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "the next repair succeeds");
        fx_table_names(fx.vol, &tv, op, op == OP_REPAIR ? 0 : rc);
        if (op == OP_BASIC)
            fx_table_basic(fx.vol, &tv, rc);
        if (op == OP_CREATE || op == OP_MKDIR)
            TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, fx_new_name), made, "the name stays as it was");
        if (op != OP_REPLACE || rc == 0)
            TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "with nothing left to repair");
        else
            TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "but a chain without a name");
    }
    fx_close(&fx);
}

static void test_fat32_directory_write_fault_table(void)
{
    struct fx_volume after;
    uint32_t which, from, cases = 0;
    int op, split, v, fired;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_KLOG_SUPPRESS("fsck");
    TEST_ASSERT_EQ(fx_open(&after), 0, "second view allocated");
    if (!after.vol || !after.disk) { fx_close(&after); return; }
    for (op = 0; op < OPS; op++) {
        for (split = 0; split < (op == OP_REPLACE || op == OP_REPAIR ? 2 : 1); split++) {
            for (which = 0; which < 2u; which++) {
                for (from = 0, fired = 1; fired; from++) {
                    for (v = 0; v < 12 && fired; v++, cases++)
                        fx_table_case(&after, op, split, which, from, v % 3, (v / 3) % 2, v / 6, &fired);
                }
            }
        }
    }
    TEST_ASSERT(cases > 200u, "the table is walked");
    fx_close(&after);
}

/* The cache's own promises: with every slot modified and one sector refusing writes, that
 * sector's bytes are never the ones thrown out and another sector gives up its slot; one
 * whose write landed though reported failed is free; a FAT sector of zeros is no dead directory
 * entry, and stays owed. */
static void test_fat32_cache_keeps_what_did_not_land(void)
{
    struct fx_volume fx;
    uint32_t base, i;
    uint8_t buf[512], back[512];
    int landed;

    TEST_KLOG_SUPPRESS("fat32");
    for (landed = 0; landed < 2; landed++) {
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        base = cluster_to_sector(fx.vol, 100u);
        memset(fx.disk + base * 512u, 0xE5, 512u);
        memset(buf, 0, sizeof(buf));
        TEST_ASSERT_EQ(fat32_write_dir_sector(fx.vol, base, buf), 0, "a dead entry, the oldest slot");
        for (i = 1; i < SCACHE_SLOTS; i++) {
            memset(buf, (int)i, sizeof(buf));
            TEST_ASSERT_EQ(fat32_write_sector(fx.vol, base + i, buf), 0, "every other slot modified");
        }
        fx.fault_from = 0u;
        fx.fault_to = ~0u;
        fx.fault_landed = landed ? ~0u : 0u;
        fx.fault_lba = base;
        memset(buf, 0x77, sizeof(buf));
        TEST_ASSERT_EQ(fat32_write_sector(fx.vol, base + SCACHE_SLOTS, buf), 0,
                       "a sector that takes no writes costs no other its slot");
        TEST_ASSERT_EQ(fat32_read_sector(fx.vol, base, back), 0, "the sector reads");
        TEST_ASSERT_EQ(back[0], 0u, "as it was written");
        TEST_ASSERT_EQ(scache_flush(fx.vol) == 0, landed, "its writer hears of it");
        fx_close(&fx);
    }

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    memset(fx.disk + (FX_RESERVED + 5u) * 512u, 0xE5, 512u);
    memset(buf, 0, sizeof(buf));
    TEST_ASSERT_EQ(fat32_write_dir_sector(fx.vol, FX_RESERVED + 5u, buf), 0, "a slot that held entries");
    TEST_ASSERT_EQ(fat32_write_sector(fx.vol, FX_RESERVED + 5u, buf), 0, "holds a FAT sector now");
    fx.fail_write_lba = FX_RESERVED + 5u;
    for (i = 0; i < 3u; i++)
        TEST_ASSERT(scache_flush_all(fx.vol) != 0, "every flush of the volume fails while it is owed");
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "and the device takes it");
    TEST_ASSERT_EQ(fx.disk[(FX_RESERVED + 5u) * 512u], 0u, "as written");
    fx_close(&fx);
}

/* A replace that fails and cannot put its source back leaves that name in the cache alone.
 * A rename elsewhere could have to stop all writes, and would lose it: it is refused until
 * the device has the name. So is one of a file whose entry on the device is not known to be
 * the one here, which would leave two unlike entries of one chain. */
static void test_fat32_rename_waits_for_what_is_owed(void)
{
    int shape;

    TEST_KLOG_SUPPRESS("fat32");
    for (shape = 0; shape < 2; shape++) {
        struct fx_volume fx;
        struct fx_table_volume tv;
        struct fat32_file f;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_table_setup(&fx, &tv, OP_REPLACE, 0);
        fx.fault_from = shape == 0 ? 1u : 0u;       /* after the source's removal */
        fx.fault_to = ~0u;
        fx.fault_landed = shape == 0 ? 0u : 1u;
        fx.fault_reads = shape == 0 ? 0 : 1;
        fx.fault_lba = tv.sector[0];
        if (shape == 0) {
            TEST_ASSERT(fx_table_run(&fx, OP_REPLACE) != 0, "the replace fails");
        } else {
            fx_file_from_entry(&fx, fx_src_name, &f);
            TEST_ASSERT(fat32_set_attr(fx.vol, &f, FAT32_ATTR_HIDDEN) != 0, "the change is not confirmed");
            fx.fault_reads = 0;
            fx.fail_read_lba = FX_NO_FAULT;
        }
        TEST_ASSERT(fat32_rename_vol(fx.vol, tv.sub, "IN.TXT", "OUT.TXT", 0u) != 0, "a rename elsewhere waits");
        TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, fx_src_name, fx_new_name, 0u) != 0,
                    "and one of the file itself");
        TEST_ASSERT_EQ(fx.vol->read_only, 0, "the volume goes on");
        fx.fault_lba = FX_NO_FAULT;
        TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, tv.sub, "IN.TXT", "OUT.TXT", 0u), 0, "until the device is well");
        fx_cold(&fx);
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, fx_src_name), tv.src, "the source is there");
        TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "with nothing to repair");
        fx_close(&fx);
    }
}

/* What a replace and the cache must hold on to when more than one thing fails. */
static void test_fat32_replace_keeps_its_source(void)
{
    struct fx_volume fx;
    struct fx_table_volume tv;
    uint8_t buf[512];
    uint32_t i;
    int crowded;

    TEST_KLOG_SUPPRESS("fat32");
    for (crowded = 0; crowded < 2; crowded++) {
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_table_setup(&fx, &tv, OP_REPLACE, 1);
        fx.fault_from = 0u;
        fx.fault_to = ~0u;
        if (crowded) {
            /* All slots but one hold sectors that take no writes. */
            memset(buf, 0x41, sizeof(buf));
            fx.fail_write_lba = FX_SECTORS - SCACHE_SLOTS;
            fx.fail_write_more = SCACHE_SLOTS - 1u;
            for (i = 1; i < SCACHE_SLOTS; i++)
                TEST_ASSERT_EQ(fat32_write_dir_sector(fx.vol, FX_SECTORS - i, buf), 0, "a sector stays owed");
            TEST_ASSERT(scache_flush(fx.vol) != 0, "its writer hears of it");
            TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "and no one else");
        } else {
            fx.fail_read_skip = 1u;     /* the first read-back answers, the next would not */
            fx.fault_reads = 1;
        }
        fx.fault_lba = tv.sector[1];
        TEST_ASSERT(fx_table_run(&fx, OP_REPLACE) != 0, "a switch that did not land is no replace");
        fx.fault_lba = FX_NO_FAULT;
        fx.fail_read_lba = FX_NO_FAULT;
        fx.fail_write_lba = FX_NO_FAULT;
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, fx_src_name), tv.src, "the source has its name");
        scache_flush_all(fx.vol);
        fx_cold(&fx);
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, fx_src_name), tv.src, "on the device too");
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "TARGET.TXT"), tv.target, "as the target has its data");
        fx_close(&fx);
    }
}

/* The first half of a sector lands with a live change, the rest differs in dead entries: the
 * cache owes nothing, and the device still owes the change a sync. */
static void test_fat32_failed_write_owes_a_sync(void)
{
    struct fx_volume fx;
    uint8_t buf[512];
    uint32_t base;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    base = cluster_to_sector(fx.vol, 100u);
    memset(buf, 0xE5, sizeof(buf));
    memset(buf, 0x41, 32u);
    TEST_ASSERT_EQ(fat32_write_dir_sector(fx.vol, base, buf), 0, "one live entry");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    fx.vol->dirty_since_sync = 0;
    memset(buf + 12, 0x42, 8u);
    memset(buf + 481, 0x42, 31u);
    TEST_ASSERT_EQ(fat32_write_dir_sector(fx.vol, base, buf), 0, "it changes, and a dead one");
    fx.fault_from = 0u;
    fx.fault_to = ~0u;
    fx.fault_tear = 256u;
    fx.fault_lba = base;
    (void)scache_flush(fx.vol);
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "nothing is owed");
    TEST_ASSERT_EQ(fx.disk[base * 512u + 12u], 0x42u, "the change is on the device");
    TEST_ASSERT_EQ(fx.vol->dirty_since_sync, 1u, "and the next flush syncs it");
    fx.fault_lba = FX_NO_FAULT;
    fx_close(&fx);
}

/* An entry torn between two chains can name a third file's cluster. It is not that file under
 * a second name, and a repair that cannot tell them apart changes nothing. */
static void test_fat32_fsck_unlike_entries_are_not_one_file(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc a, b;
    uint8_t *before;
    int unlike, dirs, k;

    TEST_KLOG_SUPPRESS("fsck");
    for (k = 0; k < 6; k++) {
        unlike = k % 3;
        dirs = k / 3;
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        (dirs ? fat32_create_dir_vol : fat32_create_file_vol)(fx.vol, FX_ROOT_CLUSTER, "ONE.TXT");
        (dirs ? fat32_create_dir_vol : fat32_create_file_vol)(fx.vol, FX_ROOT_CLUSTER, "TWO.TXT");
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "ONE.TXT", &a), 1, "found");
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "TWO.TXT", &b), 1, "found too");
        fat32_free_chain(fx.vol, fx_first_cluster(&b));
        fx_same_file(&b, &a);
        b.de.attr ^= FAT32_ATTR_ARCHIVE;        /* some systems set it on a rename */
        if (unlike == 1)
            b.de.modify_time ^= 1u;
        if (unlike == 2)
            b.de.attr |= FAT32_ATTR_HIDDEN;
        TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx.vol, &b), 0, "two entries of one chain");
        fx_cold(&fx);
        before = fx.disk + cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u;
        TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1) != 0, unlike != 0, "only one file renamed is repaired");
        TEST_ASSERT_EQ((before[a.byte_offset] == 0xE5) + (before[b.byte_offset] == 0xE5), unlike == 0,
                       "and only of that one a name is dropped");
        fx_close(&fx);
    }
}

/* A rename whose old entry cannot be removed leaves two names of one chain, and the sector
 * of the old one goes on refusing writes into the next mount. The repair keeps one whole
 * name, whichever of the two comes first, and the removal may have landed all the same. In
 * shape 4 another file's long name is the 8.3 name of the entry to drop; in shape 5 the
 * removal of the other name lands and reports failure. */
static void test_fat32_repair_drops_the_name_it_can(void)
{
    static const char *const old_name = "an older file name.txt";
    static const char *const new_name = "another new name.txt";
    static const char *const other_name = "anothe~2.txt";
    uint32_t shape, i;

    for (shape = 0; shape < 6u; shape++) {
        int other = shape == 4u, new_first = other || (shape & 1u), landed = shape & 2u;
        struct fx_volume fx, after;
        struct fat32_dirent_loc old, loc;
        uint32_t data;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        TEST_ASSERT_EQ(fx_open(&after), 0, "second view allocated");
        if (!fx.vol || !fx.disk || !after.vol || !after.disk) {
            fx_close(&fx);
            fx_close(&after);
            return;
        }
        /* A long name takes three entries. The first sector ends full but for the hole. */
        fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, new_first ? "the hole to come.txt" : old_name);
        if (other)
            fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "anothe~9.txt");
        fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - (other ? 4u : 2u));
        if (new_first) {
            fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, old_name);
            fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "the hole to come.txt");
        }
        data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, old_name);
        TEST_ASSERT(data >= 2u, "the file owns a chain");
        TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "all of it on the device");
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, old_name, &old), 1, "found");
        fx.fault_lba = cluster_to_sector(fx.vol, old.cluster) + old.byte_offset / 512u;
        fx.fault_from = 0u;
        fx.fault_to = ~0u;
        fx.fault_landed = landed ? 1u : 0u;
        if (shape == 0u)                        /* the log counts the same line again */
            TEST_KLOG_EXPECT("fat32", "not confirmed removed, volume read-only until repair");
        TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, old_name, new_name, 0u), 0,
                       "the new name is on the device, so the rename stands");
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, new_name, &loc), 1, "found");
        if (other)
            TEST_ASSERT_EQ(memcmp(loc.de.name, "ANOTHE~2TXT", 11), 0, "under the 8.3 name meant");
        TEST_ASSERT_EQ(loc.cluster < old.cluster || (loc.cluster == old.cluster && loc.byte_offset < old.byte_offset),
                       new_first, "in the order meant");

        memcpy(after.disk, fx.disk, FX_SECTORS * 512u);
        if (other) {                            /* as a system that allows it would have left it */
            struct fat32_lfn_entry *e = (struct fat32_lfn_entry *)
                (after.disk + cluster_to_sector(after.vol, FX_ROOT_CLUSTER) * 512u);

            while (e->attr != FAT32_ATTR_LFN || e->name2[2] != '9')
                e++;
            e->name2[2] = '2';
        }
        after.fault_lba = fx.fault_lba;
        after.fault_from = 0u;
        after.fault_to = ~0u;
        after.fault_landed = landed ? ~0u : 0u;
        if (shape == 5u)
            after.landed_fail_lba = cluster_to_sector(fx.vol, loc.cluster) + loc.byte_offset / 512u;
        TEST_ASSERT_EQ(fat32_fsck(after.vol, 1), 0, "the next mount repairs the volume");
        TEST_ASSERT_EQ(scache_flush(after.vol), 0, "and owes nothing");
        if (new_first && !landed)
            TEST_ASSERT_EQ(after.disk[cluster_to_sector(after.vol, loc.run_cluster) * 512u + loc.run_offset],
                           0xE5u, "the dropped name's long-name slots go too");
        for (i = 0; i < 2u; i++) {              /* here, then as the device has it */
            TEST_ASSERT_EQ((fx_cluster_of(after.vol, FX_ROOT_CLUSTER, old_name) == data) +
                           (fx_cluster_of(after.vol, FX_ROOT_CLUSTER, new_name) == data), 1,
                           "one whole name owns the file");
            TEST_ASSERT(!fx_has_name(after.vol, "ANOLDE~1.TXT") || fx_has_name(after.vol, old_name),
                        "no bare alias of the old name");
            TEST_ASSERT_EQ(fx_has_name(after.vol, other_name), other, "another file of that name stays");
            TEST_ASSERT(other || !fx_has_name(after.vol, "ANOTHE~1.TXT") || fx_has_name(after.vol, new_name),
                        "nor of the new one");
            scache_invalidate(after.vol);
            fat32_dir_cache_invalidate(after.vol);
        }
        TEST_ASSERT_EQ(fat32_fsck(after.vol, 0), 0, "with nothing left to repair");
        fx_close(&fx);
        fx_close(&after);
    }
}

/* The failing sector lost another file's entry on the device: the cache has the only good
 * copy, so it stays owed, fails the flush, and goes out once the sector takes writes. */
static void test_fat32_bad_directory_sector_keeps_what_it_owes(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc loc;
    uint8_t *on_disk;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "SRC.TXT");
    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES + 2u);
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "all of it on the device");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "PAD16", &loc), 1, "found");
    fx.fault_lba = cluster_to_sector(fx.vol, loc.cluster) + loc.byte_offset / 512u;
    fx.fault_from = 0u;
    fx.fault_to = ~0u;
    on_disk = fx.disk + fx.fault_lba * 512u + loc.byte_offset % 512u;
    on_disk[0] = 'X';
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "SRC.TXT", "a longer file name.txt", 0u) != 0,
                "the rename fails");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "which was told; no other operation fails over it");
    TEST_ASSERT(scache_flush_all(fx.vol) != 0, "but the lost entry is still owed");
    fx.fault_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "until the sector takes it");
    TEST_ASSERT_EQ(on_disk[0], 'P', "and it is back on the device");
    TEST_ASSERT_EQ(fx_has_name(fx.vol, "SRC.TXT"), 1, "the source stays");
    fx_close(&fx);
}

/* Two empty files with no chain and one timestamp; "draft.txt" is the one renamed.
 * `hole` puts its new name before it, else the new name opens the next cluster.
 * `first` is the first cluster both name: 0, or an end marker, which is none too. */
static void fx_two_empty_files(struct fx_volume *fx, int hole, uint32_t first)
{
    struct fat32_dirent_loc loc, twin;

    if (hole)
        fat32_create_file_vol(fx->vol, FX_ROOT_CLUSTER, "holes.txt");
    fat32_create_file_vol(fx->vol, FX_ROOT_CLUSTER, "other.txt");
    fx_pad_short(fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 4u);
    fat32_create_file_vol(fx->vol, FX_ROOT_CLUSTER, "draft.txt");
    if (hole)
        fat32_delete_file_vol(fx->vol, FX_ROOT_CLUSTER, "holes.txt");
    TEST_ASSERT_EQ(fat32_truncate(fx->vol, FX_ROOT_CLUSTER, "other.txt", 0u), 0, "a file emptied");
    TEST_ASSERT_EQ(fat32_truncate(fx->vol, FX_ROOT_CLUSTER, "draft.txt", 0u), 0, "and another");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx->vol, FX_ROOT_CLUSTER, "draft.txt", &loc), 1, "found");
    TEST_ASSERT_EQ(fx_first_cluster(&loc), 0u, "with no chain");
    loc.de.first_cluster_hi = (uint16_t)(first >> 16);
    loc.de.first_cluster_lo = (uint16_t)first;
    TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx->vol, &loc), 0, "its first cluster set");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx->vol, FX_ROOT_CLUSTER, "other.txt", &twin), 1, "its neighbour found");
    memcpy((uint8_t *)&twin.de + 11, (const uint8_t *)&loc.de + 11, 21u);   /* all but the name */
    TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx->vol, &twin), 0, "made its twin");
    TEST_ASSERT_EQ(scache_flush(fx->vol), 0, "everything before the rename is on the device");
}

#define FX_CUT_OFF  "two empty files may be one whose rename was cut off; both stay (8.3 names "

/* How many log lines from `seq` on start with `text`. */
static uint32_t fx_log_lines(uint64_t seq, const char *text)
{
    const klog_entry_t *ring;
    uint32_t head, i, n = 0;
    uint64_t now;

    ring = klog_get_ring_snapshot(NULL, &head, &now);
    TEST_ASSERT(now - seq < KLOG_RING_SIZE, "the log still holds the repair's lines");
    for (i = 1; i <= now - seq && i <= KLOG_RING_SIZE; i++)
        n += memcmp(ring[(head + KLOG_RING_SIZE - i) % KLOG_RING_SIZE].message, text,
                    strlen(text)) == 0;
    return n;
}

/* The disk as the next mount repairs it: the renamed file under `want` names (0 = one
 * or two), its twin untouched, and no record left for a later repair to report. */
static void fx_check_empty_names(struct fx_volume *fx, int want)
{
    struct fx_volume after;
    struct fat32_rename_record rec;
    struct fat32_dirent_loc loc;
    uint32_t cluster = FX_ROOT_CLUSTER, i, aliases = 0;
    int names;

    TEST_ASSERT_EQ(fx_open(&after), 0, "second view allocated");
    if (!after.vol || !after.disk) { fx_close(&after); return; }
    memcpy(after.disk, fx->disk, FX_SECTORS * 512u);
    fat32_read_dirty_marker(after.vol);
    TEST_ASSERT_EQ(fat32_fsck(after.vol, 1), 0, "fsck repairs the volume");
    names = fx_has_name(after.vol, "draft.txt") + fx_has_name(after.vol, "final.txt");
    if (want)
        TEST_ASSERT_EQ(names, want, "the file has the names the cut left it");
    else
        TEST_ASSERT(names >= 1, "the file has a requested name");
    TEST_ASSERT(fx_has_name(after.vol, "other.txt"), "an unrelated empty file stays");
    TEST_ASSERT_EQ(fat32_rename_record_read(after.vol, &rec), 0, "no record is left");
    for (; cluster < FAT32_EOC; cluster = fat32_get_fat_entry(after.vol, cluster)) {
        for (i = 0; i < 512u; i += 32u) {
            const uint8_t *de = after.disk + cluster_to_sector(after.vol, cluster) * 512u + i;

            aliases += memcmp(de, "FINAL", 5u) == 0 && de[11] != FAT32_ATTR_LFN;
        }
    }
    TEST_ASSERT_EQ(aliases, (uint32_t)(fat32_dir_lookup(after.vol, FX_ROOT_CLUSTER, "final.txt", &loc) == 1 &&
                                       loc.run_entries > 1u),
                   "no file is left under its 8.3 alias alone");
    fx_close(&after);
}

/* An empty file with no chain renamed while its old entry's sector fails, from each
 * write of it in turn, the failing writes landing or not. Both names stay only when
 * the removal itself did not land. */
static void test_fat32_rename_empty_file_failed_removal(void)
{
    uint32_t from, landed, fired = 1u;

    for (from = 0; fired; from++) {
        fired = 0;
        for (landed = 0; landed < 2u; landed++) {
            struct fx_volume fx;
            struct fat32_dirent_loc old;
            struct fat32_file root;
            uint64_t seq;

            TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
            if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
            fx_two_empty_files(&fx, 0, 0u);
            TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "draft.txt", &old), 1, "found");
            fx.fault_from = from;
            fx.fault_to = ~0u;
            fx.fault_landed = landed ? ~0u : 0u;
            fx.fault_lba = cluster_to_sector(fx.vol, old.cluster) + old.byte_offset / 512u;
            if (from == 0u && !landed)    /* write 0 is the removal; one line, said twice */
                TEST_KLOG_EXPECT("fat32", "not confirmed removed, volume read-only until repair");
            TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "draft.txt", "final.txt", 0u), 0,
                           "the new name is on the device, so the rename stands");
            TEST_ASSERT_EQ(fx.vol->read_only, from == 0u && !landed, "only a removal in doubt stops the volume");
            fired |= fx.fault_seen > from;
            fx.fault_lba = FX_NO_FAULT;
            if (from == 0u && !landed) {
                fx_root_dir(&fx, &root);
                fx_check_sealed_goes_on(&fx, &root.node, "other.txt", "draft.txt");
            }
            TEST_ASSERT(fx_has_name(fx.vol, "final.txt"), "the new name is there");
            TEST_ASSERT(!fx_has_name(fx.vol, "draft.txt"), "and the old one is not");
            seq = klog_get_seq();
            fx_check_empty_names(&fx, from == 0u && !landed ? 2 : 1);
            TEST_ASSERT_EQ(fx_log_lines(seq, FX_CUT_OFF "'draft~1.txt' and 'final~1.txt')"),
                           from == 0u && !landed, "two names are reported, one is not");
            fx_close(&fx);
        }
    }
    TEST_ASSERT(from >= 2u, "the removal was made to fail");
}

/* The same file, the power lost at every device write, with its new name after the
 * old one and before it, and with an end marker for a first cluster. It needs no
 * free cluster. */
static void test_fat32_rename_empty_file_crash_sweep(void)
{
    int shape;

    for (shape = 0; shape < 3; shape++) {
        uint32_t crash_at = 0;
        uint32_t total = FX_NO_CRASH;

        while (total == FX_NO_CRASH || crash_at <= total) {
            struct fx_volume fx;
            uint32_t free_before;

            TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
            if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
            fx_two_empty_files(&fx, shape == 1, shape == 2 ? 0x0FFFFFFFu : 0u);
            free_before = fx_free_clusters(&fx);
            fx.writes = 0;
            if (total != FX_NO_CRASH)
                fx.crash_after = crash_at - 1u;     /* the cut falls on each write in turn */
            TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "draft.txt", "final.txt", 0u), 0,
                           "the rename sees no error");
            if (total == FX_NO_CRASH) {
                total = fx.writes;
                TEST_ASSERT(total >= 4u, "staging, record, new name and removal each reached the device");
                if (shape == 1)
                    TEST_ASSERT_EQ(fx_free_clusters(&fx), free_before, "no cluster was taken");
                fx_check_empty_names(&fx, 1);
            } else {
                fx_check_empty_names(&fx, crash_at > total ? 1 : 0);
            }
            fx_close(&fx);
            crash_at++;
        }
    }
}

/* No empty file is ever deleted on the word of a rename record: not where both entries
 * stand as recorded, since another system can delete the first file and make one equal
 * in every byte in its place, nor where either has changed. And whatever state the
 * record and its sector are in, the volume mounts with both files there. */
static void test_fat32_rename_record_deletes_nothing(void)
{
    enum { AS_RECORDED, FIRST_WRITTEN, FIRST_RENAMED, SECOND_RENAMED, CHANGES };
    enum { PLAIN, MARKED_CLEAN, MARKER_UNREAD, UNREADABLE, UNWRITABLE, NO_WRITE_PATH, DEVICES };
    uint32_t c;

    for (c = 0; c < (uint32_t)CHANGES * DEVICES; c++) {
        uint32_t change = c % CHANGES, device = c / CHANGES;
        struct fx_volume fx;
        struct fat32_volume *mounted;
        struct fat32_rename_record rec;
        struct fat32_dirent_loc a, b;
        uint32_t writes;
        uint64_t seq;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_write_boot_sector(&fx);
        *(uint16_t *)(fx.disk + 48) = 1u;       /* the FSInfo sector */
        fx_two_empty_files(&fx, 0, 0u);
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "draft.txt", &a), 1, "found");
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "other.txt", &b), 1, "found");
        fat32_rename_record_write(fx.vol, &a, &b);
        TEST_ASSERT_EQ(fat32_rename_record_read(fx.vol, &rec), 1, "a rename on record");
        if (device == MARKED_CLEAN || device == MARKER_UNREAD) {
            fx.vol->volume_dirty = 0;
            fat32_set_clean_marker(fx.vol);
        }
        fx_cold(&fx);
        if (change == FIRST_WRITTEN)    /* its time */
            fx.disk[cluster_to_sector(fx.vol, a.cluster) * 512u + a.byte_offset + 22u] ^= 0x20u;
        if (change == FIRST_RENAMED)    /* the first letter of the long name, the alias as it was */
            fx.disk[cluster_to_sector(fx.vol, a.run_cluster) * 512u + a.run_offset + 1u] = 'x';
        if (change == SECOND_RENAMED)
            fx.disk[cluster_to_sector(fx.vol, b.run_cluster) * 512u + b.run_offset + 1u] = 'x';
        if (device == UNREADABLE || device == UNWRITABLE)
            fx.fail_read_lba = 1u;
        if (device == MARKER_UNREAD) {  /* one passing error, so the repair runs on a clean volume */
            fx.fail_read_lba = FX_RESERVED;
            fx.fail_read_once = 1;
        }
        if (device == UNWRITABLE)
            fx.fail_write_lba = 1u;
        if (device == NO_WRITE_PATH)
            fx.dev.write = NULL;

        writes = fx.writes;
        seq = klog_get_seq();
        mounted = fat32_init(&fx.dev);
        TEST_ASSERT(mounted != NULL, "it mounts");
        if (mounted) {
            TEST_ASSERT_EQ(mounted->read_only, device == NO_WRITE_PATH, "writable where the device is");
            TEST_ASSERT(fx_has_name(mounted, change == FIRST_RENAMED ? "xraft.txt" : "draft.txt"),
                        "with the first file");
            TEST_ASSERT(fx_has_name(mounted, change == SECOND_RENAMED ? "xther.txt" : "other.txt"),
                        "and the second");
            if (device == PLAIN) {
                TEST_ASSERT_EQ(fx_log_lines(seq, FX_CUT_OFF "'draft~1.txt' and 'other~1.txt')"),
                               change != FIRST_WRITTEN, "the log names two entries that stand as recorded");
                TEST_ASSERT_EQ(fat32_rename_record_read(mounted, &rec), 0, "once: the record is gone");
            }
            if (device == MARKER_UNREAD)
                TEST_ASSERT_EQ(fx_log_lines(seq, "Dirty marker unreadable"), 1u, "the repair ran");
            if (device == MARKED_CLEAN || device == MARKER_UNREAD)
                TEST_ASSERT_EQ(fx.writes, writes, "a clean volume stays clean");
            if (device == NO_WRITE_PATH) {
                TEST_ASSERT_EQ(fx.writes, writes, "nothing was written");
                TEST_ASSERT_EQ(fx_log_lines(seq, "rename: its record"), 0u, "nor tried");
            }
            fat32_dir_index_release(mounted);
            pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
        }
        fx_close(&fx);
    }
}

/* "FOO." would read back as "FOO", so it is refused whether or not FOO exists, and the
 * file keeps its name; ".FOO" has no 8.3 form and is kept as a long name. */
static void test_fat32_rename_to_dotted_name(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc loc = { 0 };

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "BAR");
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "BAR", "FOO.", 0u) != 0, "a dot at the end is refused");
    TEST_ASSERT(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "long name.") != 0, "for a new file too");
    TEST_ASSERT(fx_has_name(fx.vol, "BAR") && !fx_has_name(fx.vol, "FOO"), "and nothing changed");
    TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "BAR", ".FOO", 0u), 0, "a dot at the start is not");
    fx_cold(&fx);
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, ".FOO", &loc), 1, "found by the name it was given");
    TEST_ASSERT(loc.de.name[0] != ' ', "and its short name does not start with a space, which FAT forbids");
    TEST_ASSERT(!fx_has_name(fx.vol, "BAR") && !fx_has_name(fx.vol, "FOO"), "and by no other");
    fx_close(&fx);
}

/* A sector the boot sector calls FSInfo and that fails: the volume mounts writable, files
 * are renamed and closed, and the sector keeps every byte. One that never reads keeps them
 * also when it would take a write, since nothing says what it holds (a boot sector can name
 * its own backup).
 * A flush reports the count it owes, and no clean marker is set. */
static void test_fat32_fsinfo_that_fails(void)
{
    enum { NO_READ, NO_READ_NO_WRITE, NO_WRITE, FAULTS };
    struct fx_volume fx;
    struct fat32_volume *mounted;
    struct fat32_file root;
    struct vfs_node *n;
    uint8_t before[512];
    uint32_t i, fault;

    for (fault = NO_READ; fault < FAULTS; fault++) {
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_write_boot_sector(&fx);
        *(uint16_t *)(fx.disk + 48) = 1u;       /* the FSInfo sector */
        fx_two_empty_files(&fx, 0, 0u);
        fx_cold(&fx);
        if (fault == NO_WRITE)
            fx_fsinfo_sector(&fx, 100u);
        else
            memset(fx.disk + 512u, 0xA5, 512u);
        memcpy(before, fx.disk + 512u, sizeof(before));
        if (fault != NO_WRITE)
            fx.fail_read_lba = 1u;
        if (fault != NO_READ)
            fx.fail_write_lba = 1u;
        mounted = fat32_init(&fx.dev);
        TEST_ASSERT(mounted != NULL, "it mounts");
        if (mounted) {
            struct fat32_volume *fixture = fx.vol;

            fx.vol = mounted;
            fx_root_dir(&fx, &root);
            fx.watch_lo = 1u;                   /* the FSInfo sector */
            fx.watch_hi = 2u;
            TEST_ASSERT_EQ(fat32_rename_vol(mounted, FX_ROOT_CLUSTER, "draft.txt", "final.txt", 0u), 0,
                           "an empty file is renamed");
            if (fault != NO_WRITE)
                TEST_ASSERT_EQ(fx.watch_sectors, 2u, "a record that was never written is not cleared");
            for (i = 0; i < 2u; i++) {
                n = fx_populated(&fx, &root, i ? "second.txt" : "first.txt", 0);
                TEST_ASSERT(n != NULL, "a file is made");
                fx.watch_sectors = fx.watch_writes = 0u;
                if (n)
                    TEST_ASSERT_EQ(fat32_file_ops.close(n), 0, "and closed");
                TEST_ASSERT_EQ(fx.watch_sectors + fx.watch_writes, 0u,
                               "a close does not wait on a sector known to fail");
            }
            TEST_ASSERT_EQ(scache_flush(mounted), 0, "no write is left behind to fail");
            TEST_ASSERT(fat32_flush_disk(mounted) != 0, "a flush reports the count it owes");
            TEST_ASSERT(fat32_mark_clean(mounted) != 0, "and the volume is not marked clean");
            TEST_ASSERT_EQ(mounted->read_only, 0, "still writable");
            TEST_ASSERT(memcmp(before, fx.disk + 512u, sizeof(before)) == 0, "the sector is untouched");
            if (fault == NO_WRITE) {
                fx.fail_write_lba = FX_NO_FAULT;
                TEST_ASSERT_EQ(fat32_flush_disk(mounted), 0, "a flush tries again, and the count lands");
                fat32_mark_dirty(mounted);      /* the seal of the try above */
                n = fx_populated(&fx, &root, "third.txt", 0);
                mounted->fsinfo_dirty = 1;      /* a count is owed */
                fx.watch_writes = 0u;
                if (n)
                    TEST_ASSERT_EQ(fat32_file_ops.close(n), 0, "closed");
                TEST_ASSERT_EQ(fx.watch_writes, 1u, "and a close writes it again from then on");
            }
            fx.vol = fixture;
            fat32_dir_index_release(mounted);
            pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
        }
        fx_close(&fx);
    }
}

/* A sector the boot sector calls FSInfo and that is not keeps every byte from the moment
 * any read of it succeeds, whoever made that read and whatever fails afterwards: the
 * mount, a rename, or a close. */
static void test_fat32_fsinfo_not_one_is_left_alone(void)
{
    enum { BY_MOUNT, BY_RENAME, BY_CLOSE, READERS };
    struct fx_volume fx;
    struct fat32_volume *mounted;
    uint32_t i, reader, kept;

    for (reader = BY_MOUNT; reader < READERS; reader++) {
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_write_boot_sector(&fx);
        *(uint16_t *)(fx.disk + 48) = 1u;       /* called the FSInfo sector */
        fx_two_empty_files(&fx, 0, 0u);
        fx_cold(&fx);
        memset(fx.disk + 512u, 0xA5, 512u);
        if (reader != BY_MOUNT)
            fx.fail_read_lba = 1u;
        mounted = fat32_init(&fx.dev);
        TEST_ASSERT(mounted != NULL, "it mounts");
        if (mounted) {
            fx.fail_read_lba = reader == BY_RENAME ? FX_NO_FAULT : 1u;
            scache_invalidate(mounted);
            TEST_ASSERT_EQ(fat32_rename_vol(mounted, FX_ROOT_CLUSTER, "draft.txt", "final.txt", 0u), 0,
                           "an empty file is renamed");
            fx.fail_read_lba = reader == BY_CLOSE ? FX_NO_FAULT : 1u;
            scache_invalidate(mounted);
            TEST_ASSERT_EQ(fat32_flush_disk(mounted), 0, "a close writes everything");
            fx.fail_read_lba = 1u;
            scache_invalidate(mounted);
            fat32_create_file_vol(mounted, FX_ROOT_CLUSTER, "NEXT.TXT");
            TEST_ASSERT_EQ(fat32_flush_disk(mounted), 0, "and so does the next");
            for (i = 0, kept = 0; i < 512u; i++)
                kept += fx.disk[512u + i] == 0xA5;
            TEST_ASSERT_EQ(kept, 512u, "the sector is untouched");
            fat32_dir_index_release(mounted);
            pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
        }
        fx_close(&fx);
    }
}

/* The record's own sector failing, at either of its two writes, landed or not: the
 * record is a note, so the rename is done all the same. So it is with no FSInfo. */
static void test_fat32_rename_record_write_fails(void)
{
    uint32_t c;

    for (c = 0; c < 5u; c++) {
        struct fx_volume fx;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_two_empty_files(&fx, 0, 0u);
        if (c == 4u) {
            fx.vol->bpb.fs_info_sector = 0;
        } else {
            fx.fault_from = c / 2u;
            fx.fault_to = ~0u;
            fx.fault_landed = c % 2u ? ~0u : 0u;
            fx.fault_lba = 1u;
        }
        TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "draft.txt", "final.txt", 0u), 0,
                       "the rename is done");
        TEST_ASSERT_EQ(fx.vol->read_only, 0, "and the volume goes on");
        TEST_ASSERT(c == 4u || fx.fault_seen > fx.fault_from, "the write meant to fail did");
        TEST_ASSERT(fx_has_name(fx.vol, "final.txt"), "the new name is there");
        TEST_ASSERT(!fx_has_name(fx.vol, "draft.txt"), "and the old one is not");
        fx_check_empty_names(&fx, 1);
        fx_close(&fx);
    }
}

/* A new entry goes over a slot a renamed file left, which still names that file's
 * chain. The power fails at each write of a second rename and lets part of it land:
 * neither file may take the other's data. The slots are a long name's and a short
 * entry's, in a hole before both files. */
static void test_fat32_rename_torn_publication(void)
{
    static const uint32_t tears[] = { 1u, 12u, 22u, 28u, 33u, 44u, 54u, 60u, 65u, 76u, 86u, 92u };
    uint32_t t;

    for (t = 0; t < sizeof(tears) / sizeof(tears[0]); t++) {
        uint32_t crash_at = 0;
        uint32_t total = FX_NO_CRASH;

        while (total == FX_NO_CRASH || crash_at <= total) {
            static const char *const was[3] = { "A.BIN", "B.BIN", "C.BIN" };
            static const char *const now[3] = { "KEEPA.BIN", "KEEPB.BIN", "KEEPC.BIN" };
            struct fx_volume fx, after;
            uint8_t sector[512];
            uint32_t data[3], moved, i;
            int seen_new, seen_old;

            TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
            TEST_ASSERT_EQ(fx_open(&after), 0, "second view allocated");
            if (!fx.vol || !fx.disk || !after.vol || !after.disk) {
                fx_close(&fx);
                fx_close(&after);
                return;
            }
            for (i = 0; i < 3u; i++)
                fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, was[i]);
            fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "MOVED.BIN");
            for (i = 0; i < 3u; i++)
                fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, now[i]);
            for (i = 0; i < 3u; i++)
                fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, was[i]);
            /* The first three slots are free; each names the chain of a live file, as
             * a rename of that file leaves its old slot. */
            TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "the setup is on the device");
            memcpy(sector, fx.disk + (uint64_t)cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u, 512u);
            for (i = 0; i < 3u; i++) {
                struct fat32_dir_entry *de = (struct fat32_dir_entry *)sector + i;

                data[i] = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, now[i]);
                TEST_ASSERT_EQ(de->name[0], 0xE5, "a freed slot");
                de->first_cluster_hi = (uint16_t)(data[i] >> 16);
                de->first_cluster_lo = (uint16_t)data[i];
            }
            TEST_ASSERT_EQ(fat32_write_sectors_multi(fx.vol, cluster_to_sector(fx.vol, FX_ROOT_CLUSTER), 1,
                                                     sector), 0, "the slots as a rename left them");
            moved = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "MOVED.BIN");
            fx.writes = 0;
            if (total != FX_NO_CRASH) {
                fx.crash_after = crash_at - 1u;     /* the cut falls on each write in turn */
                fx.crash_tear = tears[t];
            }
            (void)fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "MOVED.BIN", "moved-elsewhere.bin", 0u);
            if (total == FX_NO_CRASH) {
                total = fx.writes;
                TEST_ASSERT(fx_entry(&fx, FX_ROOT_CLUSTER, 0)->attr == FAT32_ATTR_LFN, "the freed slots were used");
            }

            memcpy(after.disk, fx.disk, FX_SECTORS * 512u);
            TEST_ASSERT_EQ(fat32_fsck(after.vol, 1), 0, "fsck repairs the volume");
            for (i = 0; i < 3u; i++)
                TEST_ASSERT_EQ(fx_cluster_of(after.vol, FX_ROOT_CLUSTER, now[i]), data[i],
                               "the earlier file keeps its name and data");
            seen_new = fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "moved-elsewhere.bin") == moved;
            seen_old = fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "MOVED.BIN") == moved;
            TEST_ASSERT_EQ(seen_new + seen_old, 1, "and the moved one has one name");
            fx_close(&fx);
            fx_close(&after);
            crash_at++;
        }
    }
}

/* A rename that grows the directory into a cluster whose FAT entry lies in another
 * sector than the link to it, that link's sector first in the cache: the power lost
 * at any write leaves a directory the next mount can walk. */
static void test_fat32_rename_grows_directory_crash_sweep(void)
{
    uint32_t crash_at = 0;
    uint32_t total = FX_NO_CRASH;

    while (total == FX_NO_CRASH || crash_at <= total) {
        struct fx_volume fx, after;
        uint32_t data;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        TEST_ASSERT_EQ(fx_open(&after), 0, "second view allocated");
        if (!fx.vol || !fx.disk || !after.vol || !after.disk) {
            fx_close(&fx);
            fx_close(&after);
            return;
        }
        fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 1u);
        fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "OLD.BIN");
        data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "OLD.BIN");
        fx_cold(&fx);
        (void)fat32_get_fat_entry(fx.vol, FX_ROOT_CLUSTER);     /* cached first, so flushed first */
        fx.vol->fsinfo_next_free = FX_FAR_CLUSTER;
        fx.writes = 0;
        if (total != FX_NO_CRASH)
            fx.crash_after = crash_at - 1u;     /* the cut falls on each write in turn */
        (void)fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "OLD.BIN", "NEW.BIN", 0u);
        if (total == FX_NO_CRASH) {
            total = fx.writes;
            TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, FX_ROOT_CLUSTER), FX_FAR_CLUSTER, "the directory grew");
        }

        memcpy(after.disk, fx.disk, FX_SECTORS * 512u);
        TEST_ASSERT_EQ(fat32_fsck(after.vol, 1), 0, "fsck can walk the directory");
        TEST_ASSERT_EQ((fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "NEW.BIN") == data) +
                       (fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "OLD.BIN") == data), 1,
                       "exactly one name owns the file");
        fx_close(&fx);
        fx_close(&after);
        crash_at++;
    }
}

/* Repair of a long directory whose last sector takes no writes: `names` files have their
 * second name there and their first one sector before. Returns how often the
 * directory's other sectors were read. */
static uint32_t fx_repair_reads(uint32_t names)
{
    enum { FIRST = 100u, LAST = 179u, DATA = 1000u };   /* the directory goes on past the cache's size */
    struct fx_volume fx;
    uint32_t *fat;
    uint32_t c, i, reads;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return 0u; }
    fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    fat[FX_ROOT_CLUSTER] = FIRST;
    for (c = FIRST; c <= LAST; c++)
        fat[c] = c == LAST ? 0x0FFFFFFFu : c + 1u;
    for (i = 0; i < names; i++)
        fat[DATA + i] = 0x0FFFFFFFu;
    memcpy(fx.disk + (FX_RESERVED + FX_FAT_SECTORS) * 512u, fat, FX_FAT_SECTORS * 512u);
    for (c = FIRST - 1u; c <= LAST; c++) {
        struct fat32_dir_entry *de = (struct fat32_dir_entry *)(fx.disk +
            cluster_to_sector(fx.vol, c < FIRST ? FX_ROOT_CLUSTER : c) * 512u);

        for (i = 0; i < FX_DIR_ENTRIES; i++) {
            memcpy(de[i].name, "E000000 TXT", 11);
            de[i].name[1] = (uint8_t)('0' + c / 100u);
            de[i].name[2] = (uint8_t)('0' + c / 10u % 10u);
            de[i].name[3] = (uint8_t)('0' + c % 10u);
            de[i].name[4] = (uint8_t)('A' + i);
            de[i].attr = FAT32_ATTR_ARCHIVE;
            if (c >= LAST - 1u && i < names) {
                de[i].first_cluster_lo = (uint16_t)(DATA + i);
                de[i].file_size = 512u;
            }
        }
    }
    fx_cold(&fx);
    fx.fail_write_lba = cluster_to_sector(fx.vol, LAST);
    fx.watch_lo = cluster_to_sector(fx.vol, FIRST);
    fx.watch_hi = cluster_to_sector(fx.vol, LAST - 1u);
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "the volume is repaired");
    reads = fx.watch_sectors;
    for (i = 0; i < names; i++)
        TEST_ASSERT_EQ(fx.disk[cluster_to_sector(fx.vol, LAST - 1u) * 512u + i * FX_ENTRY_SIZE], 0xE5u,
                       "each first name went, since the second could not");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "with nothing left to repair");
    fx_close(&fx);
    return reads;
}

/* Each name dropped in place of one that cannot be costs no walk of the directory. */
static void test_fat32_repair_reads_the_directory_once(void)
{
    uint32_t one = fx_repair_reads(1u);

    TEST_ASSERT(one != 0u, "the repair reads the directory");
    TEST_ASSERT_EQ(fx_repair_reads(8u), one, "as often for eight names as for one");
}

/* Write one file with the long name `units` at entry `at` of directory cluster `c`,
 * straight on the disk, as another system might have written it. */
static void fx_plant_long(struct fx_volume *fx, uint32_t c, uint32_t at, const uint16_t *units,
                          uint32_t n, const char *name83)
{
    struct fat32_dir_entry *de = (struct fat32_dir_entry *)
        (fx->disk + (uint64_t)cluster_to_sector(fx->vol, c) * 512u) + at;
    uint32_t slots = (n + 12u) / 13u, k, i;

    memset(de, 0, (slots + 1u) * sizeof(*de));
    for (k = slots; k > 0u; k--, de++) {
        struct fat32_lfn_entry *e = (struct fat32_lfn_entry *)de;
        uint16_t u[13];

        for (i = 0; i < 13u; i++) {
            uint32_t j = (k - 1u) * 13u + i;

            u[i] = j < n ? units[j] : j == n ? 0x0000 : 0xFFFF;
        }
        e->seq = (uint8_t)(k | (k == slots ? LFN_LAST_ENTRY : 0));
        e->attr = FAT32_ATTR_LFN;
        e->checksum = fat32_lfn_checksum((const uint8_t *)name83);
        memcpy(e->name1, u, sizeof(e->name1));
        memcpy(e->name2, u + 5, sizeof(e->name2));
        memcpy(e->name3, u + 11, sizeof(e->name3));
    }
    memcpy(de->name, name83, 11);
    de->attr = FAT32_ATTR_ARCHIVE;
}

/* A file keeps its name in any script: it is written as UTF-16, listed, found in another
 * case, renamed and deleted like any other. */
static void test_fat32_names_in_every_script(void)
{
    static const struct { const char *name, *other_case, *what; } c[] = {
        { "\xC3\xA9t\xC3\xA9.txt", "\xC3\x89T\xC3\x89.TXT", "French" },
        { "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82.txt",
          "\xD0\xBF\xD0\xA0\xD0\x98\xD0\x92\xD0\x95\xD0\xA2.TXT", "Cyrillic" },
        { "\xE5\xAD\x97\xE6\x96\x87.txt", "\xE5\xAD\x97\xE6\x96\x87.TXT", "Chinese" },
        { "\xF0\x9F\x98\x80.txt", "\xF0\x9F\x98\x80.TXT", "an emoji" },
    };
    struct fx_volume fx;
    struct fat32_file root;
    struct fat32_stat_info info;
    uint32_t i, data;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    for (i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, c[i].name), 0, c[i].what);
        data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, c[i].name);
        TEST_ASSERT(data >= 2u, "the new file is found");
        TEST_ASSERT(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, c[i].other_case) != 0,
                    "the same name in another case is taken");
        fx_cold(&fx);
        TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, c[i].name), 1u, "the disk holds it as UTF-16");
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, c[i].other_case), data, "another case finds it");
        TEST_ASSERT(fat32_dir_listing_find(fx.vol, FX_ROOT_CLUSTER, c[i].other_case) != NULL, "so does an open");
        TEST_ASSERT_EQ(fx_listed(&root.node, c[i].name), 1u, "a listing gives the name back");
        TEST_ASSERT_EQ(fat32_stat(fx.vol, c[i].other_case, &info), 0, "stat knows it");
        TEST_ASSERT_EQ(info.first_cluster, data, "as the same file");
        TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, c[i].name, "plain.txt", 0u), 0, "renamed away");
        TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "plain.txt", c[i].name, 0u), 0, "and back");
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, c[i].name), data, "with its data");
        TEST_ASSERT_EQ(fat32_dir_ops.rename(&root.node, c[i].name, c[i].other_case, 0u), 0,
                       "respelled in the other case");
        TEST_ASSERT_EQ(fx_listed(&root.node, c[i].other_case), 1u, "which is the name it now shows");
        TEST_ASSERT_EQ(vfs_unlink_in(&root.node, c[i].name), 0, "deleted");
        TEST_ASSERT(!fx_has_name(fx.vol, c[i].other_case), "and gone");
    }
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "nothing is left behind");
    fx_close(&fx);
}

/* What no long name can hold is refused before anything is written. */
static void test_fat32_unstorable_names_refused(void)
{
    static const char *const bad[] = {
        "\xC3.txt", "\xE5\xAD.txt", "\xC0\xAF.txt", "\xED\xA0\x80.txt", "\xF5\x80\x80\x80.txt", "\xFF",
        "a\xEF\xBF\xBF.txt", "dots.", "space ", "a*b", "a?b", "a:b", "a\"b", "a<b", "a>b", "a|b", "a\\b", "a/b",
        "\x01", "",
    };
    struct fx_volume fx;
    char longest[FAT32_MAX_NAME + 2u];
    uint32_t data, i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "plain.txt");
    data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "plain.txt");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    fx.vol->fsinfo_dirty = 0;                   /* set by every allocation and release */
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        TEST_ASSERT(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, bad[i]) != 0, "a file is refused");
        TEST_ASSERT(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, bad[i]) != 0, "a directory is");
        TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "plain.txt", bad[i], 0u) != 0, "and a rename");
    }
    for (i = 0; i < FAT32_MAX_NAME; i += 2u) {  /* 128 letters of two bytes: 256 bytes */
        longest[i] = '\xD0';
        longest[i + 1u] = '\xB6';
    }
    longest[FAT32_MAX_NAME] = 0;
    TEST_ASSERT(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, longest) != 0,
                "a name no listing could give back is refused");
    TEST_ASSERT(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, longest) != 0, "for a directory too");
    TEST_ASSERT_EQ(fx.vol->fsinfo_dirty, 0, "no cluster is taken for any of them");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "plain.txt"), data, "the file keeps its name");
    longest[FAT32_MAX_NAME - 2u] = 'z';
    longest[FAT32_MAX_NAME - 1u] = 0;
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, longest), 0, "255 bytes are a name");
    TEST_ASSERT(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, longest) != 0u, "which reads back");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "and nothing is left behind");
    fx_close(&fx);
}

/* A long name that is not valid UTF-16 names nothing: the file goes by its 8.3 name, and
 * its slots still go with it. */
static void test_fat32_unusable_long_name_falls_back(void)
{
    static const uint16_t lone[] = { 'a', 0xD83D, 'b' };
    uint16_t wide[86];
    uint32_t i;
    struct fx_volume fx;
    struct fat32_file root;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    fx_plant_long(&fx, FX_ROOT_CLUSTER, 0u, lone, 3u, "BROKEN~1TXT");
    fx_cold(&fx);
    TEST_ASSERT_EQ(fx_listed(&root.node, "broken~1.txt"), 1u, "it is listed by its 8.3 name");
    TEST_ASSERT(fat32_dir_listing_find(fx.vol, FX_ROOT_CLUSTER, "BROKEN~1.TXT") != NULL, "and opens by it");
    TEST_ASSERT_EQ(vfs_unlink_in(&root.node, "broken~1.txt"), 0, "it is deleted");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    TEST_ASSERT_EQ(fx_entry(&fx, FX_ROOT_CLUSTER, 0u)->name[0], (uint8_t)0xE5, "with its long-name slot");
    TEST_ASSERT_EQ(fx_entry(&fx, FX_ROOT_CLUSTER, 1u)->name[0], (uint8_t)0xE5, "and its entry");

    /* 86 Chinese characters are 258 bytes: more than a name here can be. 85 are one. */
    for (i = 0; i < 86u; i++)
        wide[i] = (uint16_t)(0x4E00u + i);
    fx_plant_long(&fx, FX_ROOT_CLUSTER, 0u, wide, 86u, "WIDE~1  TXT");
    fx_plant_long(&fx, FX_ROOT_CLUSTER, 8u, wide, 85u, "FITS~1  TXT");
    fx_cold(&fx);
    TEST_ASSERT_EQ(fx_listed(&root.node, "wide~1.txt"), 1u, "a name too long goes by its 8.3 name");
    TEST_ASSERT_EQ(fx_listed(&root.node, "fits~1.txt"), 0u, "one that fits does not");
    TEST_ASSERT(fat32_dir_listing_find(fx.vol, FX_ROOT_CLUSTER, "fits~1.txt") != NULL, "though it opens by it");
    TEST_ASSERT_EQ(vfs_unlink_in(&root.node, "wide~1.txt"), 0, "the first is deleted");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    for (i = 0; i < 8u; i++)
        TEST_ASSERT_EQ(fx_entry(&fx, FX_ROOT_CLUSTER, i)->name[0], (uint8_t)0xE5, "with every slot of its name");
    fx_close(&fx);
}

/* The 8.3 name made for a name with characters 8.3 has no byte for, and 8.3 names from
 * other systems as they are shown. */
static void test_fat32_short_names_for_every_script(void)
{
    static const struct { const char *name, *sfn; } c[] = {
        { "\xD0\x9F\xD1\x80\xD0\xB8.txt", "___~1   TXT" },
        { "\xE5\xAD\x97.\xE5\xAD\x97", "_~1     _  " },
        { "\xF0\x9F\x98\x80" "abc.TXT", "_ABC~1  TXT" },
        { "a+b=c.txt", "A_B_C~1 TXT" },
        { "A+B", "A_B~1      " },
        { "name.a b c", "NAME~1  ABC" },
    };
    struct fx_volume fx;
    uint8_t sfn[11];
    char shown[FAT32_SFN_STR];
    uint32_t i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    for (i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        TEST_ASSERT_EQ(fat32_generate_sfn(fx.vol, FX_ROOT_CLUSTER, c[i].name, NULL, sfn), 0, "an 8.3 name is made");
        TEST_ASSERT(memcmp(sfn, c[i].sfn, 11) == 0, c[i].sfn);
    }
    fat32_short_name_to_str((const uint8_t *)"\x05" "BC     TXT", shown);
    TEST_ASSERT((uint8_t)shown[0] >= 0x80 && strcmp(shown + strlen(shown) - 6u, "bc.txt") == 0,
                "a first byte of 05 is the character 0xE5 stands for");
    fat32_short_name_to_str((const uint8_t *)"A/B\\C\x01  TXT", shown);
    TEST_ASSERT(strcmp(shown, "a_b_c_.txt") == 0, "a byte no path can carry is an underscore");
    fx_close(&fx);
}

/* 99 files share a base before the next takes a name from a hash of the whole name, and
 * when those are gone too the file is refused with nothing written. */
static void test_fat32_short_names_run_out(void)
{
    static const char name[] = "\xE5\xAD\x97\xE6\x96\x87\xE5\xAD\x97\xE6\x96\x87.txt";
    struct fx_volume fx;
    uint32_t *fat;
    uint32_t n, c, k, same = 0, hashed = 0;
    uint8_t first[11], sfn[11];

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    for (c = 0; c < 8u; c++)
        fat[FX_ROOT_CLUSTER + c] = fat[FX_ROOT_CLUSTER + c + FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR] =
            c < 7u ? FX_ROOT_CLUSTER + c + 1u : 0x0FFFFFFFu;
    fx_cold(&fx);
    for (n = 0; n < 108u; n++) {
        struct fat32_dir_entry *de = (struct fat32_dir_entry *)
            (fx.disk + (uint64_t)cluster_to_sector(fx.vol, FX_ROOT_CLUSTER + n / FX_DIR_ENTRIES) * 512u) +
            n % FX_DIR_ENTRIES;

        if (fat32_generate_sfn(fx.vol, FX_ROOT_CLUSTER, name, NULL, sfn) != 0)
            break;
        if (n == 0u)
            memcpy(first, sfn, 11);
        same += n < 99u && memcmp(sfn, "___", 3) == 0;
        if (n >= 99u) {
            for (k = 2u; k < 6u; k++)
                if (!((sfn[k] >= '0' && sfn[k] <= '9') || (sfn[k] >= 'A' && sfn[k] <= 'F')))
                    break;
            hashed += k == 6u && sfn[0] == '_' && sfn[1] == '_' && sfn[6] == '~' && sfn[7] == '1' + n - 99u;
        }
        memcpy(de->name, sfn, 11);
        de->attr = FAT32_ATTR_ARCHIVE;
        fx_cold(&fx);
    }
    TEST_ASSERT_EQ(n, 108u, "108 files get an 8.3 name each");
    TEST_ASSERT(memcmp(first, "____~1  TXT", 11) == 0, "the first from the start of the name");
    TEST_ASSERT_EQ(same, 99u, "99 share the start of the name");
    TEST_ASSERT_EQ(hashed, 9u, "nine carry its hash");
    fx.vol->fsinfo_dirty = 0;
    TEST_ASSERT(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, name) != 0, "then a file is refused");
    TEST_ASSERT(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, name) != 0, "and a directory");
    TEST_ASSERT_EQ(fx.vol->fsinfo_dirty, 0, "with no cluster taken");
    fx_close(&fx);
}

/* A new file's 8.3 name is never the long name of another file, which would hide it. */
static void test_fat32_short_name_avoids_long_names(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc loc;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "foo~1.txt"), 0, "a file named like an 8.3 name");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "foo.txt"), 0, "a file that would take it");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "foo.txt", &loc), 1, "is created");
    TEST_ASSERT(memcmp(loc.de.name, "FOO~2   TXT", 11) == 0, "with the next 8.3 name");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "FOO~2.TXT"), fx_first_cluster(&loc), "it opens by");
    fx_close(&fx);
}

/* A file opens by its 8.3 name too. In a directory longer than one window the entry that
 * goes by a name wins over one whose 8.3 name it is, whichever is read first, and a
 * missing 8.3 name costs no further walk of the directory. */
static void test_fat32_open_by_short_name(void)
{
    static const uint16_t other[] = { 'o', 't', 'h', 'e', 'r' }, twin[] = { 't', 'w', 'i', 'n', '~', '1' };
    static const uint16_t upper[] = { 0x0416, 'x' }, lower[] = { 0x0436, 'x' };
    struct fx_volume fx;
    const uint32_t dir = 3u, per = 128u;
    struct fat32_file *a, *b;
    uint32_t i;
    uint64_t tried;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "example.txt"), 0, "a long name");
    a = fat32_dir_listing_find(fx.vol, FX_ROOT_CLUSTER, "example.txt");
    TEST_ASSERT(a != NULL && fat32_dir_listing_find(fx.vol, FX_ROOT_CLUSTER, "EXAMPL~1.TXT") == a,
                "both names open one file");
    fx_close(&fx);

    TEST_ASSERT_EQ(fx_open_sized(&fx, 16384u, 8u), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_build_long_dir(&fx, dir, 6u);
    fx_plant_long(&fx, dir, 10u, other, 5u, "TWIN~1     ");         /* 8.3 name twin~1, read first */
    fx_plant_long(&fx, dir + 4u, 20u, twin, 6u, "SECOND~1   ");     /* goes by twin~1 */
    fx_plant_long(&fx, dir + 1u, 30u, upper, 2u, "FIRST~1    ");    /* one name in two cases */
    fx_plant_long(&fx, dir + 3u, 30u, lower, 2u, "LATER~1    ");
    a = fat32_dir_listing_find(fx.vol, dir, "TWIN~1");
    TEST_ASSERT(a && memcmp(a->sfn, "SECOND~1   ", 11) == 0, "the file that goes by the name opens");
    TEST_ASSERT(a && a->dirent_cluster == dir + 4u, "from its window");
    b = fat32_dir_listing_find(fx.vol, dir, "SECOND~1");
    TEST_ASSERT(b && memcmp(b->sfn, "SECOND~1   ", 11) == 0, "and by its own 8.3 name");
    a = fat32_dir_listing_find(fx.vol, dir, "E0000400.DAT");        /* list the window of the later twin */
    TEST_ASSERT(a != NULL, "a name in the fourth window");
    a = fat32_dir_listing_find(fx.vol, dir, "\xD0\xB6x");
    TEST_ASSERT(a && memcmp(a->sfn, "FIRST~1    ", 11) == 0, "the first in the directory wins, not the listed one");
    TEST_ASSERT(fat32_dir_listing_find(fx.vol, dir, "E0000767.DAT") != NULL, "the last name");
    fx_cold(&fx);
    TEST_ASSERT(fat32_dir_listing_find(fx.vol, dir, "E0000000.DAT") != NULL, "its first part is listed");
    fat32_dir_index_release(fx.vol);
    tried = kmalloc_fail_injections_triggered();
    kmalloc_fail_next();                        /* no memory for the index of the directory */
    a = fat32_dir_listing_find(fx.vol, dir, "SECOND~1");
    kmalloc_fail_countdown_clear();
    TEST_ASSERT(a && memcmp(a->sfn, "SECOND~1   ", 11) == 0, "found without an index too");
    TEST_ASSERT(kmalloc_fail_injections_triggered() > tried, "which had no memory");
    TEST_ASSERT(fat32_dir_listing_find(fx.vol, dir, "E0000767.DAT") != NULL, "and the index is made again");
    fx.watch_lo = cluster_to_sector(fx.vol, dir);
    fx.watch_hi = cluster_to_sector(fx.vol, dir + 6u);
    fx.watch_sectors = 0;
    for (i = 0; i < 20u; i++)
        TEST_ASSERT(fat32_dir_listing_find(fx.vol, dir, "MISSIN~1.TXT") == NULL, "a missing 8.3 name");
    TEST_ASSERT(fx.watch_sectors <= per / 16u, "reads no window of it");
    fx_close(&fx);
}

/* An entry on the fixture's disk, to damage. */
static struct fat32_dir_entry *fx_raw(struct fx_volume *fx, uint32_t cluster, uint32_t i)
{
    return (struct fat32_dir_entry *)fx_entry(fx, cluster, i);
}

/* Two files a damaged disk gives one 8.3 name are still two files: each opens by its long
 * name as itself, and a truncate, a write or a delete of one leaves the other's entry and
 * chain as they were. */
static void test_fat32_twin_short_names_are_two_files(void)
{
    static const uint16_t one[] = { 'f', 'i', 'r', 's', 't' }, two[] = { 's', 'e', 'c', 'o', 'n', 'd' };
    struct fx_volume fx;
    struct fat32_file root;
    struct fat32_dir_entry before;
    struct vfs_node *a, *b;
    uint8_t byte = 7u;
    uint32_t i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    fx_plant_long(&fx, FX_ROOT_CLUSTER, 0u, one, 5u, "SAME~1     ");
    fx_plant_long(&fx, FX_ROOT_CLUSTER, 2u, two, 6u, "SAME~1     ");
    for (i = 0; i < 2u; i++) {
        struct fat32_dir_entry *de = fx_raw(&fx, FX_ROOT_CLUSTER, 1u + 2u * i);

        de->first_cluster_lo = (uint16_t)(20u + 10u * i);
        de->file_size = 1024u;
    }
    fx_cold(&fx);
    for (i = 20u; i <= 30u; i += 10u) {
        fat32_set_fat_entry(fx.vol, i, i + 1u);
        fat32_set_fat_entry(fx.vol, i + 1u, FAT32_EOC);
    }
    fx_cold(&fx);
    memcpy(&before, fx_entry(&fx, FX_ROOT_CLUSTER, 1u), sizeof(before));
    a = fat32_dir_ops.finddir(&root.node, "first");
    b = fat32_dir_ops.finddir(&root.node, "second");
    TEST_ASSERT(a && b && a != b, "each name opens a file");
    if (!a || !b) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(((struct fat32_file *)a->fs_data)->first_cluster, 20u, "the first its own");
    TEST_ASSERT_EQ(((struct fat32_file *)b->fs_data)->first_cluster, 30u, "the second its own");
    TEST_ASSERT_EQ(fat32_file_ops.truncate(b, 100u), 0, "the second is cut");
    TEST_ASSERT_EQ(fat32_file_ops.write(b, 100u, 1u, &byte), 1, "and written");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    TEST_ASSERT(memcmp(&before, fx_entry(&fx, FX_ROOT_CLUSTER, 1u), sizeof(before)) == 0,
                "the first file's entry is untouched");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, 20u), 21u, "its chain is whole");
    TEST_ASSERT_EQ(fx_entry(&fx, FX_ROOT_CLUSTER, 3u)->file_size, 101u,
                   "the second has its new size");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, 31u), 0u, "and gave its tail back");
    TEST_ASSERT_EQ(fat32_truncate(fx.vol, FX_ROOT_CLUSTER, "second", 50u), 0, "a truncate by name");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    TEST_ASSERT_EQ(fx_entry(&fx, FX_ROOT_CLUSTER, 3u)->file_size, 50u,
                   "cuts the file of that name");
    TEST_ASSERT_EQ(vfs_unlink_in(&root.node, "second"), 0, "the second is deleted");
    TEST_ASSERT_EQ(((struct fat32_file *)a->fs_data)->sfn[0], (uint8_t)'S', "the first keeps its open file");
    TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "first") == a, "and opens as before");
    fx_close(&fx);
}

/* A short entry no writer makes is a file like any other: it is listed, opens by the name
 * shown and is deleted by it. Only the two names "." and ".." are not files. */
static void test_fat32_odd_short_entries_are_files(void)
{
    static const struct { const char *raw, *shown; } c[] = {
        { ".HID    TXT", ".hid.txt" }, { "           ", "_" }, { ". .        ", ". ." }, { "...        ", "..." },
    };
    struct fx_volume fx;
    struct fat32_file root;
    uint32_t i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    for (i = 0; i < 4u; i++) {
        memcpy(fx_raw(&fx, FX_ROOT_CLUSTER, i)->name, c[i].raw, 11);
        fx_raw(&fx, FX_ROOT_CLUSTER, i)->attr = FAT32_ATTR_ARCHIVE;
    }
    fx_cold(&fx);
    for (i = 0; i < 4u; i++) {
        struct fat32_dirent_loc loc;

        TEST_ASSERT_EQ(fx_listed(&root.node, c[i].shown), 1u, c[i].shown);
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, c[i].shown, &loc), 1, "it is found");
        TEST_ASSERT_EQ(loc.byte_offset, i * 32u, "as itself");
    }
    for (i = 0; i < 4u; i++)
        TEST_ASSERT_EQ(vfs_unlink_in(&root.node, c[i].shown), 0, "it is deleted");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "with nothing left behind");
    fx_close(&fx);
}

/* Long-name slots with "." and ".." between them and a short entry name nothing. A repair
 * that drops that entry takes none of what is in front of it. */
static void test_fat32_dot_entries_break_a_run(void)
{
    static const uint16_t units[] = { 'l', 'o', 'n', 'g' };
    struct fx_volume fx;
    struct fat32_file dir;
    struct fat32_dir_entry *de, dots[2];
    uint32_t c;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "DIR"), 0, "a directory");
    c = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "DIR");
    fat32_set_fat_entry(fx.vol, 40u, FAT32_EOC);
    fx_cold(&fx);
    de = fx_raw(&fx, c, 0u);
    memcpy(dots, de, sizeof(dots));
    memset(de, 0, 2u * sizeof(*de));
    memcpy(de[0].name, "OWNER   TXT", 11);          /* the cluster's first owner */
    de[0].attr = FAT32_ATTR_ARCHIVE;
    de[0].first_cluster_lo = 40u;
    de[0].file_size = 1u;
    fx_plant_long(&fx, c, 1u, units, 4u, "CLAIM~1 TXT");
    de[4] = de[2];
    de[4].first_cluster_lo = 40u;
    de[4].file_size = 1u;
    memcpy(&de[2], dots, sizeof(dots));
    fx_cold(&fx);
    fx_root_dir(&fx, &dir);
    dir.first_cluster = c;
    TEST_ASSERT_EQ(fx_listed(&dir.node, "claim~1.txt"), 1u, "the entry is listed by its 8.3 name");
    TEST_ASSERT_EQ(fx_listed(&dir.node, "long"), 0u, "not by the slots before the dots");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, c, "long"), 0u, "nor found by them");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "the second owner of the cluster is dropped");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    TEST_ASSERT_EQ(de[4].name[0], (uint8_t)0xE5, "by its short entry");
    TEST_ASSERT(memcmp(&de[2], dots, sizeof(dots)) == 0, "and the dot entries are as they were");
    fx_close(&fx);
}

/* Two files whose names differ only in case, as another system can leave them. A name
 * taken from a listing deletes the entry it was read from or nothing, and neither file is
 * respelled into the name the other already goes by. */
static void test_fat32_names_in_two_cases(void)
{
    static const uint16_t upper[] = { 0x0416, 'x' }, lower[] = { 0x0436, 'x' };
    static const uint16_t other[] = { 'P', '_', '2', '0', '2', '6', '0', '1', '0', '1', '0', '0', '0', '0', '0', '0',
                                      '.', 'J', 'S', 'O', 'N' };
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    uint16_t report[21];
    char letter = 0, d, path[] = "Z:\\";
    uint32_t i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    fx_plant_long(&fx, FX_ROOT_CLUSTER, 0u, upper, 2u, "FIRST~1    ");
    fx_plant_long(&fx, FX_ROOT_CLUSTER, 2u, lower, 2u, "LATER~1    ");
    fx_cold(&fx);
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "FIRST~1", "\xD0\xB6x", 0u) != 0,
                "the first is not given the other's name");
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "FIRST~1", "\xD0\xB6x", 1u) != 0,
                "nor with leave to replace");
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "LATER~1", "\xD0\x96x", 0u) != 0, "nor the other way");
    TEST_ASSERT_EQ(fx_listed(&root.node, "\xD0\x96x"), 1u, "both keep their names");
    TEST_ASSERT_EQ(fx_listed(&root.node, "\xD0\xB6x"), 1u, "as listed");
    TEST_ASSERT(vfs_unlink_listed(&root.node, "\xD0\xB6x") != 0, "the second's name opens the first: not deleted");
    TEST_ASSERT_EQ(fx_listed(&root.node, "\xD0\x96x"), 1u, "so the first stays");
    TEST_ASSERT_EQ(vfs_unlink_listed(&root.node, "\xD0\x96x"), 0, "the first goes by its name");
    TEST_ASSERT_EQ(fat32_dir_ops.rename(&root.node, "LATER~1", "\xD0\x96X", 0u), 0,
                   "alone, the second takes any case of it");
    TEST_ASSERT_EQ(vfs_unlink_listed(&root.node, "\xD0\x96X"), 0, "and is deleted by it");

    /* The report clean-up counts "p_....json" and must not delete "P_....JSON" for it. */
    for (i = 0; i < 21u; i++)
        report[i] = (uint16_t)(other[i] >= 'A' && other[i] <= 'Z' ? other[i] + 32u : other[i]);
    fx_plant_long(&fx, FX_ROOT_CLUSTER, 0u, other, 21u, "KEEP~1  JSO");
    fx_plant_long(&fx, FX_ROOT_CLUSTER, 3u, report, 21u, "REPORT~1JSO");
    fx_cold(&fx);
    drv.name = "test-fat32-cases";
    drv.ops = &fat32_dir_ops;
    for (d = 'Z'; d > 'C' && !letter; d--)
        if (vfs_mount(d, &drv, &root.node) == 0)
            letter = d;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        fx_close(&fx);
        return;
    }
    path[0] = letter;
    TEST_ASSERT_EQ(wer_prune_reports(path, 0u), 0u, "a report another file hides is left");
    TEST_ASSERT_EQ(fx_listed(&root.node, "P_20260101000000.JSON"), 1u, "and that file is not deleted for it");
    TEST_ASSERT_EQ(vfs_unlink_in(&root.node, "P_20260101000000.JSON"), 0, "with it gone");
    TEST_ASSERT_EQ(wer_prune_reports(path, 0u), 1u, "the report goes");
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* A handle is its own file: opened by its 8.3 name, the second of two names that differ
 * only in case takes its attributes, times, new name and deletion itself. */
static void test_fat32_open_file_is_its_own_entry(void)
{
    static const uint16_t upper[] = { 0x0416, 'x' }, lower[] = { 0x0436, 'x' };
    struct fx_volume fx;
    struct fat32_file root;
    struct fat32_dir_entry before;
    struct vfs_node *b;
    filetime_t when = { 1000000u };

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    fx_plant_long(&fx, FX_ROOT_CLUSTER, 0u, upper, 2u, "FIRST~1    ");
    fx_plant_long(&fx, FX_ROOT_CLUSTER, 2u, lower, 2u, "LATER~1    ");
    fx_cold(&fx);
    memcpy(&before, fx_entry(&fx, FX_ROOT_CLUSTER, 1u), sizeof(before));
    b = fat32_dir_ops.finddir(&root.node, "LATER~1");
    TEST_ASSERT(b != NULL, "the second opens by its 8.3 name");
    if (!b) { fx_close(&fx); return; }
    b->ref_count = 1u;
    TEST_ASSERT_EQ(fat32_file_ops.set_attr(b, FAT32_ATTR_HIDDEN), 0, "its attributes");
    TEST_ASSERT_EQ(fat32_file_ops.set_times(b, NULL, &when, NULL), 0, "and times are set");
    TEST_ASSERT(fx_entry(&fx, FX_ROOT_CLUSTER, 3u)->attr & FAT32_ATTR_HIDDEN, "on its entry");
    TEST_ASSERT(fx_entry(&fx, FX_ROOT_CLUSTER, 3u)->modify_date != 0, "both of them");
    TEST_ASSERT_EQ(fat32_file_ops.rename_open(b, "Renamed file", 0u), 0, "it is renamed");
    TEST_ASSERT(strcmp(b->name, "Renamed file") == 0, "and goes by the new name");
    TEST_ASSERT_EQ(fx_listed(&root.node, "Renamed file"), 1u, "in its directory");
    TEST_ASSERT_EQ(fx_listed(&root.node, "\xD0\x96x"), 1u, "beside the first");
    TEST_ASSERT_EQ(fat32_file_ops.rename_open(b, "\xD0\x96x", 0u), -1, "not over the first");
    b->delete_on_close = 1;
    TEST_ASSERT_EQ(vfs_close(b), 0, "its last close deletes it");
    TEST_ASSERT_EQ(fx_listed(&root.node, "Renamed file"), 0u, "it is gone");

    fx_plant_long(&fx, FX_ROOT_CLUSTER, 2u, lower, 2u, "LATER~1    ");
    fx_cold(&fx);
    b = fat32_dir_ops.finddir(&root.node, "LATER~1");
    TEST_ASSERT(b != NULL, "such a file again");
    if (!b) { fx_close(&fx); return; }
    b->ref_count = 1u;
    b->delete_on_close = 1;
    TEST_ASSERT_EQ(vfs_close(b), 0, "is deleted while another answers to its name");
    TEST_ASSERT_EQ(fx_listed(&root.node, "\xD0\xB6x"), 0u, "itself");
    TEST_ASSERT(memcmp(&before, fx_entry(&fx, FX_ROOT_CLUSTER, 1u), sizeof(before)) == 0,
                "the first file's entry never changed");
    fx_close(&fx);
}

/* An entry that names the root or its own directory as its data, as a damaged disk can hold:
 * nothing opens, changes or deletes it, so the directory keeps its clusters. */
static void test_fat32_entry_naming_its_directory_is_refused(void)
{
    static const char *const names[] = { "rootfile.bin", "rootdir", "selffile.bin", "selfdir" };
    const uint32_t dir = 20u;
    struct fx_volume fx;
    struct fat32_file parent;
    uint32_t i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fat32_set_fat_entry(fx.vol, dir, FAT32_EOC);
    fx_root_dir(&fx, &parent);
    parent.first_cluster = dir;
    for (i = 0; i < 4u; i++) {
        struct fat32_dir_entry *de = fx_raw(&fx, dir, i);

        memcpy(de->name, i == 0 ? "ROOTFILEBIN" : i == 1u ? "ROOTDIR    " : i == 2u ? "SELFFILEBIN" : "SELFDIR    ",
               11);
        de->attr = (i & 1u) ? FAT32_ATTR_DIRECTORY : FAT32_ATTR_ARCHIVE;
        de->first_cluster_lo = (uint16_t)(i < 2u ? FX_ROOT_CLUSTER : dir);
        de->file_size = (i & 1u) ? 0u : 512u;
    }
    fx_cold(&fx);
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, dir, "new.txt"), 0, "the directory itself works");
    for (i = 0; i < 4u; i++) {
        fx_cold(&fx);
        fx.vol->needs_repair = 0;
        TEST_ASSERT(fat32_dir_ops.finddir(&parent.node, names[i]) == NULL, names[i]);
        TEST_ASSERT_EQ(fx.vol->needs_repair, 1, "does not open, and a repair is due");
        TEST_ASSERT(fat32_dir_ops.unlink(&parent.node, names[i]) != 0, "is not deleted");
        TEST_ASSERT(fat32_dir_ops.rmdir(&parent.node, names[i]) != 0, "nor removed");
        TEST_ASSERT(fat32_truncate(fx.vol, dir, names[i], 0u) != 0, "nor emptied");
        TEST_ASSERT(fat32_dir_ops.rename(&parent.node, names[i], "other", 0u) != 0, "nor renamed");
        TEST_ASSERT(fat32_dir_ops.rename(&parent.node, "new.txt", names[i], VFS_RENAME_REPLACE_EXISTING) != 0,
                    "nor replaced");
    }
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, FX_ROOT_CLUSTER) >= FAT32_EOC, "the root keeps its cluster");
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, dir) >= FAT32_EOC, "and the directory its own");
    TEST_ASSERT_EQ(fx_listed(&parent.node, "new.txt"), 1u, "with its files");
    fx_close(&fx);
}

/* An open file that replaces another goes by the name that one's entry keeps, whichever way
 * the caller spelled it, so a path and a listing agree while it is open. */
static void test_fat32_replacing_file_takes_the_kept_name(void)
{
    static const uint16_t kept[] = { 'K', 'e', 'p', 't', ' ', 'n', 'a', 'm', 'e' };
    static const char *const spelled[] = { "KEPTNA~1", "kEPT NAME" };
    uint32_t i;

    for (i = 0; i < 2u; i++) {
        struct fx_volume fx;
        struct fat32_file root;
        struct vfs_node *src;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_root_dir(&fx, &root);
        fx_plant_long(&fx, FX_ROOT_CLUSTER, 0u, kept, 9u, "KEPTNA~1   ");
        fx_cold(&fx);
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "new.txt"), 0, "a new file");
        src = fat32_dir_ops.finddir(&root.node, "new.txt");
        TEST_ASSERT(src != NULL, "opens");
        if (!src) { fx_close(&fx); return; }
        src->ref_count = 1u;
        TEST_ASSERT_EQ(fat32_file_ops.rename_open(src, spelled[i], VFS_RENAME_REPLACE_EXISTING), 0, spelled[i]);
        TEST_ASSERT(strcmp(src->name, "Kept name") == 0, "goes by the kept name");
        TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "Kept name") == src, "which opens it");
        TEST_ASSERT_EQ(fx_listed(&root.node, "Kept name"), 1u, "and is listed");
        TEST_ASSERT_EQ(fx_listed(&root.node, "new.txt"), 0u, "the old one is gone");
        TEST_ASSERT_EQ(vfs_close(src), 0, "closed");
        fx_close(&fx);
    }
}

/* The serial log cap deletes the log it chose, or nothing: never another file that the
 * name opens, which a disk written elsewhere can list beside it. */
static void test_fat32_serial_cap_deletes_the_log_it_chose(void)
{
    static const char *const names[] = { "serial_25010101.log", "Serial_25010101.log", "Serial_25010207.log",
                                         "Serial_25010209.log" };   /* the last a directory */
    struct fx_volume fx;
    struct fat32_file root;
    uint16_t units[19];
    char short83[] = "SERIAL~1LOG";
    uint32_t i, k;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    for (i = 0; i < 4u; i++) {
        for (k = 0; k < 19u; k++)
            units[k] = (uint16_t)names[i][k];
        short83[7] = (char)('1' + i);
        fx_plant_long(&fx, FX_ROOT_CLUSTER, i * 3u, units, 19u, short83);
    }
    fx_raw(&fx, FX_ROOT_CLUSTER, 11u)->attr = FAT32_ATTR_DIRECTORY;
    fx_cold(&fx);
    TEST_ASSERT_EQ(klog_serial_scan(&root.node, 25u, 1u, 2u, 3u), 9u, "two logs: under the cap, the day's last number");
    for (i = 0; i < 4u; i++)
        TEST_ASSERT_EQ(fx_listed(&root.node, names[i]), 1u, names[i]);
    TEST_ASSERT_EQ(klog_serial_scan(&root.node, 25u, 1u, 2u, 2u), 9u, "at the cap");
    TEST_ASSERT_EQ(fx_listed(&root.node, names[0]), 1u, "the file that is no log of ours stays");
    TEST_ASSERT_EQ(fat32_dir_ops.unlink(&root.node, names[0]), 0, "with it gone");
    TEST_ASSERT_EQ(klog_serial_scan(&root.node, 25u, 1u, 3u, 3u), 0u, "a day with no log");
    TEST_ASSERT_EQ(fx_listed(&root.node, names[1]), 1u, "a directory does not count toward the cap");
    TEST_ASSERT_EQ(klog_serial_scan(&root.node, 25u, 1u, 3u, 2u), 0u, "at the cap again");
    TEST_ASSERT_EQ(fx_listed(&root.node, names[1]), 0u, "the oldest is deleted");
    TEST_ASSERT_EQ(fx_listed(&root.node, names[2]), 1u, "the newer one is kept");
    fx_close(&fx);
}

/* Mount the fixture's `root` under a free letter for the path tests: the letter, or 0. */
static char fx_mount(struct fat32_file *root)
{
    static struct vfs_fs_driver drv;
    char d;

    drv.name = "test-fat32";
    drv.ops = &fat32_dir_ops;
    for (d = 'Z'; d > 'C'; d--)
        if (vfs_mount(d, &drv, &root->node) == 0)
            return d;
    return 0;
}

/* A replace whose directory read fails, at whichever read, loses neither long name, with
 * the source open and the cache full, or nearly, of unwritten sectors: no walk of the directory
 * comes between the last read of the destination's sector and the source's removal. */
static void fx_replace_reads_before_it_removes(uint32_t spare)
{
    static const uint16_t from[] = { 'N', 'e', 'w', ' ', 'n', 'a', 'm', 'e' };
    static const uint16_t to[] = { 'O', 'l', 'd', ' ', 'n', 'a', 'm', 'e' };
    const uint32_t links = 8u, last = FX_ROOT_CLUSTER + 7u * FAT32_ENTRIES_PER_SECTOR;
    uint32_t skip, i, c, refused = 0, done = 0;

    for (skip = 0; skip < 12u && !done; skip++) {
        struct fx_volume fx;
        struct fat32_file root;
        struct vfs_node *src;
        uint32_t *fat;
        uint8_t fill[512];

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_root_dir(&fx, &root);
        fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
        for (i = 0; i < links; i++) {               /* each link in a FAT sector of its own */
            c = FX_ROOT_CLUSTER + i * FAT32_ENTRIES_PER_SECTOR;
            fx_build_long_dir(&fx, c, 1u);
            fat[c] = i + 1u < links ? c + FAT32_ENTRIES_PER_SECTOR : 0x0FFFFFFFu;
            fat[FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR + c] = fat[c];
        }
        fx_plant_long(&fx, FX_ROOT_CLUSTER, 0u, from, 8u, "NEWNAM~1   ");
        fx_plant_long(&fx, last, 0u, to, 8u, "OLDNAM~1   ");
        fx_cold(&fx);
        src = fat32_dir_ops.finddir(&root.node, "New name");
        TEST_ASSERT(src != NULL, "the source opens");
        if (!src) { fx_close(&fx); return; }
        src->ref_count = 1u;
        fx_cold(&fx);
        fat32_dir_index_release(fx.vol);
        memset(fill, 0, sizeof(fill));
        for (i = 0; i < SCACHE_SLOTS - spare; i++)  /* free sectors, kept in the cache */
            TEST_ASSERT_EQ(fat32_write_sector(fx.vol, cluster_to_sector(fx.vol, 3000u + i), fill), 0, "cached");

        fx.fail_read_lba = cluster_to_sector(fx.vol, last);
        fx.fail_read_skip = skip;
        done = fat32_file_ops.rename_open(src, "Old name", VFS_RENAME_REPLACE_EXISTING) == 0;
        refused += !done;
        fx.fail_read_lba = FX_NO_FAULT;
        fx.fail_read_skip = 0u;
        fx_cold(&fx);
        TEST_ASSERT_EQ(fx_listed(&root.node, "New name"), !done, "the source is there unless it replaced");
        TEST_ASSERT_EQ(fx_listed(&root.node, "Old name"), 1u, "and the destination is");
        src->ref_count = 0;
        fx_close(&fx);
    }
    TEST_ASSERT(refused != 0, "a failed read refuses the replace");
    TEST_ASSERT(done, "and past the last one it completes");
}

static void test_fat32_replace_reads_before_it_removes(void)
{
    fx_replace_reads_before_it_removes(4u);
    fx_replace_reads_before_it_removes(0u);
}

/* The sector read last outlives the next ones in a full cache, also when the access
 * counter wraps in between. */
static void test_fat32_cache_age_survives_the_wrap(void)
{
    uint32_t before, i, kept, at;
    uint8_t buf[512];

    for (before = 0; before < 4u; before++) {
        struct fx_volume fx;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        at = cluster_to_sector(fx.vol, 100u);
        fx.vol->cache_access = ~(uint32_t)0 - SCACHE_SLOTS - before;
        for (i = 0; i < SCACHE_SLOTS + 8u; i++)
            TEST_ASSERT_EQ(fat32_read_sector(fx.vol, at + i, buf), 0, "read");
        kept = fx.reads;
        for (i = 8u; i < SCACHE_SLOTS + 8u; i++)
            TEST_ASSERT_EQ(fat32_read_sector(fx.vol, at + i, buf), 0, "read again");
        TEST_ASSERT_EQ(fx.reads, kept, "the sectors read last are the ones kept");
        fx_close(&fx);
    }
}

/* A name or a path too long for the VFS is refused or walked whole, never cut to fit: cut, it
 * is the name of another file, which the open would empty, or another directory. */
static void test_fat32_long_paths_are_never_cut(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;
    struct vfs_stat st;
    char letter, *path, *other;
    uint32_t seps, i;
    uint32_t reads;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    path = (char *)kmalloc(2048u);
    fx_root_dir(&fx, &root);
    letter = path ? fx_mount(&root) : 0;
    if (!path || !letter) {
        TEST_SKIP("no memory or no free drive letter");
        kfree(path);
        fx_close(&fx);
        return;
    }
    other = path + 1024;
    memcpy(path, "Z:\\", 4);
    path[0] = letter;
    memset(path + 3, 'n', 256u);
    path[3 + 255] = 0;                          /* 255 bytes: the longest name */
    n = vfs_open(path, VFS_O_WRITE | VFS_O_CREATE);
    TEST_ASSERT(n != NULL, "the longest name is made");
    if (n) {
        TEST_ASSERT_EQ(vfs_write(n, 0, 4u, (const uint8_t *)"kept"), 4, "and holds data");
        vfs_close(n);
    }
    path[3 + 255] = 'n';
    path[3 + 256] = 0;
    TEST_ASSERT(vfs_open(path, VFS_O_WRITE | VFS_O_TRUNC) == NULL, "one byte more opens nothing");
    TEST_ASSERT(vfs_open(path, VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC) == NULL, "and makes nothing");
    TEST_ASSERT(vfs_stat(path, &st) != 0, "nor has it a size");
    TEST_ASSERT(vfs_unlink(path) != 0, "nor is it deleted");
    path[3 + 255] = 0;
    TEST_ASSERT_EQ(vfs_stat(path, &st), 0, "the file of 255 bytes is there");
    TEST_ASSERT_EQ(st.size, 4u, "with its data");
    TEST_ASSERT_EQ(vfs_unlink(path), 0, "and goes by its own name");

    TEST_ASSERT_EQ(vfs_create(path, VFS_DIRECTORY), 0, "a directory of the longest name");
    memcpy(path + 3 + 255, "n\\F.TXT", 8);
    TEST_ASSERT(vfs_create(path, VFS_FILE) != 0, "is not the parent of a path with a longer one");

    path[3] = 0;
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "Sub", VFS_DIRECTORY), 0, "a directory Sub");
    memcpy(path + 3, "Sub\\", 4);
    memset(path + 7, 'n', 256u);
    path[7 + 256] = 0;
    fx_cold(&fx);
    reads = fx.reads;
    TEST_ASSERT(vfs_open(path, VFS_O_WRITE | VFS_O_CREATE) == NULL, "too long a name is not made in it");
    memcpy(other, path, 3);
    memcpy(other + 3, "Sub\\A.TXT", 10);
    TEST_ASSERT(vfs_rename(path, other) != 0, "nor renamed");
    TEST_ASSERT(vfs_rename(other, path) != 0, "nor given to a file");
    TEST_ASSERT_EQ(fx.reads, reads, "and no directory is read to find that out");
    /* U+0250 is two bytes and its capital, U+2C6F, three: a spelling too long to open a file
     * by does not delete or rename it either. */
    for (i = 0; i < 100u; i++) {
        memcpy(path + 3 + 2u * i, "\xC9\x90", 2);
        memcpy(other + 3 + 3u * i, "\xE2\xB1\xAF", 3);
    }
    memcpy(other, path, 3);
    path[3 + 200] = 0;
    other[3 + 300] = 0;
    TEST_ASSERT_EQ(vfs_create(path, VFS_FILE), 0, "a file of 200 bytes");
    TEST_ASSERT(vfs_stat(other, &st) != 0, "is not there by 300 bytes of capitals");
    TEST_ASSERT(vfs_create(other, VFS_FILE) != 0, "nor made by them");
    TEST_ASSERT(vfs_rename(other, path) != 0, "nor renamed");
    TEST_ASSERT(vfs_rename(path, other) != 0, "nor takes them as its name");
    TEST_ASSERT(vfs_unlink(other) != 0, "nor deleted");
    TEST_ASSERT(vfs_unlink_in(&root.node, other + 3) != 0, "nor deleted from its directory");
    TEST_ASSERT(fat32_dir_ops.finddir(&root.node, other + 3) == NULL, "nor found by the driver itself");
    TEST_ASSERT(fat32_dir_ops.rename(&root.node, other + 3, "B.TXT", 0) != 0, "nor renamed by it");
    TEST_ASSERT(fat32_dir_ops.unlink(&root.node, other + 3) != 0, "nor deleted by it");
    TEST_ASSERT_EQ(vfs_stat(path, &st), 0, "and is still there");

    /* A path whose directory part ends past the 511th byte, by separators alone. */
    for (seps = 505u; seps < 600u; seps += 47u) {
        memset(path + 2, '\\', seps);
        memcpy(path + 2 + seps, "Sub\\A.TXT", 10);
        memcpy(other, path, 2u + seps);
        memcpy(other + 2 + seps, "Sub\\B.TXT", 10);
        TEST_ASSERT_EQ(vfs_create(path, VFS_FILE), 0, "a file made by a long path");
        TEST_ASSERT_EQ(fx_listed(&root.node, "A.TXT"), 0u, "is not in another directory");
        TEST_ASSERT_EQ(vfs_rename(path, other), 0, "it is renamed by one");
        TEST_ASSERT(vfs_stat(path, &st) != 0 && vfs_stat(other, &st) == 0, "in its place");
        TEST_ASSERT_EQ(vfs_unlink(other), 0, "and deleted by one");
        TEST_ASSERT(vfs_stat(other, &st) != 0, "itself");
    }

    /* The kernel's fold, like the one Windows uses, is by UTF-16 unit: letters past U+FFFF
     * (here Deseret) keep their case. */
    for (i = 0; i < 2u; i++) {
        static const char *const deseret[] = { "\xF0\x90\x90\x80.TXT", "\xF0\x90\x90\xA8.TXT" };

        TEST_ASSERT(fat32_dir_ops.finddir(&root.node, deseret[i]) == NULL, "a letter past U+FFFF in one case");
        TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, deseret[i], VFS_FILE), 0, "is a name of its own");
    }
    (void)vfs_unmount(letter);
    kfree(path);
    fx_close(&fx);
}

/* A clean-up of "Boot" never works in a directory that only has that as its 8.3 name. */
static void test_fat32_clean_up_wants_the_directory_by_name(void)
{
    static const uint16_t photos[] = { 'P', 'h', 'o', 't', 'o', 's' };
    const uint32_t dir = 20u;
    struct fx_volume fx;
    struct fat32_file root, inside;
    struct vfs_node *n;
    char letter, path[] = "Z:\\Boot", shown[] = "Z:\\pHOTOS\\";
    uint64_t built;
    char logs[] = "Z:\\Logs", serial[] = "Z:\\Logs\\Serial";

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fat32_set_fat_entry(fx.vol, dir, FAT32_EOC);
    fx_root_dir(&fx, &root);
    fx_root_dir(&fx, &inside);
    inside.first_cluster = dir;
    fx_plant_long(&fx, FX_ROOT_CLUSTER, 0u, photos, 6u, "BOOT       ");
    fx_raw(&fx, FX_ROOT_CLUSTER, 1u)->attr = FAT32_ATTR_DIRECTORY;
    fx_raw(&fx, FX_ROOT_CLUSTER, 1u)->first_cluster_lo = (uint16_t)dir;
    fx_cold(&fx);
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, dir, "p_20260101000000.json"), 0, "a file in it");
    letter = fx_mount(&root);
    if (!letter) {
        TEST_SKIP("no free drive letter");
        fx_close(&fx);
        return;
    }
    path[0] = shown[0] = letter;
    n = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(n != NULL, "the 8.3 name opens the directory");
    if (n)
        vfs_close(n);
    TEST_ASSERT(vfs_open_listed(path) == NULL, "but not for a clean-up");
    fx_cold(&fx);
    fx.fail_read_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    fx.fail_read_once = 1;
    TEST_ASSERT(vfs_open_listed(path) == NULL, "nor when the first read of the directory fails");
    TEST_ASSERT_EQ(fx.fail_read_lba == FX_NO_FAULT, 1, "as it did");
    fx.fail_read_lba = FX_NO_FAULT;
    fx.fail_read_once = 0;
    TEST_ASSERT_EQ(vfs_mkdir_listed(path), -1, "and no directory of that name can be made");
    logs[0] = serial[0] = letter;
    TEST_ASSERT_EQ(vfs_mkdir_listed(logs), 0, "another one is made");
    TEST_ASSERT_EQ(vfs_mkdir_listed(serial), 0, "with one inside it");
    TEST_ASSERT_EQ(vfs_mkdir_listed(logs), 0, "and is there the next time");
    TEST_ASSERT_EQ(fx_listed(&root.node, "Logs"), 1u, "once");
    built = fx.vol->dir_listings_built;
    n = vfs_open_listed(serial);
    TEST_ASSERT(n != NULL, "the inner one opens");
    if (n)
        vfs_close(n);
    TEST_ASSERT(fx.vol->dir_listings_built - built <= 2u, "from one walk of its path");
    TEST_ASSERT_EQ(wer_prune_reports(path, 0u), 0u, "which deletes nothing in it");
    TEST_ASSERT_EQ(fx_listed(&inside.node, "p_20260101000000.json"), 1u, "so the file stays");
    n = vfs_open_listed(shown);
    TEST_ASSERT(n != NULL, "its own name does, in any case");
    if (n)
        vfs_close(n);
    TEST_ASSERT_EQ(wer_prune_reports(shown, 0u), 1u, "and is cleaned up");
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* A directory whose entry names no cluster is not the root: it lists nothing, and nothing is
 * made, renamed or deleted through it. */
static void test_fat32_clusterless_directory_is_not_the_root(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_dirent de;
    static const uint32_t none[] = { 0u, 1u, FX_SECTORS, 0x0FFFFFF7u, 0x0FFFFFF8u, 0x0FFFFFFFu };
    struct vfs_node *dir;
    char path[] = "Z:\\Boot";
    uint32_t i;

    for (i = 0; i < sizeof(none) / sizeof(none[0]); i++) {
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_root_dir(&fx, &root);
        memcpy(fx_raw(&fx, FX_ROOT_CLUSTER, 0u)->name, "BOOT       ", 11);
        fx_raw(&fx, FX_ROOT_CLUSTER, 0u)->attr = FAT32_ATTR_DIRECTORY;
        fx_raw(&fx, FX_ROOT_CLUSTER, 0u)->first_cluster_lo = (uint16_t)none[i];
        fx_raw(&fx, FX_ROOT_CLUSTER, 0u)->first_cluster_hi = (uint16_t)(none[i] >> 16);
        fx_cold(&fx);
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "precious.txt"), 0, "a file in the root");
        dir = fat32_dir_ops.finddir(&root.node, "Boot");
        TEST_ASSERT(dir != NULL, "the directory is found");
        if (!dir) { fx_close(&fx); return; }
        TEST_ASSERT_EQ(vfs_readdir_entry(dir, 0u, &de), VFS_DIR_ERROR, "it cannot be listed");
        TEST_ASSERT(fat32_dir_ops.finddir(dir, "precious.txt") == NULL, "nor searched");
        TEST_ASSERT(vfs_unlink_listed(dir, "precious.txt") != 0, "no clean-up deletes the root's file");
        TEST_ASSERT(fat32_dir_ops.unlink(dir, "precious.txt") != 0, "nor any delete");
        TEST_ASSERT(fat32_dir_ops.rename(dir, "precious.txt", "x.txt", 0u) != 0, "nor a rename");
        TEST_ASSERT(fat32_dir_ops.create(dir, "made.txt", VFS_FILE) != 0, "no file is made");
        TEST_ASSERT(fat32_dir_ops.mkdir(dir, "MADE") != 0, "no directory");
        TEST_ASSERT(fat32_dir_ops.rmdir(dir, "Boot") != 0, "and none removed");
        TEST_ASSERT(fat32_dir_ops.rmdir(&root.node, "Boot") != 0, "nor is it removed as an empty one");
        dir->ref_count = 1u;
        dir->delete_on_close = 1;
        TEST_ASSERT(vfs_close(dir) != 0, "at its last close either");
        TEST_ASSERT_EQ(fx_listed(&root.node, "boot"), 1u, "it stays for the repair");
        TEST_ASSERT_EQ(fx_listed(&root.node, "precious.txt"), 1u, "the root is as it was");
        path[0] = fx_mount(&root);
        if (path[0]) {
            TEST_ASSERT_EQ(vfs_mkdir_listed(path), -1, "and it is no directory to keep logs in");
            (void)vfs_unmount(path[0]);
        } else {
            TEST_SKIP("no free drive letter");
        }
        fx_close(&fx);
    }
}

/* What a long-name slot spells but no file may be called, and a slot whose sequence byte
 * has a reserved bit set, leave the file its 8.3 name. */
static void test_fat32_refused_long_names_fall_back(void)
{
    static const struct { uint16_t units[4]; uint8_t seq; const char *what; } c[] = {
        { { 'a', ':', 'b', 'c' }, 0, "a colon" }, { { 'a', '*', 'b', 'c' }, 0, "a star" },
        { { 'a', 'b', 'c', '.' }, 0, "a last dot" }, { { 'a', 'b', 'c', ' ' }, 0, "a last space" },
        { { 'a', 1, 'b', 'c' }, 0, "a control character" }, { { 'a', 0xFFFF, 'b', 'c' }, 0, "a filler" },
        { { 'n', 'a', 'm', 'e' }, 0x20, "reserved bit 5" }, { { 'n', 'a', 'm', 'e' }, 0x80, "reserved bit 7" },
    };
    struct fx_volume fx;
    struct fat32_file root;
    uint32_t i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    for (i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        fx_plant_long(&fx, FX_ROOT_CLUSTER, 0u, c[i].units, 4u, "SHORT~1 TXT");
        fx_raw(&fx, FX_ROOT_CLUSTER, 0u)->name[0] |= c[i].seq;
        fx_cold(&fx);
        TEST_ASSERT_EQ(fx_listed(&root.node, "short~1.txt"), 1u, c[i].what);
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "name"), 0u, "the slot names nothing");
    }
    fx_close(&fx);
}

/* An 8.3 name shown another way than the disk spells it is taken in both spellings, and a
 * long name that no 8.3 name shows as takes none. */
static void test_fat32_short_name_claims(void)
{
    static const uint16_t plus[] = { 'a', '+', 'b', '~', '1', '.', 't', 'x', 't' };
    struct fx_volume fx;
    uint8_t sfn[11];

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_plant_long(&fx, FX_ROOT_CLUSTER, 0u, plus, 9u, "OTHER~1 TXT");
    fx_cold(&fx);
    TEST_ASSERT_EQ(fat32_generate_sfn(fx.vol, FX_ROOT_CLUSTER, "a=b.txt", NULL, sfn), 0, "an 8.3 name is made");
    TEST_ASSERT(memcmp(sfn, "A_B~1   TXT", 11) == 0, "a+b~1.txt does not take A_B~1.TXT");
    memcpy(fx_raw(&fx, FX_ROOT_CLUSTER, 2u)->name, "A\x01" "B~1   TXT", 11);
    fx_raw(&fx, FX_ROOT_CLUSTER, 2u)->attr = FAT32_ATTR_ARCHIVE;
    fx_cold(&fx);
    TEST_ASSERT_EQ(fat32_generate_sfn(fx.vol, FX_ROOT_CLUSTER, "a=b.txt", NULL, sfn), 0, "an 8.3 name is made");
    TEST_ASSERT(memcmp(sfn, "A_B~2   TXT", 11) == 0, "a file shown as a_b~1.txt does");
    memcpy(fx_raw(&fx, FX_ROOT_CLUSTER, 3u)->name, "\x05" "BC     TXT", 11);
    fx_raw(&fx, FX_ROOT_CLUSTER, 3u)->attr = FAT32_ATTR_ARCHIVE;
    fx_cold(&fx);
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "_BC.TXT"), 0,
                   "a letter 8.3 has no byte for does not take the underscore");
    fx_close(&fx);
}

/* No memory for a later page of the directory's index: names past it are still found and
 * listed, by reading the directory. */
static void test_fat32_index_page_unavailable(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_dirent de;
    const uint32_t dir = 3u;
    uint64_t failed;
    uint32_t i, n;

    TEST_ASSERT_EQ(fx_open_sized(&fx, 16384u, 8u), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_build_long_dir(&fx, dir, 6u);
    fx_root_dir(&fx, &root);
    root.first_cluster = dir;
    for (i = 0; i < 2u; i++) {
        uint32_t w, indexed = 0;

        fx_cold(&fx);
        fat32_dir_index_release(fx.vol);
        TEST_ASSERT(fat32_dir_listing_find(fx.vol, dir, "E0000511.DAT") != NULL, "the index is begun");
        for (w = 0; w < FAT32_DIR_INDEXES; w++)
            if (fx.vol->dir_index[w] && fx.vol->dir_index[w]->dir == dir)
                indexed = fx.vol->dir_index[w]->windows;
        TEST_ASSERT_EQ(indexed, 4u, "four windows fill its first pages");
        failed = pmm_alloc_fail_injections_triggered();
        pmm_alloc_fail_next();
        if (i == 0) {
            TEST_ASSERT(fat32_dir_listing_find(fx.vol, dir, "E0000767.DAT") != NULL, "the last name is found");
        } else {
            for (n = 0; vfs_readdir_entry(&root.node, n, &de) != VFS_DIR_END && n < 1000u; n++)
                ;
            TEST_ASSERT_EQ(n, 768u, "every name is listed");
        }
        pmm_alloc_fail_countdown_clear();
        TEST_ASSERT_EQ(pmm_alloc_fail_injections_triggered() - failed, 1u, "with one page refused");
        TEST_ASSERT(fat32_dir_listing_find(fx.vol, dir, "E0000600.DAT") != NULL, "and found once there is memory");
    }
    fx_close(&fx);
}

/* A rule on one file holds however the file is named: by its 8.3 alias, or in another case
 * in any script. A broader rule on its directory must not answer for it instead. */
static void test_fat32_unveil_rule_holds_for_every_spelling(void)
{
    static const char name[] = "\xD1\x81\xD0\xB5\xD0\xBA\xD1\x80\xD0\xB5\xD1\x82.txt";
    static const char upper[] = "\xD0\xA1\xD0\x95\xD0\x9A\xD0\xA0\xD0\x95\xD0\xA2.TXT";
    static struct vfs_fs_driver drv;
    static struct task who;
    struct fx_volume fx;
    struct fat32_file root;
    char letter = 0, d, path[48] = "Z:\\";
    spinlock_t init = SPINLOCK_INIT;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, name), 0, "a file");
    drv.name = "test-fat32-unveil";
    drv.ops = &fat32_dir_ops;
    for (d = 'Z'; d > 'C' && !letter; d--)
        if (vfs_mount(d, &drv, &root.node) == 0)
            letter = d;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        fx_close(&fx);
        return;
    }
    who.unveil_lock = init;
    who.unveil_list = NULL;
    who.unveil_locked = who.unveil_active = 0;
    who.pledge_mask = 0;
    path[0] = letter;
    TEST_ASSERT_EQ(unveil_add(&who, path, UNVEIL_R | UNVEIL_W), STATUS_SUCCESS, "the drive may be written");
    strcpy(path + 3, name);
    TEST_ASSERT_EQ(unveil_add(&who, path, UNVEIL_R), STATUS_SUCCESS, "this file only read");
    TEST_ASSERT_EQ(unveil_check(&who, path, UNVEIL_W), STATUS_ACCESS_DENIED, "by its name it is not written");
    strcpy(path + 3, upper);
    TEST_ASSERT_EQ(unveil_check(&who, path, UNVEIL_W), STATUS_ACCESS_DENIED, "nor in another case");
    strcpy(path + 3, "______~1.TXT");
    TEST_ASSERT(fat32_dir_listing_find(fx.vol, FX_ROOT_CLUSTER, path + 3) != NULL, "its 8.3 name opens it");
    TEST_ASSERT_EQ(unveil_check(&who, path, UNVEIL_W), STATUS_ACCESS_DENIED, "and is not written by it");
    TEST_ASSERT_EQ(unveil_check(&who, path, UNVEIL_R), STATUS_SUCCESS, "only read");
    {
        uint32_t i;
        char *full = (char *)kmalloc(2u * VFS_MAX_PATH + 1u);

        TEST_ASSERT(full != NULL, "room for a path");
        if (full) {
            for (i = 0; i < VFS_MAX_PATH; i++)
                full[i] = i % 200u == 199u ? '\\' : 'a';
            full[VFS_MAX_PATH - 1u] = 0;
            TEST_ASSERT_EQ(vfs_path_true(full, full + VFS_MAX_PATH, VFS_MAX_PATH), 0, "the longest path is kept");
            TEST_ASSERT(strcmp(full, full + VFS_MAX_PATH) == 0, "whole");
            TEST_ASSERT(vfs_path_true(full, full + VFS_MAX_PATH, VFS_MAX_PATH - 1u) != 0, "one byte less is refused");
            kfree(full);
        }
    }
    TEST_ASSERT_EQ(vfs_path_fold("\xC9\x90\xC9\x90\xC9\x90", path + 8, 10u), 0, "letters that grow when folded");
    TEST_ASSERT(strcmp(path + 8, "\xE2\xB1\xAF\xE2\xB1\xAF\xE2\xB1\xAF") == 0, "are folded whole");
    TEST_ASSERT(vfs_path_fold("\xC9\x90\xC9\x90\xC9\x90", path + 8, 9u) != 0 && path[8] == 0, "or refused, never cut");
    strcpy(path + 3, "new.txt");
    TEST_ASSERT_EQ(unveil_check(&who, path, UNVEIL_W), STATUS_SUCCESS, "a new file is the drive's rule");
    pledge_unveil_teardown(&who);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* A slot cleanup that failed leaves a whole run in front of the freed short entry. A
 * new short entry there with a colliding checksum must not inherit the long name. */
static void test_fat32_orphan_run_after_cleanup_failure_stays_dead(void)
{
    struct fx_volume fx;
    uint32_t src_data, dst_data, second;
    struct fat32_dirent_loc loc;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    fx_source_across_clusters(&fx, &src_data, &dst_data, &second);
    fx.fail_read_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    fx.fail_read_skip = 2u;
    TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp", "report.json",
                                    VFS_RENAME_REPLACE_EXISTING), 0, "the replace completes");
    fx.fail_read_lba = FX_NO_FAULT;
    fx.fail_read_skip = 0u;

    /* NEWB16.TXT and REPORT~1.TMP share LFN checksum 33. */
    {
        uint8_t a[11], b[11];

        memcpy(a, "NEWB16  TXT", 11);
        memcpy(b, "REPORT~1TMP", 11);
        TEST_ASSERT_EQ(fat32_lfn_checksum(a), fat32_lfn_checksum(b), "the checksums collide");
    }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "NEWB16.TXT"), 0, "file created");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "report.json.tmp", &loc), 0,
                   "the removed name stays gone");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "NEWB16.TXT", &loc), 1,
                   "and the new file answers to its own name");
    fx_close(&fx);
}

/* A create whose flush failed leaves its slots behind. They must not name the next
 * file that lands after them. */
static void test_fat32_orphan_run_after_failed_publish_stays_dead(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc loc;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    scache_flush(fx.vol);
    fx.fail_write_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "example.txt") != 0,
                "the create reports the failed write");
    fx.fail_write_lba = FX_NO_FAULT;

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "EXAMPL~1.TXT"), 0,
                   "a file with the matching short name is created");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "example.txt", &loc), 0,
                   "the abandoned long name stays absent");
    fx_close(&fx);
}

/* A name that spells differently but reduces to a short name in use must be refused:
 * two entries with one short name make every lookup of it a coin toss. */
static void test_fat32_short_name_collision_refused(void)
{
    struct fx_volume fx;
    uint32_t foo, bar;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "FOO"), 0, "FOO created");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "BAR"), 0, "BAR created");
    foo = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "FOO");
    bar = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "BAR");

    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "BAR", "FOO.",
                                 VFS_RENAME_REPLACE_EXISTING) != 0,
                "rename onto the same short name is refused");
    TEST_ASSERT(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "FOO.") != 0,
                "and so is create");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "FOO"), foo, "FOO keeps its data");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "BAR"), bar, "BAR keeps its data");
    fx_close(&fx);
}

/* Slot numbers come from the disk. No sequence value may write outside the run. */
static void test_fat32_lfn_run_stays_in_bounds(void)
{
    struct {
        fat32_lfn_run_t run;
        uint8_t after[32];
    } guard;
    struct fat32_lfn_entry e;
    uint32_t seq, i;
    int bad = 0;

    for (seq = 0; seq < 256u; seq++) {
        memset(&guard, 0x5A, sizeof(guard));
        fat32_lfn_run_reset(&guard.run);
        fx_lfn(&e, (uint8_t)(LFN_LAST_ENTRY | FAT32_LFN_MAX_ENTRIES), 0, 'x');
        fat32_lfn_run_feed(&guard.run, &e);
        e.seq = (uint8_t)seq;
        fat32_lfn_run_feed(&guard.run, &e);
        for (i = 0; i < sizeof(guard.after); i++)
            bad += guard.after[i] != 0x5A;
    }
    TEST_ASSERT_EQ(bad, 0, "nothing is written past the run");
}

/* FAT caps a long name at 255 characters. */
static void test_fat32_long_name_limit(void)
{
    struct fx_volume fx;
    char name[257];
    uint32_t i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    for (i = 0; i < 256u; i++)
        name[i] = (char)('a' + (i % 26u));
    name[256] = '\0';
    TEST_ASSERT(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, name) != 0,
                "a 256-character name is refused");
    name[255] = '\0';
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, name), 0,
                   "a 255-character name is accepted");
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, name), 1u,
                   "and reads back whole");
    TEST_ASSERT(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, name) >= 2u, "and resolves");
    fx_close(&fx);
}

/* A file's own short alias is a name it can be renamed to: that drops the long name. */
static void test_fat32_rename_to_own_alias(void)
{
    struct fx_volume fx;
    uint32_t data;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "example.txt"), 0, "file created");
    data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "example.txt");
    TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "example.txt", "EXAMPL~1.TXT", 0u), 0,
                   "rename to the file's own alias succeeds");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "EXAMPL~1.TXT"), data, "keeping its data");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "example.txt"), 0u,
                   "and the long name is gone");
    TEST_ASSERT_EQ(fx_entry(&fx, FX_ROOT_CLUSTER, 0u)->name[0], (uint8_t)0xE5,
                   "with its slot deleted");
    fx_close(&fx);
}

/* Removing the slots IS that rename, so its failure is the rename's failure. */
static void test_fat32_alias_rename_put_back_in_part(void)
{
    static const char LONG_NAME[] = "split across two.txt";      /* two slots and the short entry */
    struct fx_volume fx;
    struct fat32_dirent_loc at;
    struct fat32_file root;
    struct vfs_node *n;
    char pad[] = "P00";
    uint32_t skip, i;

    TEST_KLOG_SUPPRESS("fat32");
    for (skip = 0; skip < 12u; skip++) {
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        /* The first slot is the last of its sector; the file of another caller is two sectors on. */
        pad[0] = 'P';
        for (i = 0, at.byte_offset = 0; i < 48u; i++) {
            pad[1] = (char)('0' + i / 10u);
            pad[2] = (char)('0' + i % 10u);
            TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, pad), 0, "a file is made");
            TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, pad, &at), 1, "and found");
            if (at.byte_offset % 512u == 448u)
                break;
        }
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, LONG_NAME), 0, "the long name is made");
        for (i = 0; i < 16u; i++) {
            pad[0] = 'Q';
            pad[1] = (char)('0' + i / 10u);
            pad[2] = (char)('0' + i % 10u);
            TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, pad), 0, "and more files");
        }
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, LONG_NAME, &at), 1, "the name is found");
        TEST_ASSERT(at.run_cluster != at.cluster, "its slots lie in two sectors");
        fx_root_dir(&fx, &root);
        n = fat32_dir_ops.finddir(&root.node, pad);
        TEST_ASSERT(n != NULL, "another file opens");
        TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "all is stored");

        /* The first sector takes the removal and nothing after it; the second takes no write, and
         * from the read `skip` on cannot be read. */
        fx.fault_lba = cluster_to_sector(fx.vol, at.run_cluster);
        fx.fault_from = 1u;
        fx.fault_to = ~0u;
        fx.fail_write_lba = cluster_to_sector(fx.vol, at.cluster);
        fx.fail_read_lba = fx.fail_write_lba;
        fx.fail_read_skip = skip;
        TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, LONG_NAME, "SPLITA~1.TXT", 0u) != 0,
                    "the rename fails");
        if (n) {
            TEST_ASSERT_EQ(fat32_file_ops.write(n, 0, 5, (const uint8_t *)"hello"), 5, "the other is written");
            TEST_ASSERT_EQ(fat32_file_ops.close(n), 0, "and its close does not report the rename");
        }
        fx.fault_lba = FX_NO_FAULT;
        fx.fail_write_lba = FX_NO_FAULT;
        fx.fail_read_lba = FX_NO_FAULT;
        fx.fail_read_skip = 0u;
        TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "a device well again takes the rest");
        fx_close(&fx);
    }
}

static void test_fat32_rename_to_own_alias_reports_failure(void)
{
    struct fx_volume fx;
    uint8_t before[512];
    uint32_t data, dir;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "example.txt"), 0, "file created");
    data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "example.txt");
    scache_flush(fx.vol);
    scache_invalidate(fx.vol);

    /* Both lookups read the directory; the slot removal's read of it fails. */
    fx.fail_read_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    fx.fail_read_skip = 2u;
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "example.txt", "EXAMPL~1.TXT", 0u) != 0,
                "the rename reports the failed read");
    fx.fail_read_lba = FX_NO_FAULT;
    fx.fail_read_skip = 0u;
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "example.txt"), data,
                   "the file keeps its long name");

    /* A failed flush of that removal is reported too. */
    scache_flush(fx.vol);
    fx.fail_write_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "example.txt", "EXAMPL~1.TXT", 0u) != 0,
                "the rename reports the failed write");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "example.txt"), data, "and the long name stays");
    fx.fail_write_lba = FX_NO_FAULT;
    fx_cold(&fx);
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "example.txt"), data, "on the device too");

    /* So it does when the write landed, was reported failed and cannot be read back. */
    dir = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    memcpy(before, fx.disk + dir * 512u, sizeof(before));
    fx.torn_fail_lba = dir;
    fx.torn_bytes = 512u;
    fx.fail_read_lba = dir;
    fx.fail_read_once = 1;
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "example.txt", "EXAMPL~1.TXT", 0u) != 0,
                "the rename reports a write it cannot confirm");
    fx.torn_fail_lba = FX_NO_FAULT;
    fx.fail_read_lba = FX_NO_FAULT;
    fx.fail_read_once = 0;
    TEST_ASSERT(memcmp(before, fx.disk + dir * 512u, sizeof(before)) == 0,
                "the long name is back on the device when it returns");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "example.txt"), data, "and is found");
    TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "example.txt", "EXAMPL~1.TXT", 0u), 0,
                   "with the device well the rename is done");
    fx_cold(&fx);
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "example.txt"), 0u, "and the long name is gone");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "EXAMPL~1.TXT"), data, "the short one stays");
    fx_close(&fx);
}

/* An interrupted rename of a populated directory leaves it under two names. The
 * repair keeps one name and must not treat the children as duplicates. */
static void test_fat32_fsck_duplicate_directory_keeps_children(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc first, second;
    uint32_t dir;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "first-directory"), 0,
                   "first name created");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "second-directory"), 0,
                   "second name created");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "first-directory", &first), 1,
                   "first found");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "second-directory", &second), 1,
                   "second found");
    dir = fx_first_cluster(&first);
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, dir, "child-file.dat"), 0, "child created");
    fat32_free_chain(fx.vol, fx_first_cluster(&second));
    fx_same_file(&second, &first);
    TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx.vol, &second), 0, "second name shares the chain");

    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "fsck repairs it");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "second-directory"), 0u,
                   "the second name is gone");
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, dir, "child-file.dat"), 1u,
                   "the child keeps its entry");
    TEST_ASSERT(fx_cluster_of(fx.vol, dir, "child-file.dat") >= 2u, "and its data");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "a second pass finds nothing");
    fx_close(&fx);
}

/* The same chain from two different directories is real corruption, not a rename:
 * nothing says which name is right, so the old report-only behaviour stands. */
static void test_fat32_fsck_keeps_names_across_directories(void)
{
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    struct fat32_dirent_loc in_a, in_b;
    uint32_t a, b;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "AAA"), 0, "first directory");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "BBB"), 0, "second directory");
    a = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "AAA");
    b = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "BBB");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, a, "ONE.DAT"), 0, "file in first");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, b, "TWO.DAT"), 0, "file in second");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, a, "ONE.DAT", &in_a), 1, "first found");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, b, "TWO.DAT", &in_b), 1, "second found");
    fat32_free_chain(fx.vol, fx_first_cluster(&in_b));
    in_b.de.first_cluster_hi = in_a.de.first_cluster_hi;
    in_b.de.first_cluster_lo = in_a.de.first_cluster_lo;
    TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx.vol, &in_b), 0, "chain shared across directories");

    /* Which of the two owns the chain cannot be told: repair keeps both names
     * and fails, so a dirty mount refuses the volume instead of exposing a
     * chain that a delete through either name would free under the other. */
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "the unresolved shared chain fails the repair");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, a, "ONE.DAT", &in_a), 1, "the first name stays");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, b, "TWO.DAT", &in_b), 1, "and so does the second");
    fx_close(&fx);
}

/* A known instant stored through set_times decodes back to that instant. */
static void test_fat32_set_times_stores_the_date_given(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc loc;
    filetime_t when;
    uint16_t before_date;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "DATED.DAT"), 0,
                   "file created");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "DATED.DAT", &loc), 1, "file found");
    before_date = loc.de.create_date;

    when.seconds = 961070400u;      /* 2000-06-15 12:00:00 UTC */
    { struct fat32_file timed;
    fx_file_from_entry(&fx, "DATED.DAT", &timed);
    TEST_ASSERT_EQ(fat32_set_times(fx.vol, &timed,
                                   (filetime_t *)0, &when, (filetime_t *)0), 0, "set_times"); }
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "DATED.DAT", &loc), 1, "file found");
    TEST_ASSERT_EQ((loc.de.modify_date >> 9) + 1980u, 2000u, "the year is the one given");
    TEST_ASSERT_EQ((loc.de.modify_date >> 5) & 0xFu, 6u, "and the month");
    TEST_ASSERT_EQ(loc.de.modify_date & 0x1Fu, 15u, "and the day");
    TEST_ASSERT_EQ(loc.de.create_date, before_date, "a NULL time is left alone");
    fx_close(&fx);
}

/* FileBasicInformation's attributes and times go into the entry in one change: both land, and
 * neither moves what the call leaves unchanged. */
static void test_fat32_set_basic_is_one_change(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc loc;
    struct fat32_file f;
    filetime_t when;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "BASIC.DAT"), 0, "file created");
    fx_file_from_entry(&fx, "BASIC.DAT", &f);
    when.seconds = 961070400u;      /* 2000-06-15 12:00:00 UTC */
    TEST_ASSERT_EQ(fat32_set_basic(fx.vol, &f, (filetime_t *)0, &when, (filetime_t *)0, FAT32_ATTR_HIDDEN), 0,
                   "attributes and a time in one call");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "BASIC.DAT", &loc), 1, "file found");
    TEST_ASSERT(loc.de.attr & FAT32_ATTR_HIDDEN, "the attribute is there");
    TEST_ASSERT_EQ((loc.de.modify_date >> 9) + 1980u, 2000u, "and the time beside it");
    TEST_ASSERT_EQ(fat32_set_basic(fx.vol, &f, (filetime_t *)0, (filetime_t *)0, (filetime_t *)0, 0), 0,
                   "a call that changes nothing");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "BASIC.DAT", &loc), 1, "file found");
    TEST_ASSERT((loc.de.attr & FAT32_ATTR_HIDDEN) && (loc.de.modify_date >> 9) + 1980u == 2000u,
                "leaves both as they were");
    TEST_ASSERT_EQ(fat32_set_basic(fx.vol, &f, (filetime_t *)0, (filetime_t *)0, (filetime_t *)0, 0x80u), 0,
                   "normal clears them");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "BASIC.DAT", &loc), 1, "file found");
    TEST_ASSERT(!(loc.de.attr & FAT32_ATTR_HIDDEN), "the attribute is gone");

    /* The device refuses the entry's sector: the call fails, and neither the device nor the cache
     * keeps half of it. */
    {
        const uint32_t sector = cluster_to_sector(fx.vol, loc.cluster) + loc.byte_offset / 512u;
        const struct fat32_dir_entry *on = (const struct fat32_dir_entry *)(fx.disk + (uint64_t)sector * 512u) +
                                           (loc.byte_offset % 512u) / 32u;

        fx.fail_write_lba = sector;
        TEST_ASSERT(fat32_set_basic(fx.vol, &f, (filetime_t *)0, (filetime_t *)0, (filetime_t *)0,
                                    FAT32_ATTR_SYSTEM) != 0, "a change the device refuses fails");
        fx.fail_write_lba = FX_NO_FAULT;
        TEST_ASSERT(!(on->attr & FAT32_ATTR_SYSTEM), "the device has the entry as it was");
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "BASIC.DAT", &loc), 1, "file found");
        TEST_ASSERT(!(loc.de.attr & FAT32_ATTR_SYSTEM), "and so does the cache");
        TEST_ASSERT(scache_flush(fx.vol) == 0 && !(on->attr & FAT32_ATTR_SYSTEM), "which a later flush keeps");
    }
    fx_close(&fx);
}

static const filetime_t *s_seen_times[3];
static uint32_t s_times_calls;
static uint32_t s_attr_calls;

static int fx_stub_set_times(struct vfs_node *node, const filetime_t *c,
                             const filetime_t *m, const filetime_t *a)
{
    (void)node;
    s_seen_times[0] = c;
    s_seen_times[1] = m;
    s_seen_times[2] = a;
    s_times_calls++;
    return 0;
}

static int fx_stub_set_times_fails(struct vfs_node *node, const filetime_t *c,
                                   const filetime_t *m, const filetime_t *a)
{
    (void)node; (void)c; (void)m; (void)a;
    return -1;
}

static int fx_stub_set_attr(struct vfs_node *node, uint32_t attr)
{
    (void)node;
    (void)attr;
    s_attr_calls++;
    return 0;
}

static int fx_stub_set_attr_refuses(struct vfs_node *node, uint32_t attr)
{
    (void)node;
    (void)attr;
    return -1;
}

/* A file object as the driver builds one, from the entry on disk. */
static void fx_file_from_entry(struct fx_volume *fx, const char *name, struct fat32_file *f)
{
    struct fat32_dirent_loc loc;

    memset(f, 0, sizeof(*f));
    TEST_ASSERT_EQ(fat32_dir_lookup(fx->vol, FX_ROOT_CLUSTER, name, &loc), 1, "entry found");
    memcpy(f->sfn, loc.de.name, 11);
    f->first_cluster = fx_first_cluster(&loc);
    f->file_size = loc.de.file_size;
    f->dir_cluster = FX_ROOT_CLUSTER;
    f->dirent_cluster = loc.cluster;
    f->dirent_offset = loc.byte_offset;
    f->volume = fx->vol;
    f->node.fs_data = f;
    f->node.size = f->file_size;
    f->node.ops = &fat32_file_ops;
    f->node.type = VFS_FILE;
    for (uint32_t i = 0; name[i] && i + 1u < sizeof(f->node.name); i++)
        f->node.name[i] = name[i];
}

/* Free clusters counted from the FAT itself, the oracle the allocator reads. */
static uint32_t fx_size_on_disk(struct fx_volume *fx, const char *name)
{
    struct fat32_dirent_loc loc;

    scache_flush(fx->vol);
    return (fat32_dir_lookup(fx->vol, FX_ROOT_CLUSTER, name, &loc) == 1) ? loc.de.file_size : 0xFFFFFFFFu;
}

/* A write is only part of the file once the entry records its size. When that
 * directory write fails, the driver must not report the bytes past the size
 * the disk still holds (it used to report all of them). */
static void test_fat32_write_reports_only_recorded_bytes(void)
{
    struct fx_volume fx;
    struct fat32_file f;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "seq.txt"), 0, "file created");
    fx_file_from_entry(&fx, "seq.txt", &f);

    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 3, (const uint8_t *)"42\n"), 3,
                   "a healthy write reports every byte");
    TEST_ASSERT_EQ(fx_size_on_disk(&fx, "seq.txt"), 3u, "and the entry records them");

    fx.fail_write_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 5, (const uint8_t *)"4343\n"), 3,
                   "a failed size update reports only the bytes below the recorded size");
    TEST_ASSERT_EQ((uint32_t)f.node.size, 3u, "the in-memory size stays the disk's");
    TEST_ASSERT_EQ(f.file_size, 3u, "and so does the driver's");
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 3, 2, (const uint8_t *)"9\n"), -1,
                   "an append whose size cannot be recorded fails, not a zero-byte success");
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx_size_on_disk(&fx, "seq.txt"), 3u, "the entry still records 3 bytes");

    fx.fail_read_lba = cluster_to_sector(fx.vol, f.first_cluster);
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 2, (const uint8_t *)"77"), -1,
                   "a write whose cluster cannot be read stores nothing and fails");
    fx.fail_read_lba = FX_NO_FAULT;
    fx_close(&fx);
}

/* The first write to a chainless file points its entry at a new cluster. If that
 * directory write fails, the write must fail. The cluster goes back only when the
 * device shows the entry without it. When it cannot be asked the entry may have landed,
 * and a freed cluster the disk still references would be handed to the next file. */
static void fx_unlinked_first_cluster(int unknown)
{
    struct fx_volume fx;
    struct fat32_file f;
    uint32_t free_before;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "empty.txt"), 0, "file created");
    fx_file_from_entry(&fx, "empty.txt", &f);
    /* An open with VFS_O_TRUNC leaves the file with no chain; the next write
     * must allocate and link one. */
    TEST_ASSERT_EQ(fat32_file_ops.truncate(&f.node, 0), 0, "truncated to zero");
    fx_file_from_entry(&fx, "empty.txt", &f);
    TEST_ASSERT_EQ(f.first_cluster, 0u, "a truncated file has no chain");
    free_before = fx_free_clusters(&fx);
    TEST_ASSERT_EQ(fx.vol->needs_repair, 0, "the volume starts with nothing to repair");

    fx.fault_from = 0u;
    fx.fault_to = ~0u;
    fx.fault_landed = unknown ? ~0u : 0u;
    fx.fault_reads = unknown;
    fx.fault_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 3, (const uint8_t *)"42\n"), -1,
                   "a write whose cluster cannot be linked fails");
    fx.fault_lba = FX_NO_FAULT;
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx.vol->needs_repair, unknown,
                   "a cluster it keeps marks the volume for repair, so no clean marker covers it");
    TEST_ASSERT_EQ(f.first_cluster, 0u, "the file object keeps no unlinked chain");
    TEST_ASSERT_EQ(fx_free_clusters(&fx), free_before - (uint32_t)unknown,
                   "the cluster is returned only when no entry can name it");
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 3, (const uint8_t *)"42\n"), 3,
                   "the write succeeds once the device recovers");
    TEST_ASSERT_EQ(fx_size_on_disk(&fx, "empty.txt"), 3u, "and the entry records it");
    fx_close(&fx);
}

static void test_fat32_unlinked_first_cluster_fails_write(void)
{
    TEST_KLOG_SUPPRESS("fat32");
    fx_unlinked_first_cluster(0);
    fx_unlinked_first_cluster(1);
}

/* A directory whose cluster cannot be read is an error, never an empty listing:
 * the enumeration used to report the end of a directory it never read, so a
 * caller saw "no files" and the empty cache was then trusted as current. */
static void test_fat32_unreadable_dir_is_error(void)
{
    struct fx_volume fx;
    struct fat32_file dir;
    struct vfs_dirent ent;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "a.txt"), 0, "file created");
    scache_flush(fx.vol);
    scache_invalidate(fx.vol);
    fat32_dir_cache_invalidate(fx.vol);
    fx.vol->dir_cached_cluster = FAT32_DIR_CACHE_NONE;

    memset(&dir, 0, sizeof(dir));
    dir.volume = fx.vol;
    dir.first_cluster = FX_ROOT_CLUSTER;
    dir.node.fs_data = &dir;
    dir.node.type = VFS_DIRECTORY;
    dir.node.ops = &fat32_dir_ops;

    fx.fail_read_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT_EQ(vfs_readdir_entry(&dir.node, 0, &ent), VFS_DIR_ERROR,
                   "an unreadable directory is an error, not its end");
    TEST_ASSERT_EQ(fx.vol->dir_cached_cluster, FAT32_DIR_CACHE_NONE,
                   "and leaves no listing cached");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(vfs_readdir_entry(&dir.node, 0, &ent), VFS_DIR_ENTRY,
                   "the next read reads the directory again");
    TEST_ASSERT_EQ(strcmp(ent.name, "a.txt"), 0, "and finds the file");
    TEST_ASSERT_EQ(vfs_readdir_entry(&dir.node, 1, &ent), VFS_DIR_END, "then the end");
    fx_close(&fx);
}

/* Zero fields in FileBasicInformation mean "unchanged", and must not reach the
 * filesystem as a date. */
static void test_nt_basic_info_zero_means_unchanged(void)
{
    static struct vfs_ops ops;
    struct vfs_node node;
    FILE_BASIC_INFORMATION bi;

    memset(&ops, 0, sizeof(ops));
    memset(&node, 0, sizeof(node));
    memset(&bi, 0, sizeof(bi));
    ops.set_times = fx_stub_set_times;
    ops.set_attr = fx_stub_set_attr;
    node.ops = &ops;
    s_times_calls = 0;
    s_attr_calls = 0;

    bi.FileAttributes = FAT32_ATTR_HIDDEN;
    nt_file_apply_basic_info(&node, &bi);
    TEST_ASSERT_EQ(s_times_calls, 0u, "an attributes-only request touches no time");
    TEST_ASSERT_EQ(s_attr_calls, 1u, "and sets the attributes");

    bi.FileAttributes = 0;
    bi.LastWriteTime = filetime_from_unix_seconds(961070400u);
    nt_file_apply_basic_info(&node, &bi);
    TEST_ASSERT_EQ(s_times_calls, 1u, "a time reaches the filesystem");
    TEST_ASSERT(s_seen_times[0] == (filetime_t *)0, "with zero creation time as NULL");
    TEST_ASSERT(s_seen_times[1] != (filetime_t *)0, "the given write time present");
    TEST_ASSERT(s_seen_times[2] == (filetime_t *)0, "and zero access time as NULL");
    TEST_ASSERT_EQ(s_attr_calls, 1u, "zero attributes are not applied");
    TEST_ASSERT(nt_file_vfs_time(961070400u) == bi.LastWriteTime && nt_file_vfs_time(0) == 0,
                "a time set reads back as the same FILETIME, and one not kept as none");

    bi.LastWriteTime = filetime_from_unix_seconds(0x100000000ull);
    TEST_ASSERT(nt_file_apply_basic_info(&node, &bi) == STATUS_INVALID_PARAMETER && s_times_calls == 1u,
                "a time past what the filesystem holds is refused, not wrapped to none");
    bi.LastWriteTime = FILETIME_EPOCH_OFFSET_100NS - 1u;
    TEST_ASSERT(nt_file_apply_basic_info(&node, &bi) == STATUS_INVALID_PARAMETER && s_times_calls == 1u,
                "and so is one before 1970");
    bi.LastWriteTime = 0;
    bi.ChangeTime = FILETIME_EPOCH_OFFSET_100NS - 1u;
    bi.FileAttributes = FAT32_ATTR_HIDDEN;
    TEST_ASSERT(nt_file_apply_basic_info(&node, &bi) == STATUS_INVALID_PARAMETER && s_times_calls == 1u &&
                    s_attr_calls == 1u,
                "a change time before 1970 refuses the attributes beside it");
    bi.ChangeTime = 0;
    bi.FileAttributes = 0;
    bi.LastWriteTime = (FILETIME)-1;
    bi.LastAccessTime = filetime_from_unix_seconds(961070400u);
    TEST_ASSERT(nt_file_apply_basic_info(&node, &bi) == STATUS_SUCCESS && s_times_calls == 2u &&
                s_seen_times[1] == (filetime_t *)0 && s_seen_times[2] != (filetime_t *)0,
                "a time of -1 leaves that time alone");
    bi.FileAttributes = FAT32_ATTR_HIDDEN;
    ops.set_attr = fx_stub_set_attr_refuses;
    TEST_ASSERT(nt_file_apply_basic_info(&node, &bi) == STATUS_UNSUCCESSFUL && s_times_calls == 2u,
                "attributes the filesystem refuses leave the times as they were");
    ops.set_attr = fx_stub_set_attr;
    bi.FileAttributes = 0;
    bi.LastAccessTime = 0;
    bi.LastWriteTime = filetime_from_unix_seconds(961070400u);

    bi.FileAttributes = FAT32_ATTR_HIDDEN;
    ops.set_times = (void *)0;
    TEST_ASSERT_EQ(nt_file_apply_basic_info(&node, &bi), STATUS_NOT_SUPPORTED,
                   "a filesystem that keeps no times says so");
    TEST_ASSERT_EQ(s_attr_calls, 1u, "and nothing of the request is done");
    ops.set_times = fx_stub_set_times_fails;
    TEST_ASSERT_EQ(nt_file_apply_basic_info(&node, &bi), STATUS_UNSUCCESSFUL, "a failed change is reported");
}

/* A removal that never reached the disk leaves a live entry there, so the chain
 * it points at must not go back to the free pool. */
static void test_fat32_failed_removal_keeps_chain(void)
{
    struct fx_volume fx;
    uint32_t data;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "DOOMED.DAT"), 0,
                   "file created");
    data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "DOOMED.DAT");
    scache_flush(fx.vol);
    fx.fail_write_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "DOOMED.DAT") != 0,
                "delete reports the failed directory write");
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, data) != FAT32_FREE,
                "the chain stays allocated");
    fx.fail_write_lba = FX_NO_FAULT;
    fx_close(&fx);
}

/* fsck's duplicate-name repair removes the whole run, and only from the later name. */
static void test_fat32_fsck_drops_duplicate_name(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc first, second;
    uint32_t data;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "first-long-name.dat"), 0,
                   "first name created");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "second-long-name.dat"), 0,
                   "second name created");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "first-long-name.dat", &first), 1,
                   "first found");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "second-long-name.dat", &second), 1,
                   "second found");
    data = fx_first_cluster(&first);
    fat32_free_chain(fx.vol, fx_first_cluster(&second));
    fx_same_file(&second, &first);
    TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx.vol, &second), 0, "second name shares the chain");

    TEST_ASSERT(fat32_fsck(fx.vol, 0) != 0, "read-only fsck reports the shared chain");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "second-long-name.dat"), data,
                   "and does not change it");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "fsck repairs it");
    TEST_ASSERT_EQ(fx_count_bound_long_name(&fx, FX_ROOT_CLUSTER, "first-long-name.dat"), 1u,
                   "the first name stays");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "second-long-name.dat"), 0u,
                   "the second is gone");
    TEST_ASSERT_EQ(fx_entry(&fx, second.run_cluster, second.run_offset / FX_ENTRY_SIZE)->name[0],
                   (uint8_t)0xE5, "along with its long-name run");
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, data) != FAT32_FREE, "and the data is kept");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "a second pass finds nothing");
    fx_close(&fx);
}

/* A directory node over the fixture's root, as the VFS holds one. */
static void fx_root_dir(struct fx_volume *fx, struct fat32_file *dir)
{
    memset(dir, 0, sizeof(*dir));
    dir->volume = fx->vol;
    dir->first_cluster = FX_ROOT_CLUSTER;
    dir->node.fs_data = dir;
    dir->node.type = VFS_DIRECTORY;
    dir->node.ops = &fat32_dir_ops;
}

/* Drop every cached sector and listing, so the next access reads the device. */
static void fx_cold(struct fx_volume *fx)
{
    scache_flush(fx->vol);
    scache_invalidate(fx->vol);
    fat32_dir_cache_invalidate(fx->vol);
    fx->vol->dir_cached_cluster = FAT32_DIR_CACHE_NONE;
    fx->paired_count = 0;
}

/* A FAT that cannot be read is an error, never the end of a chain. An
 * overwrite inside a three-cluster file used to read the failure as the end,
 * link a fresh cluster after the first one and cut the file's tail away; a
 * read used to report the end of the file. */
static void test_fat32_unreadable_fat_keeps_chain(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t data[1536];
    uint8_t out[4];
    uint32_t c0, c1, c2, free_before;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "big.bin"), 0, "file created");
    fx_file_from_entry(&fx, "big.bin", &f);
    for (uint32_t i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)i;
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, sizeof(data), data), (int)sizeof(data),
                   "three clusters written");
    c0 = f.first_cluster;
    c1 = fat32_get_fat_entry(fx.vol, c0);
    c2 = fat32_get_fat_entry(fx.vol, c1);
    TEST_ASSERT(c1 >= 2 && c1 < FAT32_EOC && c2 >= 2 && c2 < FAT32_EOC, "the file has three clusters");
    free_before = fx_free_clusters(&fx);

    fx_cold(&fx);
    fx.fail_read_lba = FX_RESERVED;     /* the FAT sector naming the file's clusters */
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 600, 2, (const uint8_t *)"zz"), -1,
                   "an overwrite past an unreadable FAT fails");
    TEST_ASSERT_EQ(fat32_file_ops.read(&f.node, 600, 2, out), -1,
                   "a read past an unreadable FAT fails, not the end of the file");
    fx.fail_read_lba = FX_NO_FAULT;
    fx_cold(&fx);
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, c0), c1, "the first link is unchanged");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, c1), c2, "and the second");
    TEST_ASSERT_EQ(fx_free_clusters(&fx), free_before, "no cluster was taken");
    TEST_ASSERT_EQ(fat32_file_ops.read(&f.node, 1534, 2, out), 2, "the tail reads back");
    TEST_ASSERT_EQ(out[0], (uint8_t)1534u, "with its bytes");
    fx_close(&fx);
}

/* A write past the end that stores no byte leaves the size: it used to record
 * the write's offset as the new end, so the file grew by a hole it never had. */
static void test_fat32_failed_write_past_end_keeps_size(void)
{
    struct fx_volume fx;
    struct fat32_file f;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "small.txt"), 0, "file created");
    fx_file_from_entry(&fx, "small.txt", &f);
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 3, (const uint8_t *)"abc"), 3, "three bytes");

    fx.vol->fsinfo_valid = 1;
    fx.vol->fsinfo_next_free = FX_FAR_CLUSTER;     /* the cluster the extension takes */
    scache_invalidate(fx.vol);
    /* The fresh cluster is written whole and never read, so the transfer that
     * fails is its write. */
    fx.fail_write_lba = cluster_to_sector(fx.vol, FX_FAR_CLUSTER);
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 1000, 2, (const uint8_t *)"zz"), -1,
                   "a write past the end that stores nothing fails");
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(f.file_size, 3u, "the size is unchanged");
    TEST_ASSERT_EQ(fx_size_on_disk(&fx, "small.txt"), 3u, "on disk too");
    fx_close(&fx);
}

/* A size is published only after every FAT link it covers is on disk, even
 * when the link was made by an earlier write whose flush failed: the retry
 * follows the cached link and grows nothing itself. */
static void test_fat32_size_waits_for_links_of_failed_write(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[512];
    const uint32_t *disk_fat;
    uint32_t a, b;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    disk_fat = (const uint32_t *)(fx.disk + FX_RESERVED * 512u);
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "grow.bin"), 0, "file created");
    fx_file_from_entry(&fx, "grow.bin", &f);
    memset(blk, 'g', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 512, blk), 512, "the first cluster is written");
    a = f.first_cluster;

    fx.fail_write_lba = FX_RESERVED + (a * 4u) / 512u;     /* the FAT sector the link lands in */
    (void)fat32_file_ops.write(&f.node, 512, 512, blk);
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx_size_on_disk(&fx, "grow.bin"), 512u, "a failed flush publishes no larger size");

    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 512, 512, blk), 512, "the retry lands");
    b = disk_fat[a] & 0x0FFFFFFFu;
    TEST_ASSERT_EQ(fx_size_on_disk(&fx, "grow.bin"), 1024u, "and publishes the size");
    TEST_ASSERT(b >= 2u && b < 0x0FFFFFF8u, "only after the FAT on disk links the second cluster");
    if (b >= 2u && b < 0x0FFFFFF8u)
        TEST_ASSERT_EQ(disk_fat[b] & 0x0FFFFFFFu, 0x0FFFFFFFu, "and ends the chain there");
    fx_close(&fx);
}

/* A file read in order, chunk after chunk, walks each FAT link once: every
 * chunk starts where the last stopped instead of at the first cluster. With
 * the cache cold before each chunk, a walk from the start reads every FAT
 * sector the file has crossed so far, again, for every chunk. */
static void test_fat32_sequential_read_walks_each_link_once(void)
{
    static uint8_t blk[4096], got[4096];
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;
    uint32_t off, i, chunks = 0, same = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "seq.bin", VFS_FILE), 0, "create");
    n = fat32_dir_ops.finddir(&root.node, "seq.bin");
    TEST_ASSERT(n != (struct vfs_node *)0, "lookup");
    if (!n) { fx_close(&fx); return; }
    for (off = 0; off < 400u * 512u; off += sizeof(blk)) {   /* 400 clusters, four FAT sectors */
        for (i = 0; i < sizeof(blk); i++)
            blk[i] = (uint8_t)((off + i) * 7u);
        TEST_ASSERT_EQ(fat32_file_ops.write(n, off, sizeof(blk), blk), (int)sizeof(blk), "written");
    }
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + 2u * FX_FAT_SECTORS;
    fx.watch_sectors = 0;
    for (off = 0; off < 400u * 512u; off += sizeof(got)) {
        fx_cold(&fx);
        TEST_ASSERT_EQ(fat32_file_ops.read(n, off, sizeof(got), got), (int)sizeof(got), "read");
        for (i = 0; i < sizeof(got); i++)
            same &= got[i] == (uint8_t)((off + i) * 7u);
        chunks++;
    }
    TEST_ASSERT(same, "every chunk reads back what was written");
    TEST_ASSERT(fx.watch_sectors <= chunks + 4u,
                "each chunk reads the FAT sector it continues in, and the next one it crosses into");
    fx_close(&fx);
}

/* Two readers taking turns in one file, each reading its own half in order,
 * keep their own places: each chunk walks only the links it reads. One shared
 * place made the upper reader walk from the lower one's, and the lower one
 * walk from the first cluster, on every turn. */
static void test_fat32_interleaved_reads_keep_their_places(void)
{
    static uint8_t blk[4096], got[4096];
    const uint32_t file_bytes = 1000u * 512u, half = 500u * 512u;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;
    uint32_t off, i, turn, reads = 0, same = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "two.bin", VFS_FILE), 0, "create");
    n = fat32_dir_ops.finddir(&root.node, "two.bin");
    TEST_ASSERT(n != (struct vfs_node *)0, "lookup");
    if (!n) { fx_close(&fx); return; }
    for (off = 0; off < file_bytes; off += sizeof(blk)) {   /* 1000 clusters, eight FAT sectors */
        for (i = 0; i < sizeof(blk); i++)
            blk[i] = (uint8_t)((off + i) * 13u);
        TEST_ASSERT_EQ(fat32_file_ops.write(n, off, sizeof(blk), blk), (int)sizeof(blk), "written");
    }
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + 2u * FX_FAT_SECTORS;
    fx.watch_sectors = 0;
    for (turn = 0; turn < 2u * 60u; turn++) {
        off = (turn & 1u) * half + (turn / 2u) * sizeof(got);
        fx_cold(&fx);
        TEST_ASSERT_EQ(fat32_file_ops.read(n, off, sizeof(got), got), (int)sizeof(got), "read");
        for (i = 0; i < sizeof(got); i++)
            same &= got[i] == (uint8_t)((off + i) * 13u);
        reads++;
    }
    TEST_ASSERT(same, "every chunk reads back what was written");
    /* One FAT sector a chunk, the sectors each reader crosses into, and the
     * one walk to the second reader's first place (about 4 + 4 + 4). */
    TEST_ASSERT(fx.watch_sectors <= reads + 16u,
                "each chunk reads the FAT sector its reader is in, and the next one it crosses into");
    fx_close(&fx);
}

/* Five readers taking turns, each reading its own fifth of a contiguous file
 * in order: the file is one run of clusters, so every reader starts at its
 * cluster with no walk. Places kept for recent readers alone (one per
 * reader, four of them) made the fifth evict one every turn. */
static void test_fat32_five_readers_walk_no_links(void)
{
    static uint8_t blk[4096], got[4096];
    const uint32_t file_bytes = 1000u * 512u, part = 200u * 512u;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;
    uint32_t off, i, turn, same = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "five.bin", VFS_FILE), 0, "create");
    n = fat32_dir_ops.finddir(&root.node, "five.bin");
    TEST_ASSERT(n != (struct vfs_node *)0, "lookup");
    if (!n) { fx_close(&fx); return; }
    for (off = 0; off < file_bytes; off += sizeof(blk)) {
        for (i = 0; i < sizeof(blk); i++)
            blk[i] = (uint8_t)((off + i) * 11u);
        TEST_ASSERT_EQ(fat32_file_ops.write(n, off, sizeof(blk), blk), (int)sizeof(blk), "written");
    }
    TEST_ASSERT_EQ(fat32_file_ops.read(n, file_bytes - 512u, 512u, got), 512, "one read learns the file");
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + 2u * FX_FAT_SECTORS;
    fx.watch_sectors = 0;
    for (turn = 0; turn < 5u * 24u; turn++) {
        off = (turn % 5u) * part + (turn / 5u) * sizeof(got);
        fx_cold(&fx);
        TEST_ASSERT_EQ(fat32_file_ops.read(n, off, sizeof(got), got), (int)sizeof(got), "read");
        for (i = 0; i < sizeof(got); i++)
            same &= got[i] == (uint8_t)((off + i) * 11u);
    }
    TEST_ASSERT(same, "every chunk reads back what was written");
    TEST_ASSERT_EQ(fx.watch_sectors, 0u, "no reader walks a FAT link of the run it reads in");
    fx_close(&fx);
}

/* Fill directory `dir` with `n` files named <c>NNN.TXT. */
static void fx_fill_dir(struct vfs_node *dir, char c, uint32_t first, uint32_t n)
{
    char name[9] = "X000.TXT";
    uint32_t i;

    name[0] = c;
    for (i = first; i < first + n; i++) {
        name[1] = (char)('0' + i / 100u);
        name[2] = (char)('0' + i / 10u % 10u);
        name[3] = (char)('0' + i % 10u);
        TEST_ASSERT_EQ(fat32_dir_ops.create(dir, name, VFS_FILE), 0, "filled");
    }
}

/* Two readers taking turns in the halves of a fragmented file (every other
 * cluster of the volume is the file's): each read walks only its own links,
 * because a read takes at most one place and moves it along the chain. A
 * read that took a new place at every break filled all eight with its own,
 * so the other reader walked from far back each time. */
static void fx_fragmented_readers(uint32_t readers)
{
    static uint8_t blk[512], got[4096];
    const uint32_t clusters = 1200u, part = (clusters / readers) * 512u;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *a, *b;
    uint32_t c, i, turn, off, before, far = 0, same = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "frag.bin", VFS_FILE), 0, "create");
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "pad.bin", VFS_FILE), 0, "create");
    a = fat32_dir_ops.finddir(&root.node, "frag.bin");
    b = fat32_dir_ops.finddir(&root.node, "pad.bin");
    TEST_ASSERT(a != (struct vfs_node *)0 && b != (struct vfs_node *)0, "lookup");
    if (!a || !b) { fx_close(&fx); return; }
    for (c = 0; c < clusters; c++) {
        for (i = 0; i < sizeof(blk); i++)
            blk[i] = (uint8_t)((c * 512u + i) * 13u);
        TEST_ASSERT_EQ(fat32_file_ops.write(a, c * 512u, 512u, blk), 512, "a cluster of the file");
        TEST_ASSERT_EQ(fat32_file_ops.write(b, c * 512u, 512u, blk), 512, "and one of the other");
    }
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + 2u * FX_FAT_SECTORS;
    fx.watch_sectors = 0;
    for (turn = 0; turn < readers * 16u; turn++) {
        off = (turn % readers) * part + (turn / readers) * sizeof(got);
        fx_cold(&fx);
        before = fx.watch_sectors;
        TEST_ASSERT_EQ(fat32_file_ops.read(a, off, sizeof(got), got), (int)sizeof(got), "read");
        for (i = 0; i < sizeof(got); i++)
            same &= got[i] == (uint8_t)((off + i) * 13u);
        /* A read's links (its 8 clusters and the one before) sit in at most
         * two FAT sectors; walking from another reader's place crosses more. */
        far += turn >= readers && fx.watch_sectors - before > 2u;
    }
    TEST_ASSERT(same, "every chunk reads back what was written");
    TEST_ASSERT_EQ(far, 0u, "no read walks past its own links");
    fx_close(&fx);
}

static void test_fat32_two_readers_in_a_fragmented_file(void)
{
    fx_fragmented_readers(2u);
}

/* Five readers keep five places: a read replaces the place it continued from. */
static void test_fat32_five_readers_in_a_fragmented_file(void)
{
    fx_fragmented_readers(5u);
}

/* Eight, as many as there are places: a seek that walks past another
 * reader's place on its way leaves it there. */
static void test_fat32_eight_readers_in_a_fragmented_file(void)
{
    fx_fragmented_readers(8u);
}

/* Lookups taking turns between a name in the first listing and one in the
 * second read only those two parts of a long directory: a miss goes back to
 * the first entry instead of reading the rest of the directory first. */
static void test_fat32_lookups_back_and_forth_read_two_parts(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    uint32_t turn, built, found = 0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    fx_fill_dir(&root.node, 'F', 0, 600u);
    built = fx.vol->dir_listings_built;
    for (turn = 0; turn < 20u; turn++)
        found += fat32_dir_ops.finddir(&root.node, (turn & 1u) ? "F129.TXT" : "F001.TXT") != 0;
    TEST_ASSERT_EQ(found, 20u, "every lookup finds its name");
    TEST_ASSERT(fx.vol->dir_listings_built - built <= 21u, "reading one part of the directory per turn");
    built = fx.vol->dir_listings_built;
    TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "F129.TXT") != 0, "a later name");
    built = fx.vol->dir_listings_built;
    TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "NONE.TXT") == 0, "a missing name is not found");
    TEST_ASSERT(fx.vol->dir_listings_built - built <= 5u, "reading each of the five parts once");
    built = fx.vol->dir_listings_built;
    TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "GONE.TXT") == 0, "another missing name");
    /* Under the volume's random key a 16-bit hash of 600 names matches a
     * missing one about one time in a hundred, which costs one window. */
    TEST_ASSERT(fx.vol->dir_listings_built - built <= 1u, "is answered by the index, reading at most one window");
    fx_close(&fx);
}

/* Opening every name of a long directory in its order reads each part of the
 * directory once: a lookup past the listing reads on from where it stopped,
 * never the parts before it again. */
static void test_fat32_ordered_opens_read_each_part_once(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    char name[9] = "F000.TXT";
    uint32_t i, built, found = 0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    fx_fill_dir(&root.node, 'F', 0, 600u);
    fat32_dir_cache_invalidate(fx.vol);
    built = fx.vol->dir_listings_built;
    for (i = 0; i < 600u; i++) {
        name[1] = (char)('0' + i / 100u);
        name[2] = (char)('0' + i / 10u % 10u);
        name[3] = (char)('0' + i % 10u);
        found += fat32_dir_ops.finddir(&root.node, name) != 0;
    }
    TEST_ASSERT_EQ(found, 600u, "every name opens");
    /* Five windows, the first read twice: once listed, once indexed. */
    TEST_ASSERT(fx.vol->dir_listings_built - built <= 6u, "reading each part of the directory once");
    fx_close(&fx);
}

/* Listing a long directory reads each part once also while memory for its index stays
 * short, and a change of a file's dates or attributes, or a replace of a file near the end
 * of it, reads no more of the directory than it needs. */
static void test_fat32_long_directory_costs(void)
{
    static const uint16_t late[] = { 'L', 'a', 't', 'e' }, early[] = { 'E', 'a', 'r', 'l' };
    const uint32_t dir = 3u, windows = 12u, per = 128u, one = 8u;   /* sectors a window */
    struct fx_volume fx;
    struct vfs_dirent de;
    struct fat32_file parent, *f;
    filetime_t when = { 0 };
    uint32_t i, listed = 0, built;
    uint64_t refused;

    TEST_ASSERT_EQ(fx_open_sized(&fx, 16384u, 8u), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_build_long_dir(&fx, dir, windows);
    fx_root_dir(&fx, &parent);
    parent.first_cluster = dir;
    refused = pmm_alloc_fail_injections_triggered();
    built = fx.vol->dir_listings_built;
    for (i = 0; i < windows * per; i++) {
        /* The index is made at the second window; its next page of hashes is refused, and
         * from then on the page after those a new index takes first. */
        if (i > per)
            pmm_alloc_fail_countdown_set(i < (FAT32_DIR_HASH_WINDOWS + 1u) * per ? 1u
                                                                               : FAT32_DIR_AT_PAGES + 2u);
        listed += fat32_dir_ops.readdir_entry(&parent.node, i, &de) == VFS_DIR_ENTRY;
    }
    pmm_alloc_fail_countdown_clear();
    TEST_ASSERT_EQ(listed, windows * per, "every entry is listed");
    TEST_ASSERT(pmm_alloc_fail_injections_triggered() > refused, "with index memory refused");
    TEST_ASSERT(fx.vol->dir_listings_built - built <= windows + 1u, "reading each part once");

    fat32_dir_index_release(fx.vol);
    f = (struct fat32_file *)fat32_dir_ops.finddir(&parent.node, "E0001500.DAT");
    TEST_ASSERT(f != NULL, "a file in the last part");
    if (!f) { fx_close(&fx); return; }
    fx.watch_lo = cluster_to_sector(fx.vol, dir);
    fx.watch_hi = cluster_to_sector(fx.vol, dir + windows);
    fx.watch_sectors = 0;
    when.seconds = 1700000000;
    TEST_ASSERT_EQ(fat32_set_times(fx.vol, f, (const filetime_t *)0, &when, (const filetime_t *)0), 0, "dated");
    TEST_ASSERT_EQ(fat32_set_attr(fx.vol, f, FAT32_ATTR_READ_ONLY), 0, "made read-only");
    TEST_ASSERT(fx.watch_sectors <= 1u, "from one read of the entry's own sector");
    TEST_ASSERT((fx_entry(&fx, dir + 11u, 1500u % per)->attr & FAT32_ATTR_READ_ONLY) != 0, "on the device");
    TEST_ASSERT_EQ(fat32_set_attr(fx.vol, f, FAT32_ATTR_ARCHIVE), 0, "and writable again");

    fat32_dir_index_release(fx.vol);
    fx_cold(&fx);
    f = (struct fat32_file *)fat32_dir_ops.finddir(&parent.node, "E0000001.DAT");
    TEST_ASSERT(f != NULL, "a file in the first part");
    if (!f) { fx_close(&fx); return; }
    f->node.ref_count = 1u;
    fx.watch_sectors = 0;
    TEST_ASSERT_EQ(fat32_rename_open(fx.vol, f, "E0001500.DAT", VFS_RENAME_REPLACE_EXISTING), 0, "replaces it");
    TEST_ASSERT(strcmp(f->node.name, "e0001500.dat") == 0, "and goes by its name, as it is listed");
    TEST_ASSERT(fx.watch_sectors <= (windows + 2u) * one, "from one walk of the directory");
    f->node.ref_count = 0;

    fx_cold(&fx);
    fx_plant_long(&fx, dir + windows - 2u, 10u, late, 4u, "LATE~1     ");
    fat32_dir_index_release(fx.vol);
    fx.watch_sectors = 0;
    refused = pmm_alloc_fail_injections_triggered();
    pmm_alloc_fail_countdown_set(1u);           /* no memory for the index */
    f = fat32_dir_listing_find(fx.vol, dir, "LATE~1");
    pmm_alloc_fail_countdown_clear();
    TEST_ASSERT(pmm_alloc_fail_injections_triggered() > refused, "the index is refused its memory");
    TEST_ASSERT(f && memcmp(f->sfn, "LATE~1     ", 11) == 0, "an 8.3 name near the end opens without an index");
    TEST_ASSERT(f && f == &fx.vol->dir_files[10], "from its own window");
    TEST_ASSERT_EQ(fx.watch_sectors, (windows + 1u) * one, "after one walk and that window");
    TEST_ASSERT_EQ(fat32_dir_ops.readdir_entry(&parent.node, fx.vol->dir_base + 10u, &de), VFS_DIR_ENTRY,
                   "and the listing goes on from there");
    TEST_ASSERT(strcmp(de.name, "Late") == 0, "in the right place");

    /* The index is refused its third page of hashes, at the ninth of the twelve windows. */
    fx_plant_long(&fx, dir + 1u, 10u, early, 4u, "EARL~1     ");
    for (i = 0; i < 3u; i++) {
        static const char *const names[] = { "NOWHERE.TXT", "LATE~1", "EARL~1" };

        fx_cold(&fx);
        fat32_dir_index_release(fx.vol);
        fx.watch_sectors = 0;
        refused = pmm_alloc_fail_injections_triggered();
        pmm_alloc_fail_countdown_set(FAT32_DIR_AT_PAGES + 3u);
        f = fat32_dir_listing_find(fx.vol, dir, names[i]);
        pmm_alloc_fail_countdown_clear();
        TEST_ASSERT(pmm_alloc_fail_injections_triggered() > refused, "an index is refused a later page");
        TEST_ASSERT(fx.watch_sectors <= (windows + 2u) * one, "and the windows it held are not walked again");
        TEST_ASSERT_EQ(f != NULL, i != 0, "only a name that is there is found");
        TEST_ASSERT(!f || f == &fx.vol->dir_files[10], "in its own window");
    }

    /* Nor when no page can be had at all until the lookup ends. */
    fx_cold(&fx);
    fat32_dir_index_release(fx.vol);
    TEST_ASSERT(fat32_dir_listing_find(fx.vol, dir, "E0000970.DAT") != NULL, "eight windows indexed");
    fx.watch_sectors = 0;
    refused = pmm_alloc_fail_injections_triggered();
    pmm_alloc_fail_max_injections_set(64u);     /* every page asked for, not only the next */
    pmm_alloc_fail_countdown_set(1u);
    f = fat32_dir_listing_find(fx.vol, dir, "NOWHERE.TXT");
    pmm_alloc_fail_countdown_clear();
    pmm_alloc_fail_max_injections_clear();
    refused = pmm_alloc_fail_injections_triggered() - refused;
    TEST_ASSERT(refused >= 1u && refused <= 2u, "the page is not asked for at every window");
    TEST_ASSERT(f == NULL, "a missing name is missing without memory too");
    TEST_ASSERT_EQ(fx.watch_sectors, 4u * one, "from the four windows that were not indexed");
    TEST_ASSERT_EQ(fx.vol->dir_index[0] ? fx.vol->dir_index[0]->windows : 0u, 8u, "and the index stays as it was");

    /* With every cached sector waiting to be written, a change still reads its sector once. */
    f = (struct fat32_file *)fat32_dir_ops.finddir(&parent.node, "E0000700.DAT");
    TEST_ASSERT(f != NULL, "a file in the middle");
    if (!f) { fx_close(&fx); return; }
    for (listed = 0; listed < 2u; listed++) {
        uint8_t sector[512];

        fx_cold(&fx);
        for (i = 0; i < SCACHE_SLOTS; i++) {
            uint32_t s = cluster_to_sector(fx.vol, 400u) + i;

            (void)fat32_read_sector(fx.vol, s, sector);
            (void)fat32_write_sector(fx.vol, s, sector);
        }
        fx.watch_sectors = 0;
        TEST_ASSERT_EQ(listed ? fat32_set_attr(fx.vol, f, FAT32_ATTR_ARCHIVE)
                              : fat32_set_times(fx.vol, f, (const filetime_t *)0, &when, (const filetime_t *)0),
                       0, "a change among unwritten sectors");
        TEST_ASSERT_EQ(fx.watch_sectors, 1u, "reads the entry's sector once");
    }
    fx_close(&fx);
}

/* Mount the fixture's root as a drive and open directory `dir` on it filled
 * with `n` files F000.TXT on: the drive letter, or 0 (then the test is done). */
static char fx_mount_filled(struct fx_volume *fx, struct fat32_file *root,
                            struct vfs_fs_driver *drv, const char *dir, uint32_t n,
                            struct vfs_node **opened)
{
    char path[16] = "Z:\\", letter = 0, c;
    uint32_t i;

    fx_root_dir(fx, root);
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root->node, dir, VFS_DIRECTORY), 0, "a directory");
    drv->ops = &fat32_dir_ops;
    drv->priv_data = (void *)0;
    for (c = 'Z'; c > 'C' && !letter; c--)
        if (vfs_mount(c, drv, &root->node) == 0)
            letter = c;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        return 0;
    }
    path[0] = letter;
    for (i = 0; dir[i] && i < 10u; i++)
        path[3 + i] = dir[i];
    path[3 + i] = 0;
    *opened = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(*opened != NULL, "the directory opens");
    if (!*opened) {
        (void)vfs_unmount(letter);
        return 0;
    }
    fx_fill_dir(*opened, 'F', 0, n);
    return letter;
}

/* Opening every file of a long subdirectory by its full path, in order: each
 * open looks the subdirectory up in the root and the name in it, and the
 * subdirectory's index survives the root's lookup, so each open reads two
 * windows, never the subdirectory from its first entry. */
static void test_fat32_path_opens_in_a_long_subdirectory(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *dir = NULL, *n;
    char path[] = "Z:\\SUB\\F000.TXT", letter;
    uint32_t i, built, opened = 0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    drv.name = "test-fat32-paths";
    letter = fx_mount_filled(&fx, &root, &drv, "SUB", 600u, &dir);
    if (!letter) { fx_close(&fx); return; }
    path[0] = letter;
    built = fx.vol->dir_listings_built;
    for (i = 0; i < 600u; i++) {
        path[8] = (char)('0' + i / 100u);
        path[9] = (char)('0' + i / 10u % 10u);
        path[10] = (char)('0' + i % 10u);
        n = vfs_open(path, VFS_O_READ);
        opened += n != NULL;
        if (n)
            vfs_close(n);
    }
    TEST_ASSERT_EQ(opened, 600u, "every file opens by its path");
    TEST_ASSERT(fx.vol->dir_listings_built - built <= 2u * 600u + 8u, "reading two windows an open");
    vfs_close(dir);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* A listing of a long directory, with a lookup of its first name after each
 * entry: the lookup reads the first window, and the listing goes back to its
 * own window through the index, not from the directory's first entry. */
static void test_fat32_listing_interleaved_with_lookups(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *dir = NULL;
    struct vfs_dirent de;
    char letter;
    uint32_t idx = 0, built, found = 0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    drv.name = "test-fat32-mixed";
    letter = fx_mount_filled(&fx, &root, &drv, "MIX", 600u, &dir);
    if (!letter) { fx_close(&fx); return; }
    TEST_ASSERT(fat32_dir_ops.finddir(dir, "F599.TXT") != 0, "the last name is found, indexing all");
    built = fx.vol->dir_listings_built;
    while (vfs_readdir_entry(dir, idx, &de) == VFS_DIR_ENTRY) {
        found += fat32_dir_ops.finddir(dir, "F001.TXT") != 0;
        idx++;
    }
    TEST_ASSERT_EQ(idx, 600u, "every entry is listed");
    TEST_ASSERT_EQ(found, 600u, "and every lookup finds its name");
    TEST_ASSERT(fx.vol->dir_listings_built - built <= 2u * 600u + 8u, "reading two windows a step");
    vfs_close(dir);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* Opening every file of a long subdirectory in order to overwrite it: each
 * truncation changes a size and a chain, never a name, so the subdirectory's
 * index stays and each open reads two windows. */
static void test_fat32_truncating_opens_keep_the_index(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *dir = NULL, *n;
    char path[] = "Z:\\TRN\\F000.TXT", letter;
    uint32_t i, built, opened = 0;
    const uint8_t byte = 0x5A;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    drv.name = "test-fat32-trunc";
    letter = fx_mount_filled(&fx, &root, &drv, "TRN", 600u, &dir);
    if (!letter) { fx_close(&fx); return; }
    path[0] = letter;
    for (i = 0; i < 600u; i++) {
        path[8] = (char)('0' + i / 100u);
        path[9] = (char)('0' + i / 10u % 10u);
        path[10] = (char)('0' + i % 10u);
        n = vfs_open(path, VFS_O_READ | VFS_O_WRITE);
        if (n) {
            (void)vfs_write(n, 0, 1u, &byte);
            vfs_close(n);
        }
    }
    built = fx.vol->dir_listings_built;
    for (i = 0; i < 600u; i++) {
        path[8] = (char)('0' + i / 100u);
        path[9] = (char)('0' + i / 10u % 10u);
        path[10] = (char)('0' + i % 10u);
        n = vfs_open(path, VFS_O_READ | VFS_O_WRITE | VFS_O_TRUNC);
        if (n) {
            opened += n->size == 0;
            vfs_close(n);
        }
    }
    TEST_ASSERT_EQ(opened, 600u, "every file opens empty");
    TEST_ASSERT(fx.vol->dir_listings_built - built <= 3u * 600u + 8u, "reading a few windows an open");
    vfs_close(dir);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* Deleting names from early windows of a long directory, then listing it with
 * a lookup of its first name after each entry: the index counts the names
 * each window lost, so the listing still goes back to its own window and
 * lists every remaining name once, in order. */
static void test_fat32_listing_after_deletes_with_lookups(void)
{
    static struct vfs_fs_driver drv;
    static const char *const gone[] = { "F010.TXT", "F130.TXT", "F131.TXT", "F300.TXT" };
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *dir = NULL;
    struct vfs_dirent de;
    char letter;
    uint32_t idx = 0, built, found = 0, ordered = 0, i, prev = 0, num;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    drv.name = "test-fat32-gone";
    letter = fx_mount_filled(&fx, &root, &drv, "GON", 600u, &dir);
    if (!letter) { fx_close(&fx); return; }
    TEST_ASSERT(fat32_dir_ops.finddir(dir, "F599.TXT") != 0, "the last name is found, indexing all");
    for (i = 0; i < 4u; i++)
        TEST_ASSERT_EQ(vfs_unlink_in(dir, gone[i]), 0, "an early name is deleted");
    built = fx.vol->dir_listings_built;
    while (vfs_readdir_entry(dir, idx, &de) == VFS_DIR_ENTRY) {
        num = (uint32_t)(de.name[1] - '0') * 100u + (uint32_t)(de.name[2] - '0') * 10u +
              (uint32_t)(de.name[3] - '0');
        ordered += idx == 0 || num > prev;
        prev = num;
        found += fat32_dir_ops.finddir(dir, "F001.TXT") != 0;
        idx++;
    }
    TEST_ASSERT_EQ(idx, 596u, "every remaining entry is listed");
    TEST_ASSERT_EQ(ordered, 596u, "once each, in order");
    TEST_ASSERT_EQ(found, 596u, "and every lookup finds its name");
    TEST_ASSERT(fx.vol->dir_listings_built - built <= 2u * 596u + 8u, "reading two windows a step");
    vfs_close(dir);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* Read entry `idx` of `dir`, a listing of F<nnn>.TXT names: 1 when there is
 * one, 0 at the end. *ordered goes 0 when its number is not above the one
 * before (*prev), so a name listed twice or out of order is caught. */
static uint32_t fx_count_listing_step(struct vfs_node *dir, uint32_t idx, uint32_t *prev, int *ordered)
{
    struct vfs_dirent de;
    uint32_t num;

    if (vfs_readdir_entry(dir, idx, &de) != VFS_DIR_ENTRY)
        return 0;
    num = (uint32_t)(de.name[1] - '0') * 100u + (uint32_t)(de.name[2] - '0') * 10u +
          (uint32_t)(de.name[3] - '0');
    if (idx != 0 && num <= *prev)
        *ordered = 0;
    *prev = num;
    return 1;
}

/* A lookup builds the first two windows of the index, a name in the second
 * is deleted, and the directory is then listed with a lookup of its first
 * name after each entry: the shortened window still ends where the third
 * starts, so the listing indexes the rest as it goes and reads two windows a
 * step. */
static void test_fat32_delete_in_partial_index_then_listing(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *dir = NULL;
    char letter;
    uint32_t idx = 0, built, found = 0, prev = 0;
    int ordered = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    drv.name = "test-fat32-part";
    letter = fx_mount_filled(&fx, &root, &drv, "PRT", 600u, &dir);
    if (!letter) { fx_close(&fx); return; }
    TEST_ASSERT(fat32_dir_ops.finddir(dir, "F130.TXT") != 0, "a name in the second window is found");
    TEST_ASSERT_EQ(vfs_unlink_in(dir, "F140.TXT"), 0, "a name of that window is deleted");
    built = fx.vol->dir_listings_built;
    while (fx_count_listing_step(dir, idx, &prev, &ordered)) {
        found += fat32_dir_ops.finddir(dir, "F001.TXT") != 0;
        idx++;
    }
    TEST_ASSERT_EQ(idx, 599u, "every remaining entry is listed");
    TEST_ASSERT(ordered, "once each, in order");
    TEST_ASSERT_EQ(found, 599u, "and every lookup finds its name");
    TEST_ASSERT(fx.vol->dir_listings_built - built <= 2u * 599u + 8u, "reading two windows a step");
    vfs_close(dir);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* Two long directories nobody looked a name up in, listed one entry each in
 * turn: each gets an index as its reader moves past its first window, so
 * every step reads the window it needs, never the directory from its start. */
static void test_fat32_two_listings_in_turn(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *a = NULL, *b = NULL;
    char path[] = "Z:\\TWB", letter;
    uint32_t idx = 0, built, na = 0, nb = 0, pa = 0, pb = 0;
    int oa = 1, ob = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    drv.name = "test-fat32-turns";
    letter = fx_mount_filled(&fx, &root, &drv, "TWA", 600u, &a);
    if (!letter) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "TWB", VFS_DIRECTORY), 0, "a second directory");
    path[0] = letter;
    b = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(b != NULL, "it opens");
    if (b) {
        fx_fill_dir(b, 'F', 0, 600u);
        fat32_dir_cache_invalidate(fx.vol);
        built = fx.vol->dir_listings_built;
        for (idx = 0; idx < 601u; idx++) {
            na += fx_count_listing_step(a, idx, &pa, &oa);
            nb += fx_count_listing_step(b, idx, &pb, &ob);
        }
        TEST_ASSERT_EQ(na, 600u, "the first lists every entry");
        TEST_ASSERT_EQ(nb, 600u, "and so does the second");
        TEST_ASSERT(oa && ob, "each in order");
        TEST_ASSERT(fx.vol->dir_listings_built - built <= 2u * 601u + 16u, "reading one window a step");
        vfs_close(b);
    }
    vfs_close(a);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* Watch the device reads of directory `dir`'s chain: the sectors from its
 * first cluster to its last. Each file created takes a cluster, so the range
 * holds the clusters of the files created in it too, which a listing never
 * reads; a caller keeps clusters it allocates later out of the range. */
static void fx_watch_dir(struct fx_volume *fx, struct vfs_node *dir)
{
    uint32_t first = ((struct fat32_file *)dir->fs_data)->first_cluster, c = first, last = first;

    while (c >= 2u && c < FAT32_EOC) {
        if (c > last)
            last = c;
        c = fat32_get_fat_entry(fx->vol, c);
    }
    fx->watch_lo = cluster_to_sector(fx->vol, first);
    fx->watch_hi = cluster_to_sector(fx->vol, last + 1u);
    fx->watch_sectors = 0;
}

/* A copy lists its source while it creates each file in another directory:
 * a create drops only its own directory's listing and index, so the source
 * reads one window a step, never its chain again from the start. */
static void test_fat32_copy_keeps_source_index(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *src = NULL, *dst;
    char path[] = "Z:\\DST", name[9] = "D000.TXT", letter;
    uint32_t idx, n = 0, prev = 0;
    int ordered = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    drv.name = "test-fat32-copy";
    letter = fx_mount_filled(&fx, &root, &drv, "SRC", 600u, &src);
    if (!letter) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "DST", VFS_DIRECTORY), 0, "a destination");
    path[0] = letter;
    dst = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(dst != NULL, "it opens");
    if (dst) {
        fx_watch_dir(&fx, src);
        for (idx = 0; idx < 601u; idx++) {
            if (!fx_count_listing_step(src, idx, &prev, &ordered))
                break;
            n++;
            name[1] = (char)('0' + idx / 100u);
            name[2] = (char)('0' + idx / 10u % 10u);
            name[3] = (char)('0' + idx % 10u);
            TEST_ASSERT_EQ(fat32_dir_ops.create(dst, name, VFS_FILE), 0, "a copy is created");
        }
        TEST_ASSERT_EQ(n, 600u, "the source lists every entry");
        TEST_ASSERT(ordered, "once each, in order");
        /* A window of 128 short names is 8 sectors, 9 when it straddles. */
        TEST_ASSERT(fx.watch_sectors <= 601u * 9u + 64u, "reading one window of it a step");
        vfs_close(dst);
    }
    vfs_close(src);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* A directory whose first 300 names were deleted, listed in turn with
 * another: its first window starts where its first live name does, so
 * refilling it does not read the deleted stretch again. */
static void test_fat32_window_skips_leading_deletes(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *a = NULL, *b;
    char path[] = "Z:\\SPB", name[9] = "F000.TXT", letter;
    uint32_t idx, na = 0, nb = 0, pa = 0, pb = 0;
    int oa = 1, ob = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    drv.name = "test-fat32-sparse";
    letter = fx_mount_filled(&fx, &root, &drv, "SPA", 600u, &a);
    if (!letter) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "SPB", VFS_DIRECTORY), 0, "a second directory");
    path[0] = letter;
    b = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(b != NULL, "it opens");
    if (b) {
        /* The second one is filled first, past the first one's clusters:
         * the deletes free clusters inside the watched range that nothing
         * then takes. */
        fx_fill_dir(b, 'F', 0, 600u);
        for (idx = 0; idx < 300u; idx++) {
            name[1] = (char)('0' + idx / 100u);
            name[2] = (char)('0' + idx / 10u % 10u);
            name[3] = (char)('0' + idx % 10u);
            TEST_ASSERT_EQ(fat32_dir_ops.unlink(a, name), 0, "a leading name is deleted");
        }
        fat32_dir_cache_invalidate(fx.vol);
        fx_watch_dir(&fx, a);
        for (idx = 0; idx < 601u; idx++) {
            na += fx_count_listing_step(a, idx, &pa, &oa);
            nb += fx_count_listing_step(b, idx, &pb, &ob);
        }
        TEST_ASSERT_EQ(na, 300u, "the sparse one lists its live names");
        TEST_ASSERT_EQ(nb, 600u, "and the other all of its");
        TEST_ASSERT(oa && ob, "each in order");
        /* 300 deleted short entries are 19 sectors before the first name. */
        TEST_ASSERT(fx.watch_sectors <= 301u * 9u + 64u, "reading one window a step, past no deletes");
        vfs_close(b);
    }
    vfs_close(a);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* Freeing a chain no longer moves fat_gen, so the nodes that proved it must
 * forget it themselves: a reader of the freed chain never walks runs into
 * clusters another file may now hold, and a reader of another file keeps
 * its place. */
static void test_fat32_freed_chain_is_forgotten(void)
{
    static uint8_t blk[2048];
    struct fx_volume fx;
    struct fat32_file root, *fa, *fb;
    struct vfs_node *a, *b;
    uint64_t gen;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "gone.bin", VFS_FILE), 0, "create");
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "kept.bin", VFS_FILE), 0, "create");
    a = fat32_dir_ops.finddir(&root.node, "gone.bin");
    b = fat32_dir_ops.finddir(&root.node, "kept.bin");
    TEST_ASSERT(a != (struct vfs_node *)0 && b != (struct vfs_node *)0, "lookup");
    if (!a || !b) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_file_ops.write(a, 0, sizeof(blk), blk), (int)sizeof(blk), "a file");
    TEST_ASSERT_EQ(fat32_file_ops.write(b, 0, sizeof(blk), blk), (int)sizeof(blk), "another");
    TEST_ASSERT_EQ(fat32_file_ops.read(a, 1536u, 512u, blk), 512, "a read proves runs of one");
    TEST_ASSERT_EQ(fat32_file_ops.read(b, 1536u, 512u, blk), 512, "and of the other");
    fa = (struct fat32_file *)a->fs_data;
    fb = (struct fat32_file *)b->fs_data;
    TEST_ASSERT(fa->read_valid != 0 && fb->read_valid != 0, "both hold runs");
    gen = fx.vol->fat_gen;
    fat32_lock(fx.vol);
    fat32_free_chain(fx.vol, fa->first_cluster);
    fat32_unlock(fx.vol);
    TEST_ASSERT_EQ(fx.vol->fat_gen, gen, "freeing a chain moves no generation");
    TEST_ASSERT(fa->read_valid == 0 && fa->read_end_valid == 0 && fa->chain_ok == 0,
                "the freed chain's reader forgets its runs, places and proof");
    TEST_ASSERT(fb->read_valid != 0, "the other reader keeps its runs");
    fx_close(&fx);
}

/* A fragmented file read in order while other files are deleted between the
 * reads: freeing their chains leaves the reader's place, so each read walks
 * only its own links, never the file from its first cluster. */
static void test_fat32_unrelated_frees_keep_reader_place(void)
{
    static uint8_t blk[512], got[4096];
    const uint32_t clusters = 1200u, others = 40u;
    char name[8] = "S00.TXT";
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *a, *b, *o;
    uint32_t c, i, turn, off, before, far = 0, same = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    for (i = 0; i < others; i++) {
        name[1] = (char)('0' + i / 10u);
        name[2] = (char)('0' + i % 10u);
        TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, name, VFS_FILE), 0, "another file");
        o = fat32_dir_ops.finddir(&root.node, name);
        TEST_ASSERT(o != (struct vfs_node *)0, "it opens");
        if (o)
            TEST_ASSERT_EQ(fat32_file_ops.write(o, 0, 512u, blk), 512, "with a cluster of its own");
    }
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "frag.bin", VFS_FILE), 0, "create");
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "pad.bin", VFS_FILE), 0, "create");
    a = fat32_dir_ops.finddir(&root.node, "frag.bin");
    b = fat32_dir_ops.finddir(&root.node, "pad.bin");
    TEST_ASSERT(a != (struct vfs_node *)0 && b != (struct vfs_node *)0, "lookup");
    if (!a || !b) { fx_close(&fx); return; }
    for (c = 0; c < clusters; c++) {
        for (i = 0; i < sizeof(blk); i++)
            blk[i] = (uint8_t)((c * 512u + i) * 13u);
        TEST_ASSERT_EQ(fat32_file_ops.write(a, c * 512u, 512u, blk), 512, "a cluster of the file");
        TEST_ASSERT_EQ(fat32_file_ops.write(b, c * 512u, 512u, blk), 512, "and one of the other");
    }
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + 2u * FX_FAT_SECTORS;
    for (turn = 0; turn <= others; turn++) {
        off = (100u + turn) * sizeof(got);
        if (turn > 0) {
            name[1] = (char)('0' + (turn - 1u) / 10u);
            name[2] = (char)('0' + (turn - 1u) % 10u);
            TEST_ASSERT_EQ(fat32_dir_ops.unlink(&root.node, name), 0, "another file is deleted");
        }
        fx_cold(&fx);
        fx.watch_sectors = 0;
        before = fx.watch_sectors;
        TEST_ASSERT_EQ(fat32_file_ops.read(a, off, sizeof(got), got), (int)sizeof(got), "read");
        for (i = 0; i < sizeof(got); i++)
            same &= got[i] == (uint8_t)((off + i) * 13u);
        /* A read's links sit in at most two FAT sectors; walking the file
         * from its first cluster crosses a dozen. */
        far += turn > 0 && fx.watch_sectors - before > 2u;
    }
    TEST_ASSERT(same, "every chunk reads back what was written");
    TEST_ASSERT_EQ(far, 0u, "no read walks the file again after a delete");
    fx_close(&fx);
}

/* A directory whose first name is followed by a long stretch of deleted
 * entries and then its other names: each listing step, taken in turn with
 * another directory, reads one window of it, never the deleted stretch again
 * to collect a window's worth of names. */
static void test_fat32_window_skips_inner_deletes(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *a = NULL, *b;
    char path[] = "Z:\\SPB", name[9] = "F000.TXT", letter;
    uint32_t idx, na = 0, nb = 0, pa = 0, pb = 0;
    int oa = 1, ob = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    drv.name = "test-fat32-inner";
    letter = fx_mount_filled(&fx, &root, &drv, "SPA", 900u, &a);
    if (!letter) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "SPB", VFS_DIRECTORY), 0, "a second directory");
    path[0] = letter;
    b = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(b != NULL, "it opens");
    if (b) {
        fx_fill_dir(b, 'F', 0, 600u);
        for (idx = 1; idx <= 600u; idx++) {
            name[1] = (char)('0' + idx / 100u);
            name[2] = (char)('0' + idx / 10u % 10u);
            name[3] = (char)('0' + idx % 10u);
            TEST_ASSERT_EQ(fat32_dir_ops.unlink(a, name), 0, "a name after the first is deleted");
        }
        fat32_dir_cache_invalidate(fx.vol);
        fx_watch_dir(&fx, a);
        for (idx = 0; idx < 601u; idx++) {
            na += fx_count_listing_step(a, idx, &pa, &oa);
            nb += fx_count_listing_step(b, idx, &pb, &ob);
        }
        TEST_ASSERT_EQ(na, 300u, "the sparse one lists its live names");
        TEST_ASSERT_EQ(nb, 600u, "and the other all of its");
        TEST_ASSERT(oa && ob, "each in order");
        /* A window is 8 sectors, 9 when it straddles; the deleted ones are
         * read once, to count them. */
        TEST_ASSERT(fx.watch_sectors <= 301u * 9u + 64u, "reading one window a step");
        vfs_close(b);
    }
    vfs_close(a);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* Two long directories listed in turn on a machine with no two free pages
 * side by side: their indexes are built from single pages, so each listing
 * step reads one window of its directory, never the windows before it. */
static void test_fat32_index_needs_no_contiguous_memory(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *a = NULL, *b;
    struct task *me = task_current();
    char path[] = "Z:\\FRB", letter;
    uint32_t idx, na = 0, nb = 0, pa = 0, pb = 0;
    int oa = 1, ob = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk || !me) { fx_close(&fx); return; }
    drv.name = "test-fat32-frag";
    letter = fx_mount_filled(&fx, &root, &drv, "FRA", 600u, &a);
    if (!letter) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "FRB", VFS_DIRECTORY), 0, "a second directory");
    path[0] = letter;
    b = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(b != NULL, "it opens");
    if (b) {
        fx_fill_dir(b, 'G', 0, 600u);
        fat32_dir_index_release(fx.vol);
        fat32_dir_cache_invalidate(fx.vol);
        fx_watch_dir(&fx, a);
        pmm_alloc_fail_runs_set(me, 2u);
        for (idx = 0; idx < 601u; idx++) {
            na += fx_count_listing_step(a, idx, &pa, &oa);
            nb += fx_count_listing_step(b, idx, &pb, &ob);
        }
        pmm_alloc_fail_runs_clear();
        TEST_ASSERT_EQ(na, 600u, "the first lists every name");
        TEST_ASSERT_EQ(nb, 600u, "and the second");
        TEST_ASSERT(oa && ob, "each in order");
        /* A window is 8 sectors, 9 when it straddles; with no index every
         * step reads again from the first window (about 13,000 sectors). */
        TEST_ASSERT(fx.watch_sectors <= 601u * 9u + 64u, "reading one window of it a step");
        vfs_close(b);
    }
    vfs_close(a);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* Reads a fragmented file in chunks, doing `act` to the volume before every
 * chunk but the first: the number of chunks whose read walked the file from
 * its first cluster again (more than the two FAT sectors a chunk's links sit
 * in). */
static uint32_t fx_reads_walked(struct fx_volume *fx, struct fat32_file *root, uint32_t turns,
                                void (*act)(struct fat32_file *root, uint32_t turn))
{
    static uint8_t blk[512], got[4096];
    const uint32_t clusters = 1200u;
    struct vfs_node *a, *b;
    uint32_t c, i, turn, off, before, far = 0, same = 1;

    TEST_ASSERT_EQ(fat32_dir_ops.create(&root->node, "frag.bin", VFS_FILE), 0, "create");
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root->node, "pad.bin", VFS_FILE), 0, "create");
    a = fat32_dir_ops.finddir(&root->node, "frag.bin");
    b = fat32_dir_ops.finddir(&root->node, "pad.bin");
    TEST_ASSERT(a != (struct vfs_node *)0 && b != (struct vfs_node *)0, "lookup");
    if (!a || !b)
        return ~0u;
    for (c = 0; c < clusters; c++) {
        for (i = 0; i < sizeof(blk); i++)
            blk[i] = (uint8_t)((c * 512u + i) * 13u);
        TEST_ASSERT_EQ(fat32_file_ops.write(a, c * 512u, 512u, blk), 512, "a cluster of the file");
        TEST_ASSERT_EQ(fat32_file_ops.write(b, c * 512u, 512u, blk), 512, "and one of the other");
    }
    fx->watch_lo = FX_RESERVED;
    fx->watch_hi = FX_RESERVED + 2u * FX_FAT_SECTORS;
    for (turn = 0; turn <= turns; turn++) {
        off = (100u + turn) * sizeof(got);
        if (turn > 0)
            act(root, turn - 1u);
        fx_cold(fx);
        fx->watch_sectors = 0;
        before = fx->watch_sectors;
        TEST_ASSERT_EQ(fat32_file_ops.read(a, off, sizeof(got), got), (int)sizeof(got), "read");
        for (i = 0; i < sizeof(got); i++)
            same &= got[i] == (uint8_t)((off + i) * 13u);
        far += turn > 0 && fx->watch_sectors - before > 2u;
    }
    TEST_ASSERT(same, "every chunk reads back what was written");
    return far;
}

/* Another directory grows by a cluster. */
static void fx_act_grow_dir(struct fat32_file *root, uint32_t turn)
{
    char name[10] = "G0000.TXT";
    struct vfs_node *g = fat32_dir_ops.finddir(&root->node, "GROW");
    uint32_t k;

    TEST_ASSERT(g != (struct vfs_node *)0, "the growing directory");
    if (!g)
        return;
    for (k = 0; k < FX_DIR_ENTRIES + 1u; k++) {
        name[1] = (char)('0' + turn / 10u);
        name[2] = (char)('0' + turn % 10u);
        name[3] = (char)('0' + k / 10u);
        name[4] = (char)('0' + k % 10u);
        TEST_ASSERT_EQ(fat32_dir_ops.create(g, name, VFS_FILE), 0, "a file in it");
    }
}

static void test_fat32_dir_growth_keeps_reader_place(void)
{
    struct fx_volume fx;
    struct fat32_file root;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "GROW", VFS_DIRECTORY), 0, "a directory");
    TEST_ASSERT_EQ(fx_reads_walked(&fx, &root, 20u, fx_act_grow_dir), 0u,
                   "no read walks the file again after another directory grows");
    fx_close(&fx);
}

/* Another file loses the tail of its chain. */
static void fx_act_cut_tail(struct fat32_file *root, uint32_t turn)
{
    char name[8] = "T00.TXT";
    struct vfs_node *o;

    name[1] = (char)('0' + turn / 10u);
    name[2] = (char)('0' + turn % 10u);
    o = fat32_dir_ops.finddir(&root->node, name);
    TEST_ASSERT(o != (struct vfs_node *)0, "another file");
    if (o)
        TEST_ASSERT_EQ(fat32_file_ops.truncate(o, 512u), 0, "loses all but its first cluster");
}

static void test_fat32_unrelated_truncate_keeps_reader_place(void)
{
    static uint8_t blk[1536];
    char name[8] = "T00.TXT";
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *o;
    uint32_t i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    for (i = 0; i < 20u; i++) {
        name[1] = (char)('0' + i / 10u);
        name[2] = (char)('0' + i % 10u);
        TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, name, VFS_FILE), 0, "another file");
        o = fat32_dir_ops.finddir(&root.node, name);
        TEST_ASSERT(o != (struct vfs_node *)0, "it opens");
        if (o)
            TEST_ASSERT_EQ(fat32_file_ops.write(o, 0, sizeof(blk), blk), (int)sizeof(blk),
                           "three clusters of its own");
    }
    TEST_ASSERT_EQ(fx_reads_walked(&fx, &root, 20u, fx_act_cut_tail), 0u,
                   "no read walks the file again after another file is truncated");
    fx_close(&fx);
}

/* Renaming files of one directory to their own short names leaves another
 * directory's listing and index: a reader listing it reads each window once. */
static void test_fat32_alias_rename_keeps_other_index(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *src = NULL, *oth;
    char path[] = "Z:\\OTH", lname[] = "long name 00.txt", alias[FAT32_MAX_NAME], letter;
    struct fat32_dirent_loc loc;
    uint32_t idx, n = 0, prev = 0, k = 0, oc, q;
    int ordered = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    drv.name = "test-fat32-alias";
    letter = fx_mount_filled(&fx, &root, &drv, "SRC", 600u, &src);
    if (!letter) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "OTH", VFS_DIRECTORY), 0, "another directory");
    path[0] = letter;
    oth = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(oth != NULL, "it opens");
    if (oth) {
        oc = ((struct fat32_file *)oth->fs_data)->first_cluster;
        for (k = 0; k < 20u; k++) {
            lname[10] = (char)('0' + k / 10u);
            lname[11] = (char)('0' + k % 10u);
            TEST_ASSERT_EQ(fat32_dir_ops.create(oth, lname, VFS_FILE), 0, "a long-named file");
        }
        fx_watch_dir(&fx, src);
        for (idx = 0, k = 0; idx < 601u; idx++) {
            if (!fx_count_listing_step(src, idx, &prev, &ordered))
                break;
            n++;
            if (idx % 30u == 0 && k < 20u) {
                lname[10] = (char)('0' + k / 10u);
                lname[11] = (char)('0' + k % 10u);
                k++;
                TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, oc, lname, &loc), 1, "it is found");
                fat32_short_name_to_str(loc.de.name, alias);
                for (q = 0; alias[q]; q++)      /* spelled as stored: no long name needed */
                    if (alias[q] >= 'a' && alias[q] <= 'z')
                        alias[q] = (char)(alias[q] - 32);
                TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, oc, lname, alias, 0), 0,
                               "renamed to its own short name");
            }
        }
        TEST_ASSERT_EQ(n, 600u, "the source lists every entry");
        TEST_ASSERT(ordered, "once each, in order");
        /* Its five windows are read once; losing its index at each rename
         * reads them again from the first (480 sectors). */
        TEST_ASSERT(fx.watch_sectors <= 6u * 9u + 16u, "reading each window of it once");
        vfs_close(oth);
    }
    vfs_close(src);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* A rename whose new name does not reach the device undoes its publish and
 * leaves another directory's listing and index: a reader listing it in turn
 * reads each window once. */
static void test_fat32_failed_publish_keeps_other_index(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *src = NULL, *oth;
    char path[] = "Z:\\OTH", from[] = "F00.TXT", to[] = "G00.TXT", letter;
    uint32_t idx, n = 0, prev = 0, k = 0, oc, fails = 0;
    int ordered = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    drv.name = "test-fat32-unpublish";
    letter = fx_mount_filled(&fx, &root, &drv, "SRC", 600u, &src);
    if (!letter) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "OTH", VFS_DIRECTORY), 0, "another directory");
    path[0] = letter;
    oth = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(oth != NULL, "it opens");
    if (oth) {
        oc = ((struct fat32_file *)oth->fs_data)->first_cluster;
        TEST_ASSERT_EQ(fat32_dir_ops.create(oth, from, VFS_FILE), 0, "a file to rename");
        /* A name allocated once clears what lies past the directory's end, so the
         * failing write below is the publish's own. */
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, oc, "a warm-up long name.txt"), 0, "a long name");
        TEST_ASSERT_EQ(fat32_delete_file_vol(fx.vol, oc, "a warm-up long name.txt"), 0, "deleted");
        fx_watch_dir(&fx, src);
        for (idx = 0; idx < 601u; idx++) {
            if (!fx_count_listing_step(src, idx, &prev, &ordered))
                break;
            n++;
            if (idx % 30u == 0 && k < 20u) {
                to[1] = (char)('0' + k / 10u);
                to[2] = (char)('0' + k % 10u);
                k++;
                TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "nothing else is waiting");
                fx.fail_write_lba = cluster_to_sector(fx.vol, oc);
                if (fat32_rename_vol(fx.vol, oc, from, to, 0) != 0)
                    fails++;
                fx.fail_write_lba = FX_NO_FAULT;
            }
        }
        TEST_ASSERT_EQ(fails, 20u, "each rename failed on the device");
        TEST_ASSERT(fat32_dir_listing_find(fx.vol, oc, from) != NULL, "the file keeps its name");
        TEST_ASSERT_EQ(n, 600u, "the source lists every entry");
        TEST_ASSERT(ordered, "once each, in order");
        /* Its five windows are read once; losing its index at each undone
         * publish reads them again from the first. */
        TEST_ASSERT(fx.watch_sectors <= 6u * 9u + 16u, "reading each window of it once");
        vfs_close(oth);
    }
    vfs_close(src);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* The directory `dir`, built on the disk as `clusters` clusters from `dir`
 * on, every entry a live empty file named E<7 digits> with its number. */
static void fx_build_long_dir(struct fx_volume *fx, uint32_t dir, uint32_t clusters)
{
    uint32_t *fat = (uint32_t *)(fx->disk + FX_RESERVED * 512u);
    uint32_t bpc = fx->vol->bpb.sectors_per_cluster * 512u, c, i, v, num = 0;
    int d;

    for (c = 0; c < clusters; c++) {
        uint8_t *base = fx->disk + (uint64_t)cluster_to_sector(fx->vol, dir + c) * 512u;

        fat[dir + c] = (c + 1u < clusters) ? dir + c + 1u : 0x0FFFFFFFu;
        fat[FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR + dir + c] = fat[dir + c];
        for (i = 0; i < bpc; i += 32u, num++) {
            struct fat32_dir_entry *de = (struct fat32_dir_entry *)(base + i);

            memset(de, 0, sizeof(*de));
            de->name[0] = 'E';
            for (v = num, d = 7; d >= 1; d--, v /= 10u)
                de->name[d] = (uint8_t)('0' + v % 10u);
            de->name[8] = 'D'; de->name[9] = 'A'; de->name[10] = 'T';
            de->attr = 0x20;
        }
    }
}

/* FAT allows a directory 65,536 entries: a full one refuses another name
 * rather than growing past what any FAT driver reads, and a longer one made
 * elsewhere still finds every name, past what its index can hold. */
static void test_fat32_directory_entry_limit(void)
{
    struct fx_volume fx;
    const uint32_t dir = 3u;
    uint32_t c, last = 0;

    /* 8 MiB in 4 KiB clusters: a 2 MiB directory is 512 of them. */
    TEST_ASSERT_EQ(fx_open_sized(&fx, 16384u, 8u), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_build_long_dir(&fx, dir, 512u);
    TEST_ASSERT(fat32_create_file_vol(fx.vol, dir, "MORE.TXT") != 0,
                "a full directory takes no more names");
    for (c = dir; c >= 2u && c < FAT32_EOC; c = fat32_get_fat_entry(fx.vol, c))
        last = c;
    TEST_ASSERT_EQ(last, dir + 511u, "and did not grow");
    TEST_ASSERT(fat32_dir_listing_find(fx.vol, dir, "E0065535.DAT") != NULL,
                "its last name is found");
    fx_close(&fx);

    TEST_ASSERT_EQ(fx_open_sized(&fx, 16384u, 8u), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_build_long_dir(&fx, dir, 514u);
    TEST_ASSERT(fat32_dir_listing_find(fx.vol, dir, "E0065700.DAT") != NULL,
                "a name past the limit is found");
    TEST_ASSERT(fat32_dir_listing_find(fx.vol, dir, "E0000003.DAT") != NULL,
                "and one in its first part");
    TEST_ASSERT(fat32_dir_listing_find(fx.vol, dir, "E0099999.DAT") == NULL,
                "a name it does not hold is not");
    fx_close(&fx);
}

/* FNV-1a over the case-folded name, its halves folded to 16 bits: a hash
 * anyone can compute, so names can be chosen to share one. */
static uint16_t fx_public_hash(const char *name)
{
    uint32_t h = 2166136261u;

    for (; *name; name++)
        h = (h ^ (uint8_t)((*name >= 'A' && *name <= 'Z') ? *name + 32 : *name)) * 16777619u;
    return (uint16_t)(h ^ (h >> 16));
}

/* A directory whose every window holds a name chosen to share a public
 * hash with a name it does not hold: looking that name up again and again
 * reads about one window each time, never every window. */
static void test_fat32_chosen_names_do_not_collide(void)
{
    struct fx_volume fx;
    const uint32_t dir = 3u, windows = 40u;
    const uint16_t target = fx_public_hash("missing.txt");
    char cand[13] = "c0000000.dat";
    uint32_t w = 0, u, v, i;
    int d;

    TEST_ASSERT_EQ(fx_open_sized(&fx, 16384u, 8u), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_build_long_dir(&fx, dir, windows);
    for (u = 0; w < windows && u < 10000000u; u++) {
        for (v = u, d = 7; d >= 1; d--, v /= 10u)
            cand[d] = (char)('0' + v % 10u);
        if (fx_public_hash(cand) == target) {
            uint8_t *de = fx.disk + (uint64_t)cluster_to_sector(fx.vol, dir + w) * 512u;

            for (i = 0; i < 8u; i++)
                de[i] = (uint8_t)(cand[i] - (cand[i] >= 'a' ? 32 : 0));
            w++;
        }
    }
    TEST_ASSERT_EQ(w, windows, "a chosen name for every window");
    TEST_ASSERT(fat32_dir_listing_find(fx.vol, dir, "E0005119.DAT") != NULL, "its last name is found");
    fx.watch_lo = cluster_to_sector(fx.vol, dir);
    fx.watch_hi = cluster_to_sector(fx.vol, dir + windows);
    fx.watch_sectors = 0;
    for (i = 0; i < 20u; i++)
        TEST_ASSERT(fat32_dir_listing_find(fx.vol, dir, "MISSING.TXT") == NULL, "the name it does not hold");
    /* Every chosen name matching would read all 40 windows a lookup, 6,400 sectors.
     * Under the volume's random key a chance match among 5,120 names is one in 10^6. */
    TEST_ASSERT(fx.watch_sectors <= 64u, "reading no window for the chosen names");
    fx_close(&fx);
}

/* A directory holding more entries than one listing lists every one of them,
 * in order, and every name in it opens: the listing moves on through it. */
static void test_fat32_long_directory_lists_and_opens_all(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *dir, *found;
    struct vfs_dirent de;
    char path[] = "Z:\\WIDE", letter = 0, c;
    uint32_t idx = 0, in_order = 1, built;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "WIDE", VFS_DIRECTORY), 0, "a directory");
    drv.name = "test-fat32-wide";
    drv.ops = &fat32_dir_ops;
    drv.priv_data = (void *)0;
    for (c = 'Z'; c > 'C' && !letter; c--)
        if (vfs_mount(c, &drv, &root.node) == 0)
            letter = c;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        fx_close(&fx);
        return;
    }
    path[0] = letter;
    dir = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(dir != NULL, "the directory opens");
    if (!dir) { (void)vfs_unmount(letter); fx_close(&fx); return; }
    fx_fill_dir(dir, 'F', 0, 300u);
    built = fx.vol->dir_listings_built;
    while (vfs_readdir_entry(dir, idx, &de) == VFS_DIR_ENTRY) {
        in_order &= de.name[1] == (char)('0' + idx / 100u) &&
                    de.name[2] == (char)('0' + idx / 10u % 10u) &&
                    de.name[3] == (char)('0' + idx % 10u);
        idx++;
    }
    TEST_ASSERT_EQ(idx, 300u, "every entry is listed");
    TEST_ASSERT(in_order, "in the order the directory holds them");
    TEST_ASSERT_EQ(fx.vol->dir_listings_built - built, 3u, "reading each part of it once");
    found = fat32_dir_ops.finddir(dir, "F299.TXT");
    TEST_ASSERT(found != (struct vfs_node *)0, "the last name opens");
    found = fat32_dir_ops.finddir(dir, "F000.TXT");
    TEST_ASSERT(found != (struct vfs_node *)0, "and so does the first, after it");
    found = fat32_dir_ops.finddir(dir, "F300.TXT");
    TEST_ASSERT(found == (struct vfs_node *)0, "a name it does not hold is not found");
    vfs_close(dir);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* The BlackBox log cleanup shape: entries it keeps ahead of a long run it
 * deletes, so it deletes at one index again and again. Each delete keeps the
 * listing, and the listing moves on once a listing's worth is gone. */
static void test_fat32_selective_cleanup_reads_each_part_once(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *dir;
    struct vfs_dirent de;
    char path[] = "Z:\\LOGS", letter = 0, c;
    uint32_t idx = 0, deleted = 0, kept = 0, built;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "LOGS", VFS_DIRECTORY), 0, "a directory");
    drv.name = "test-fat32-logs";
    drv.ops = &fat32_dir_ops;
    drv.priv_data = (void *)0;
    for (c = 'Z'; c > 'C' && !letter; c--)
        if (vfs_mount(c, &drv, &root.node) == 0)
            letter = c;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        fx_close(&fx);
        return;
    }
    path[0] = letter;
    dir = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(dir != NULL, "the directory opens");
    if (!dir) { (void)vfs_unmount(letter); fx_close(&fx); return; }
    fx_fill_dir(dir, 'K', 0, 127u);                    /* kept */
    fx_fill_dir(dir, 'R', 0, 128u);                    /* rotated logs, deleted */
    built = fx.vol->dir_listings_built;
    while (vfs_readdir_entry(dir, idx, &de) == VFS_DIR_ENTRY) {
        if (de.name[0] == 'R' || de.name[0] == 'r') {
            if (vfs_unlink_in(dir, de.name) != 0)
                break;
            deleted++;
            continue;                                  /* the same index again */
        }
        kept++;
        idx++;
    }
    TEST_ASSERT_EQ(deleted, 128u, "every rotated log is deleted");
    TEST_ASSERT_EQ(kept, 127u, "and every other entry kept");
    TEST_ASSERT(fx.vol->dir_listings_built - built <= 3u,
                "reading each part of the directory a bounded number of times, not once per delete");
    vfs_close(dir);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* A cleanup that empties a directory larger than one listing reads each part
 * of the directory once: a delete keeps the listing, and reading past it
 * reads on from where it stopped. A name past the listing is still found. */
static void test_fat32_full_listing_kept_across_deletes(void)
{
    static struct vfs_fs_driver drv;
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *big, *late;
    struct vfs_dirent de;
    char name[9] = "F000.TXT", path[] = "Z:\\HUGE";
    char letter = 0, c;
    uint32_t i, built, deleted = 0, in_order = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "HUGE", VFS_DIRECTORY), 0, "a directory");
    drv.name = "test-fat32-huge";
    drv.ops = &fat32_dir_ops;
    drv.priv_data = (void *)0;
    for (c = 'Z'; c > 'C' && !letter; c--)
        if (vfs_mount(c, &drv, &root.node) == 0)
            letter = c;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        fx_close(&fx);
        return;
    }
    path[0] = letter;
    big = vfs_open(path, VFS_O_READ);
    TEST_ASSERT(big != NULL, "the directory opens");
    if (!big) { (void)vfs_unmount(letter); fx_close(&fx); return; }
    for (i = 0; i < 200u; i++) {                       /* more than one listing holds */
        name[1] = (char)('0' + i / 100u);
        name[2] = (char)('0' + i / 10u % 10u);
        name[3] = (char)('0' + i % 10u);
        TEST_ASSERT_EQ(fat32_dir_ops.create(big, name, VFS_FILE), 0, "filled");
    }
    TEST_ASSERT_EQ(vfs_readdir_entry(big, 0, &de), VFS_DIR_ENTRY, "the listing is read");
    TEST_ASSERT_EQ(vfs_unlink_in(big, "F000.TXT"), 0, "the first file goes");
    late = fat32_dir_ops.finddir(big, "F128.TXT");
    TEST_ASSERT(late != (struct vfs_node *)0, "a name just past the shortened listing is found");
    deleted = 1;
    built = fx.vol->dir_listings_built;
    while (vfs_readdir_entry(big, 0, &de) == VFS_DIR_ENTRY) {
        name[1] = (char)('0' + deleted / 100u);
        name[2] = (char)('0' + deleted / 10u % 10u);
        name[3] = (char)('0' + deleted % 10u);
        in_order &= fat32_strcasecmp(de.name, name);
        if (vfs_unlink_in(big, de.name) != 0)
            break;
        deleted++;
    }
    TEST_ASSERT(in_order, "the listing gives the names in order as files go");
    TEST_ASSERT_EQ(deleted, 200u, "every file is deleted");
    /* The lookup of F128 moved the listing past the first entries; the loop
     * reads the first ones again at most once (the index takes it straight
     * back when it can), then the rest once. */
    TEST_ASSERT(fx.vol->dir_listings_built - built <= 2u, "reading each part of the directory once");
    vfs_close(big);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* A fragmented chain is freed in cluster order: each FAT sector of each copy is
 * written back once and loaded once more after the walk that checks the chain.
 * Freed in chain order, a chain that cycles through more FAT sectors than the
 * sector cache holds reloaded them per fragment (and, on a FAT larger than the
 * cache, wrote them back per fragment). This fixture's whole FAT fits the cache,
 * so dirty data sectors take part of it, as the rest of a busy volume does. */
static void test_fat32_free_fragmented_chain_sector_order(void)
{
    static uint8_t blk[512];
    struct fx_volume fx;
    uint32_t *fat1, *fat2;
    uint32_t chain[64], i, n = 0, pass;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fat1 = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    fat2 = (uint32_t *)(fx.disk + (FX_RESERVED + FX_FAT_SECTORS) * 512u);
    for (pass = 0; pass < 2u; pass++)
        for (i = 0; i < FX_FAT_SECTORS / 2u; i++) {
            chain[n++] = i * 128u + 10u + pass;                          /* a low FAT sector */
            chain[n++] = (i + FX_FAT_SECTORS / 2u) * 128u + 10u + pass;  /* then a high one */
        }
    for (i = 0; i < n; i++) {
        uint32_t v = (i + 1u < n) ? chain[i + 1u] : 0x0FFFFFFFu;

        fat1[chain[i]] = v;
        fat2[chain[i]] = v;
    }
    fx_cold(&fx);
    memset(blk, 'd', sizeof(blk));
    for (i = 0; i < 40u; i++)                                   /* past every chain cluster's data */
        (void)fat32_write_sector(fx.vol, FX_SECTORS - 1u - i, blk);
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + 2u * FX_FAT_SECTORS;
    fx.watch_sectors = 0;
    fx.watch_writes = 0;
    fat32_free_chain(fx.vol, chain[0]);
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "the release reaches the device");
    TEST_ASSERT_EQ(fx.vol->needs_repair, 0, "a whole chain needs no repair");
    for (i = 0; i < n && fat1[chain[i]] == 0u && fat2[chain[i]] == 0u; i++)
        ;
    TEST_ASSERT_EQ(i, n, "every cluster is free in both FAT copies");
    TEST_ASSERT(fx.watch_writes <= 2u * FX_FAT_SECTORS, "each FAT sector is written back once per copy");
    TEST_ASSERT(fx.watch_sectors <= n + 2u * FX_FAT_SECTORS,
                "and read once per link by the walk that checks the chain, then once per sector and copy");
    fx_close(&fx);
}

/* A chain of 620 fragments (more runs than one chunk holds) on a FAT of 64
 * sectors, both copies twice what the sector cache holds, freed on a machine
 * with no two free pages side by side: the release still goes sector by
 * sector, never back to chain order, which evicts and writes back a FAT
 * sector once per fragment. */
static void test_fat32_free_long_chain_without_contiguous_memory(void)
{
    static uint32_t chain[640];
    const uint32_t fat_sectors = 64u;
    struct fx_volume fx;
    struct task *me = task_current();
    uint32_t *fat1, *fat2;
    uint32_t i, n = 0, pass;

    TEST_ASSERT_EQ(fx_open_sized(&fx, 8192u, 1u), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk || !me) { fx_close(&fx); return; }
    fx.vol->bpb.fat_size_sectors = fat_sectors;
    fx.vol->bpb.first_data_sector = FX_RESERVED + 2u * fat_sectors;
    fat1 = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    fat2 = fat1 + fat_sectors * FAT32_ENTRIES_PER_SECTOR;
    memset(fat1 + FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR, 0, 3u * sizeof(uint32_t));
    fat2[0] = fat1[0]; fat2[1] = fat1[1]; fat2[FX_ROOT_CLUSTER] = fat1[FX_ROOT_CLUSTER];
    for (pass = 0; pass < 10u; pass++)
        for (i = 0; i < 31u; i++) {
            chain[n++] = i * 128u + 10u + 2u * pass;            /* a low FAT sector */
            chain[n++] = (i + 31u) * 128u + 10u + 2u * pass;    /* then a high one */
        }
    for (i = 0; i < n; i++) {
        uint32_t v = (i + 1u < n) ? chain[i + 1u] : 0x0FFFFFFFu;

        fat1[chain[i]] = v;
        fat2[chain[i]] = v;
    }
    fx_cold(&fx);
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + 2u * fat_sectors;
    fx.watch_writes = 0;
    pmm_alloc_fail_runs_set(me, 2u);
    fat32_free_chain(fx.vol, chain[0]);
    pmm_alloc_fail_runs_clear();
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "the release reaches the device");
    for (i = 0; i < n && fat1[chain[i]] == 0u && fat2[chain[i]] == 0u; i++)
        ;
    TEST_ASSERT_EQ(i, n, "every cluster is free in both FAT copies");
    TEST_ASSERT(fx.watch_writes <= 2u * fat_sectors, "each FAT sector is written back once per copy");
    fx_close(&fx);
}

/* A FAT sector that cannot be read ends an allocation at once: retried for
 * each of its entries, it cost one device read per cluster under the lock. */
static void test_fat32_alloc_stops_on_unreadable_fat(void)
{
    struct fx_volume fx;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.vol->fsinfo_next_free = 3u;
    scache_invalidate(fx.vol);
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + 2u * FX_FAT_SECTORS;
    fx.watch_sectors = 0;
    fx.fail_read_lba = FX_RESERVED;
    TEST_ASSERT_EQ(fat32_alloc_cluster(fx.vol), 0u, "no cluster comes from an unreadable FAT");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT(fx.watch_sectors <= 2u, "and the FAT sector is tried once, not once per entry");
    fx_close(&fx);
}

/* With the sector cache full of dirty sectors whose write-back fails, a FAT
 * sector cannot be cached and is read around the cache; an allocation still
 * reads each once, not once per entry, and the one it takes from twice more. */
static void test_fat32_alloc_reads_fat_sector_once_uncached(void)
{
    struct fx_volume fx;
    static uint8_t blk[512];
    uint32_t *disk_fat;
    uint32_t k;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    for (k = 2; k < 128u; k++)
        disk_fat[k] = 0x0FFFFFFFu;               /* the first FAT sector is full */
    scache_invalidate(fx.vol);
    memset(blk, 'd', sizeof(blk));
    for (k = 0; k < SCACHE_SLOTS; k++)
        (void)fat32_write_sector(fx.vol, FX_SECTORS - 1u - k, blk);
    fx.fail_write_lba = FX_SECTORS - SCACHE_SLOTS;    /* no dirty sector can be written back */
    fx.fail_write_more = SCACHE_SLOTS - 1u;
    fx.vol->fsinfo_next_free = 2u;
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + FX_FAT_SECTORS;
    fx.watch_sectors = 0;
    TEST_KLOG_EXPECT("fat32", "Write-back of sector");
    TEST_ASSERT_EQ(fat32_alloc_cluster(fx.vol), 0u,
                   "the allocation cannot be recorded through the stuck cache, so none is made");
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT(fx.watch_sectors <= 4u, "each FAT sector is read once, the found one also to prove and to record it");
    fx_close(&fx);
}

/* A free count that cannot read the FAT is unknown, not a smaller number, and
 * reads the bad sector once. */
static void test_fat32_free_count_unknown_on_unreadable_fat(void)
{
    struct fx_volume fx;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    scache_invalidate(fx.vol);
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + FX_FAT_SECTORS;
    fx.watch_sectors = 0;
    fx.fail_read_lba = FX_RESERVED + 1u;
    TEST_ASSERT_EQ(fat32_count_free_clusters(fx.vol), (uint32_t)FSINFO_UNKNOWN, "the count is unknown");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT(fx.watch_sectors <= 2u, "and the bad sector was tried once");
    fx_close(&fx);
}

/* Free space that cannot be counted is reported unknown, never as a full
 * volume: the boot-time BlackBox cleanup deletes logs on a full one. */
static void test_fat32_free_bytes_unknown_is_not_full(void)
{
    struct fx_volume fx;
    uint64_t bytes = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.vol->fsinfo_free_count = FSINFO_UNKNOWN;
    scache_invalidate(fx.vol);
    fx.fail_read_lba = FX_RESERVED + 1u;
    TEST_ASSERT_EQ(fat32_get_free_bytes(fx.vol, &bytes), -1, "free space over an unreadable FAT is unknown");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(bytes, 0u, "with nothing to read as a size");
    TEST_ASSERT_EQ(fat32_get_free_bytes(fx.vol, &bytes), 0, "and known again once the FAT reads");
    TEST_ASSERT(bytes > 0u, "as a real amount");
    fx_close(&fx);
}

/* Freeing a cyclic chain whose entries cannot be cleared (the FAT cache is
 * stuck behind a failed write-back) ends, and counts nothing as freed. */
static void test_fat32_free_chain_cycle_with_stuck_cache_ends(void)
{
    struct fx_volume fx;
    static uint8_t blk[512];
    uint32_t *disk_fat;
    uint32_t k, before;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[200] = 200u;                          /* a chain that loops on itself */
    scache_invalidate(fx.vol);
    memset(blk, 'd', sizeof(blk));
    for (k = 0; k < SCACHE_SLOTS; k++)
        (void)fat32_write_sector(fx.vol, FX_SECTORS - 1u - k, blk);
    fx.fail_write_lba = FX_SECTORS - SCACHE_SLOTS;
    fx.fail_write_more = SCACHE_SLOTS - 1u;
    fx.vol->fsinfo_free_count = 100u;
    before = fx.vol->fsinfo_free_count;
    TEST_KLOG_EXPECT("fat32", "Write-back of sector");
    fat32_free_chain(fx.vol, 200u);
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx.vol->fsinfo_free_count, before, "the release ends, counting nothing it could not clear");
    fx_close(&fx);
}

/* After an unclean unmount the FSInfo free count missed what happened since
 * (and what fsck freed): the mount recounts it instead of trusting it. */
static void test_fat32_untrusted_fsinfo_count_is_recounted(void)
{
    struct fx_volume fx;
    uint8_t *fsi;
    uint32_t real;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.vol->bpb.fs_info_sector = 1u;
    fsi = fx.disk + 512u;
    *(uint32_t *)(fsi + 0) = FSINFO_LEAD_SIG;
    *(uint32_t *)(fsi + 484) = FSINFO_STRUCT_SIG;
    *(uint32_t *)(fsi + 488) = 5u;                   /* stale: the volume is nearly empty */
    *(uint32_t *)(fsi + 492) = 3u;
    *(uint32_t *)(fsi + 508) = FSINFO_TRAIL_SIG;
    real = fat32_count_free_clusters(fx.vol);
    scache_invalidate(fx.vol);
    fat32_load_fsinfo(fx.vol, 1, FSINFO_UNKNOWN);
    TEST_ASSERT_EQ(fx.vol->fsinfo_free_count, 5u, "a clean mount takes the FSInfo count");
    scache_invalidate(fx.vol);
    fat32_load_fsinfo(fx.vol, 0, FSINFO_UNKNOWN);
    TEST_ASSERT_EQ(fx.vol->fsinfo_free_count, real, "an unclean one counts the FAT instead");
    TEST_ASSERT_EQ(fx.vol->fsinfo_dirty, 1, "and writes the count back");
    fx_close(&fx);
}

/* Shrinking a file whose chain loops back frees none of it: the tail would
 * have freed the cluster the entry keeps. */
static void test_fat32_shrink_cyclic_chain_frees_nothing(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[1024];
    uint32_t *disk_fat;
    uint32_t a, b;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "cyc.bin"), 0, "file created");
    fx_file_from_entry(&fx, "cyc.bin", &f);
    memset(blk, 'c', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, sizeof(blk), blk), (int)sizeof(blk), "two clusters written");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "FAT on disk");
    a = f.first_cluster;
    b = disk_fat[a] & 0x0FFFFFFFu;
    TEST_ASSERT(b >= 2u && b < 0x0FFFFFF8u, "the file has a second cluster");
    if (b < 2u || b >= 0x0FFFFFF8u) { fx_close(&fx); return; }
    disk_fat[b] = a;                                  /* the tail loops back to the head */
    scache_invalidate(fx.vol);
    TEST_ASSERT_EQ(fat32_truncate(fx.vol, FX_ROOT_CLUSTER, "cyc.bin", 512u), 0, "the shrink is committed");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "and its FAT is on disk");
    {
        struct fat32_dirent_loc loc;

        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "cyc.bin", &loc), 1, "the file remains");
        TEST_ASSERT_EQ(loc.de.file_size, 512u, "at its new size");
        TEST_ASSERT_EQ(((uint32_t)loc.de.first_cluster_hi << 16) | loc.de.first_cluster_lo, a,
                       "on its first cluster");
    }
    TEST_ASSERT_EQ(disk_fat[a] & 0x0FFFFFFFu, b, "the kept cluster still links as it did");
    TEST_ASSERT_EQ(disk_fat[b] & 0x0FFFFFFFu, a, "and nothing of the corrupt chain is freed");
    fx_close(&fx);
}

/* Releasing a chain that loops back counts each cluster once. */
static void test_fat32_free_chain_cycle_counts_once(void)
{
    struct fx_volume fx;
    uint32_t *disk_fat;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[300] = 301u;
    disk_fat[301] = 300u;
    scache_invalidate(fx.vol);
    fx.vol->fsinfo_free_count = 100u;
    fat32_free_chain(fx.vol, 300u);
    TEST_ASSERT_EQ(fx.vol->fsinfo_free_count, 102u, "two clusters released, two counted");
    fx_close(&fx);
}

/* A free count found by a scan is kept: the next query reads no FAT. */
static void test_fat32_free_bytes_keeps_a_scan(void)
{
    struct fx_volume fx;
    uint64_t first = 0, second = 0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.vol->fsinfo_free_count = FSINFO_UNKNOWN;
    TEST_ASSERT_EQ(fat32_get_free_bytes(fx.vol, &first), 0, "the first query scans");
    scache_invalidate(fx.vol);
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + 2u * FX_FAT_SECTORS;
    fx.watch_sectors = 0;
    TEST_ASSERT_EQ(fat32_get_free_bytes(fx.vol, &second), 0, "the second query answers");
    TEST_ASSERT_EQ(second, first, "with the same amount");
    TEST_ASSERT_EQ(fx.watch_sectors, 0u, "without reading the FAT again");
    fx_close(&fx);
}

/* A dirty marker that cannot be read is not a clean one. */
static void test_fat32_unreadable_dirty_marker_is_dirty(void)
{
    struct fx_volume fx;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    scache_invalidate(fx.vol);
    fx.fail_read_lba = FX_RESERVED;                  /* the FAT sector holding FAT[1] */
    fat32_read_dirty_marker(fx.vol);
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx.vol->volume_dirty, 1, "the volume is repaired, not trusted");
    fx_close(&fx);
}

/* A FAT update that changed one copy and failed on the other leaves the free
 * count unknown, on release and on allocation alike. */
static void test_fat32_partial_fat_update_unknowns_count(void)
{
    struct fx_volume fx;
    uint32_t *disk_fat;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[300] = 0x0FFFFFFFu;
    disk_fat[FX_FAT_SECTORS * 128u + 300u] = 0x0FFFFFFFu;
    scache_invalidate(fx.vol);
    fx.vol->fsinfo_free_count = 100u;
    fx.fail_read_lba = FX_RESERVED + FX_FAT_SECTORS + 300u / 128u;   /* the second FAT's copy */
    fat32_free_chain(fx.vol, 300u);
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx.vol->fsinfo_free_count, (uint32_t)FSINFO_UNKNOWN, "a half-done release leaves it unknown");

    scache_invalidate(fx.vol);
    fx.vol->fsinfo_free_count = 100u;
    fx.vol->fsinfo_next_free = 400u;
    fx.fail_read_lba = FX_RESERVED + FX_FAT_SECTORS + 400u / 128u;
    TEST_ASSERT_EQ(fat32_alloc_cluster(fx.vol), 0u, "the allocation fails");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx.vol->fsinfo_free_count, (uint32_t)FSINFO_UNKNOWN, "and leaves the count unknown");
    fx_close(&fx);
}

/* fsck reads every FAT entry, so its count is the free count, and a mount
 * after a repair takes it without counting the FAT again. */
static void test_fat32_fsck_count_is_kept_for_mount(void)
{
    struct fx_volume fx;
    uint32_t real;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    real = fat32_count_free_clusters(fx.vol);
    fx.vol->fsinfo_free_count = FSINFO_UNKNOWN;
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "the repair pass completes");
    TEST_ASSERT_EQ(fx.vol->fsinfo_free_count, real, "with the free count of the FAT");
    scache_invalidate(fx.vol);
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + 2u * FX_FAT_SECTORS;
    fx.watch_sectors = 0;
    fat32_load_fsinfo(fx.vol, 0, 1234u);
    TEST_ASSERT_EQ(fx.vol->fsinfo_free_count, 1234u, "the mount takes the count it is given");
    TEST_ASSERT_EQ(fx.watch_sectors, 0u, "without reading the FAT");
    fx_close(&fx);
}

/* A shrink frees exactly the tail it validated, and counts it. */
static void test_fat32_shrink_frees_recorded_tail(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[2048];
    uint32_t *disk_fat;
    uint32_t a, c, n = 0, before;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "four.bin"), 0, "file created");
    fx_file_from_entry(&fx, "four.bin", &f);
    memset(blk, 'f', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, sizeof(blk), blk), (int)sizeof(blk), "four clusters written");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "FAT on disk");
    a = f.first_cluster;
    fx.vol->fsinfo_free_count = 100u;
    before = fx.vol->fsinfo_free_count;
    TEST_ASSERT_EQ(fat32_truncate(fx.vol, FX_ROOT_CLUSTER, "four.bin", 512u), 0, "shrunk to one cluster");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "and on disk");
    TEST_ASSERT_EQ(disk_fat[a] & 0x0FFFFFFFu, 0x0FFFFFFFu, "the kept cluster ends the chain");
    for (c = 2; c < 400u; c++)
        if (c != a && c != FX_ROOT_CLUSTER && (disk_fat[c] & 0x0FFFFFFFu) != 0u)
            n++;
    TEST_ASSERT_EQ(n, 0u, "every other cluster is free");
    TEST_ASSERT_EQ(fx.vol->fsinfo_free_count, before + 3u, "and the three are counted");
    fx_close(&fx);
}

/* A destructive decision counts the FAT: a stale low hint is corrected. */
static void test_fat32_count_free_bytes_corrects_hint(void)
{
    struct fx_volume fx;
    uint64_t bytes = 0;
    uint32_t real;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    real = fat32_count_free_clusters(fx.vol);
    fx.vol->fsinfo_free_count = 1u;                  /* stale: says the volume is full */
    TEST_ASSERT_EQ(fat32_count_free_bytes(fx.vol, &bytes), 0, "the FAT is counted");
    TEST_ASSERT_EQ(bytes, (uint64_t)real * 512u, "to its real free space");
    TEST_ASSERT_EQ(fx.vol->fsinfo_free_count, real, "and the hint is corrected");
    fx_close(&fx);
}

/* fsck leaves a cluster marked bad where it is, and does not count it free. */
static void test_fat32_fsck_keeps_bad_clusters(void)
{
    struct fx_volume fx;
    uint32_t *disk_fat;
    uint32_t real;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[400] = FAT32_BAD;
    disk_fat[FX_FAT_SECTORS * 128u + 400u] = FAT32_BAD;
    scache_invalidate(fx.vol);
    real = fat32_count_free_clusters(fx.vol);
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "the repair pass completes");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "its writes are on disk");
    TEST_ASSERT_EQ(disk_fat[400] & 0x0FFFFFFFu, (uint32_t)FAT32_BAD, "the bad mark stays in FAT1");
    TEST_ASSERT_EQ(disk_fat[FX_FAT_SECTORS * 128u + 400u] & 0x0FFFFFFFu, (uint32_t)FAT32_BAD,
                   "and in FAT2");
    TEST_ASSERT_EQ(fx.vol->fsinfo_free_count, real, "and it is not counted free");
    fx_close(&fx);
}

/* Put a directory entry for `target` in the second free slot of `dir`, the way
 * corruption would, straight on the disk. */
static void fx_plant_entry(struct fx_volume *fx, uint32_t dir, const char *name83,
                           uint32_t target, uint8_t attr)
{
    struct fat32_dir_entry *de;
    uint32_t i;

    TEST_ASSERT_EQ(scache_flush(fx->vol), 0, "the cache is on disk first");
    scache_invalidate(fx->vol);
    de = (struct fat32_dir_entry *)(fx->disk + cluster_to_sector(fx->vol, dir) * 512u);
    for (i = 0; i < 16u && de[i].name[0] != 0x00; i++)
        ;
    TEST_ASSERT(i < 15u, "the directory has a free slot");
    if (i >= 15u)
        return;
    memcpy(de[i].name, name83, 11);
    de[i].attr = attr;
    de[i].first_cluster_hi = (uint16_t)(target >> 16);
    de[i].first_cluster_lo = (uint16_t)target;
    de[i].file_size = 0;
    fat32_dir_cache_invalidate(fx->vol);
}

static void fx_plant_dir_entry(struct fx_volume *fx, uint32_t dir, const char *name83,
                               uint32_t target)
{
    fx_plant_entry(fx, dir, name83, target, FAT32_ATTR_DIRECTORY);
}

/* A size whose write is reported failed: the entry, here and on the device, is the one the
 * write's result tells of, so a rename copies no older one. */
static void test_fat32_failed_size_leaves_one_entry(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    int unknown;

    TEST_KLOG_SUPPRESS("fat32");
    for (unknown = 0; unknown < 2; unknown++) {
        uint32_t size;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "GROWS.TXT");
        fx_file_from_entry(&fx, "GROWS.TXT", &f);
        TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 5, (const uint8_t *)"hello"), 5, "five bytes");
        (void)fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "GROWS.TXT");      /* its sector is cached */
        fx.fault_from = 0u;
        fx.fault_to = ~0u;
        fx.fault_landed = ~0u;
        fx.fault_reads = unknown;
        fx.fault_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
        size = fat32_file_ops.write(&f.node, 5, 3, (const uint8_t *)"abc") == 3 ? 8u : 5u;
        TEST_ASSERT_EQ(size, unknown ? 5u : 8u, "a size the device shows is there, one it does not is not");
        TEST_ASSERT_EQ(f.file_size, size, "the open file agrees");
        fx.fault_reads = 0;
        fx.fail_read_lba = FX_NO_FAULT;
        if (unknown)
            fx.fault_landed = 0u;       /* the device keeps the size nobody was told of */
        TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "GROWS.TXT", "GROWN.TXT", 0u) != 0, unknown,
                       "a rename waits while the entry is not known");
        fx.fault_lba = FX_NO_FAULT;
        TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "the device is well");
        fx_cold(&fx);
        TEST_ASSERT_EQ(fx_size_on_disk(&fx, unknown ? "GROWS.TXT" : "GROWN.TXT"), size, "and has that size");
        TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "with nothing to repair");
        fx_close(&fx);
    }
}

/* Two directories that name one: neither name is dropped, since nothing says which is its own.
 * An entry that names a directory above it is dropped, by the path walked and not by a "..". */
static void test_fat32_fsck_shared_directory_keeps_both_names(void)
{
    enum { SHARED, CYCLE, BAD_PARENT, SHAPES };
    struct fx_volume fx;
    uint32_t a, b, c;
    int shape;

    TEST_KLOG_SUPPRESS("fsck");
    for (shape = 0; shape < SHAPES; shape++) {
        uint32_t from, to;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "A");
        fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "B");
        a = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "A");
        b = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "B");
        fat32_create_dir_vol(fx.vol, a, "C");
        c = fx_cluster_of(fx.vol, a, "C");
        from = shape == CYCLE ? c : b;
        to = shape == SHARED ? c : a;
        fx_plant_dir_entry(&fx, from, "AGAIN      ", to);
        scache_flush(fx.vol);
        if (shape == BAD_PARENT) {      /* the ".." of B says that A holds it */
            struct fat32_dir_entry *up =
                (struct fat32_dir_entry *)&fx.disk[cluster_to_sector(fx.vol, b) * 512u + 32u];

            scache_invalidate(fx.vol);
            up->first_cluster_lo = (uint16_t)a;
        }
        TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), shape == CYCLE ? 0 : -1, "a cycle is repaired, two parents are not");
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "A"), a, "a directory keeps its name");
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, a, "C"), c, "and so does the one in it");
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, from, "AGAIN"), shape == CYCLE ? 0u : to, "the other too, unless a cycle");
        fx_close(&fx);
    }
}

/* A new directory, or one whose delete failed, may have its name in the cache alone: nothing
 * can be made in it until the device has the name, and everything elsewhere goes on. */
static void test_fat32_owed_directory_takes_no_files(void)
{
    struct fx_volume fx;
    uint32_t dir, other;
    int removed;

    TEST_KLOG_SUPPRESS("fat32");
    for (removed = 0; removed < 2; removed++) {
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "OTHER");
        other = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "OTHER");
        if (removed)
            fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "OWED");
        fx.fault_from = removed ? 0u : 1u;      /* past the write that stages a new entry */
        fx.fault_to = ~0u;
        fx.fault_landed = removed ? ~0u : 0u;
        fx.fault_reads = 1;
        fx.fault_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
        TEST_ASSERT(removed ? fat32_rmdir(fx.vol, FX_ROOT_CLUSTER, "OWED") != 0
                            : fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "OWED") != 0, "the change is not reported");
        fx.fault_reads = 0;
        fx.fault_landed = 0u;
        fx.fail_read_lba = FX_NO_FAULT;
        dir = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "OWED");
        TEST_ASSERT(dir != 0u, "the directory is there to see");
        TEST_ASSERT(fat32_create_file_vol(fx.vol, dir, "LOST.TXT") != 0, "it takes no file");
        TEST_ASSERT(fat32_create_dir_vol(fx.vol, dir, "LOST") != 0, "and no directory");
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, other, "KEPT.TXT"), 0, "another one does");
        fx.fault_lba = FX_NO_FAULT;
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, dir, "KEPT.TXT"), 0, "once the device has the name, so does it");
        fx_cold(&fx);
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "OWED"), dir, "which a new mount shows");
        TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "with nothing to repair");
        fx_close(&fx);
    }
}

/* A delete that failed may have left the device without the file's entry: until the device has it
 * again, a write to the file and its close say so, and another file's do not. */
static void test_fat32_owed_entry_fails_its_file(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *f, *dir, *other = NULL;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "OWED.TXT"), 0, "a file");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "DIR"), 0, "a directory");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "DIR"), "OTHER.TXT"), 0,
                   "a file in another sector");
    fx_root_dir(&fx, &root);
    f = fat32_dir_ops.finddir(&root.node, "OWED.TXT");
    dir = fat32_dir_ops.finddir(&root.node, "DIR");
    if (dir)
        other = fat32_dir_ops.finddir(dir, "OTHER.TXT");
    TEST_ASSERT(f && other, "both open");
    if (!f || !other) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_file_ops.write(f, 0, 4, (const uint8_t *)"old!"), 4, "written");
    TEST_ASSERT_EQ(fat32_file_ops.write(other, 0, 4, (const uint8_t *)"old!"), 4, "both");
    fx.fault_from = 0u;
    fx.fault_to = ~0u;
    fx.fault_landed = 1u;       /* the delete lands, the put-back does not */
    fx.fault_reads = 1;
    fx.fault_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "OWED.TXT") != 0, "the delete is not reported done");
    fx.fault_reads = 0;
    fx.fault_landed = 0u;
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT(fat32_file_ops.write(f, 0, 4, (const uint8_t *)"new!") <= 0, "the file takes no data");
    TEST_ASSERT(fat32_file_ops.close(f) != 0, "and its close says the name is not there");
    TEST_ASSERT_EQ(fat32_file_ops.write(other, 0, 4, (const uint8_t *)"new!"), 4, "another file does");
    TEST_ASSERT_EQ(fat32_file_ops.close(other), 0, "and closes");
    fx.fault_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_file_ops.write(f, 0, 4, (const uint8_t *)"new!"), 4, "with the name back, so does it");
    TEST_ASSERT_EQ(fat32_file_ops.close(f), 0, "and closes");
    fx_close(&fx);
}

/* A new cluster the device refuses is given back, and with it what the cache staged for it: no
 * later flush fails over a cluster nothing reaches. */
static void test_fat32_freed_cluster_owes_nothing(void)
{
    struct fx_volume fx;
    uint32_t next;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    next = fat32_alloc_cluster(fx.vol);
    TEST_ASSERT(next >= 2u && fat32_release_cluster(fx.vol, next) == 0, "the cluster a new directory gets");
    fx.fail_write_lba = cluster_to_sector(fx.vol, next);
    fx.fail_write_more = fx.vol->bpb.sectors_per_cluster - 1u;
    TEST_ASSERT(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "NEW") != 0, "a directory it refuses is not made");
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "and nothing of it is owed");
    fx.fail_write_lba = FX_NO_FAULT;
    fx.fail_write_more = 0u;
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "NEW"), 0, "the name is free once it works");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "with nothing to repair");
    fx_close(&fx);
}

/* Only the last sector of the new cluster cannot be written: a file or directory made all the
 * same would show what the cluster held before. */
static void test_fat32_create_needs_its_cluster_zeroed(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc at;
    uint32_t next;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open_sized(&fx, 16384u, 8u), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    next = fat32_alloc_cluster(fx.vol);
    TEST_ASSERT(next >= 2u && fat32_release_cluster(fx.vol, next) == 0, "the cluster the next one gets");
    fx.fail_write_lba = cluster_to_sector(fx.vol, next) + 7u;
    TEST_ASSERT(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "NEW") != 0, "no directory over old bytes");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, next), FAT32_FREE, "its cluster is free again");
    TEST_ASSERT(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "NEW.TXT") != 0, "and no file");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, next), FAT32_FREE, "whose cluster is free again too");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "NEW", &at), 0, "neither name");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "NEW.TXT", &at), 0, "is taken");
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "with nothing to repair");
    fx_close(&fx);
}

/* Leave the entry of `f` owed: an attribute change that landed and could not be read back, so
 * the cache holds the entry before it. From here on writes of its sector fail and land nothing. */
static void fx_owe_entry(struct fx_volume *fx, const struct fat32_file *f)
{
    fx->fault_from = 0u;
    fx->fault_to = ~0u;
    fx->fault_landed = ~0u;
    fx->fault_reads = 1;
    fx->fault_lba = cluster_to_sector(fx->vol, f->dirent_cluster) + f->dirent_offset / 512u;
    TEST_ASSERT(fat32_set_basic(fx->vol, f, NULL, NULL, NULL, FAT32_ATTR_HIDDEN) != 0,
                "a change nobody can confirm");
    fx->fault_landed = 0u;
    fx->fault_reads = 0;
    fx->fail_read_lba = FX_NO_FAULT;
}

/* What a new mount finds: `after` is a volume of its own over the bytes on the device now.
 * Nothing the first one still holds unwritten reaches it. 0 when so. */
static int fx_after_power_cut(const struct fx_volume *fx, struct fx_volume *after)
{
    if (fx_open(after) != 0)
        return -1;
    memcpy(after->disk, fx->disk, (size_t)fx->sectors * 512u);
    return 0;
}

/* 1 when that mount has `name` for the chain from `first`, 0 when it has no such name. */
static int fx_cut_has(const struct fx_volume *fx, const char *name, uint32_t first)
{
    struct fx_volume after;
    struct fat32_dirent_loc at;
    int rc = -1;

    if (fx_after_power_cut(fx, &after) == 0) {
        rc = fat32_dir_lookup(after.vol, FX_ROOT_CLUSTER, name, &at);
        if (rc == 1 && fx_first_cluster(&at) != first)
            rc = -1;
    }
    fx_close(&after);
    return rc;
}

/* The file to be replaced has an entry the device still owes: the rename is refused before the
 * source loses its name, and a start after a power cut finds both files. */
static void test_fat32_replace_of_an_owed_entry_keeps_both(void)
{
    struct fx_volume fx;
    struct fat32_file old;
    uint32_t was, src;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT"), 0, "destination created");
    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES);   /* the source lands in another sector */
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "NEW.TMP"), 0, "source created");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "both on the device");
    was = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT");
    src = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "NEW.TMP");
    fx_file_from_entry(&fx, "OLD.TXT", &old);
    fx_owe_entry(&fx, &old);
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "NEW.TMP", "OLD.TXT",
                                 VFS_RENAME_REPLACE_EXISTING) != 0, "the replace is refused");
    TEST_ASSERT_EQ(fx_cut_has(&fx, "NEW.TMP", src), 1, "after a power cut the source has its name");
    TEST_ASSERT_EQ(fx_cut_has(&fx, "OLD.TXT", was), 1, "and so has the destination");
    fx_close(&fx);
}

/* An overwrite of a file whose entry is owed is refused for that file alone. */
static void test_fat32_overwrite_of_an_owed_entry_seals_nothing(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    uint32_t old = 0;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "FILE.TXT");
    fx_file_from_entry(&fx, "FILE.TXT", &f);
    fx_owe_entry(&fx, &f);
    TEST_ASSERT_EQ(fat32_replace_entry(fx.vol, &f, 0u, 0, &old), -1, "the overwrite is refused");
    TEST_ASSERT_EQ(old, 0u, "its data is not given up");
    TEST_ASSERT_EQ(fx.vol->read_only, 0, "and the volume goes on");
    fx.fault_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_replace_entry(fx.vol, &f, 0u, 0, &old), 0, "it lands once the device is well");
    fx_close(&fx);
}

/* The first retry of an owed entry fails and the second would land: the overwrite is refused at
 * the first, so one that then cannot be confirmed never seals the volume over it. */
static void test_fat32_overwrite_settles_the_name_once(void)
{
    struct fx_volume fx;
    struct fat32_file root, f;
    struct vfs_node *n;
    uint32_t old = 0;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    n = fx_populated(&fx, &root, "FILE.TXT", 0u);
    TEST_ASSERT(n != NULL, "a file with data");
    if (!n) { fx_close(&fx); return; }
    fx_file_from_entry(&fx, "FILE.TXT", &f);
    fx_owe_entry(&fx, &f);
    fx.fault_seen = 0;
    fx.fault_landed = 2u;                           /* the second write lands, */
    fx.fault_tear = f.dirent_offset % 512u + 12u;   /* the others end inside the entry */
    fx.fault_reads = FX_READ_ONCE;
    TEST_ASSERT_EQ(fat32_replace_entry(fx.vol, &f, FAT32_ATTR_HIDDEN, 0, &old), -1, "the overwrite is refused");
    TEST_ASSERT_EQ(fx.fault_seen, 1u, "after one retry");
    TEST_ASSERT_EQ(fx.vol->read_only, 0, "and the volume goes on");
    fx.fault_lba = FX_NO_FAULT;
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_replace_entry(fx.vol, &f, FAT32_ATTR_HIDDEN, 0, &old), 0, "it lands once the device is well");
    fx_close(&fx);
}

/* A file whose long-name slot ends one sector and whose short entry begins the next. 0 when so. */
static int fx_split_name(struct fx_volume *fx, struct fat32_dirent_loc *at)
{
    fx_pad_short(fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 1u);
    return fat32_create_file_vol(fx->vol, FX_ROOT_CLUSTER, "Long name.txt") == 0 &&
           scache_flush(fx->vol) == 0 &&
           fat32_dir_lookup(fx->vol, FX_ROOT_CLUSTER, "Long name.txt", at) == 1 &&
           at->run_entries == 2u && at->run_offset / 512u + cluster_to_sector(fx->vol, at->run_cluster) !=
           at->byte_offset / 512u + cluster_to_sector(fx->vol, at->cluster) ? 0 : -1;
}

/* The writes of the sector fail, the first after it landed and unread; then only the writes. */
static void fx_one_landed(struct fx_volume *fx, uint32_t cluster, uint32_t offset)
{
    fx->fault_from = 0u;
    fx->fault_to = ~0u;
    fx->fault_landed = 1u;
    fx->fault_reads = FX_READ_ONCE;
    fx->fault_lba = cluster_to_sector(fx->vol, cluster) + offset / 512u;
}

/* A rename to the file's own 8.3 name leaves only the short entry. While the device is not known
 * to have that entry, the rename is refused and the long name stays. */
static void test_fat32_alias_rename_needs_the_entry(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc at;
    uint32_t first;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fx_split_name(&fx, &at), 0, "a name in two sectors");
    first = fx_first_cluster(&at);
    fx_one_landed(&fx, at.cluster, at.byte_offset);
    TEST_ASSERT(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "Long name.txt") != 0, "a delete nobody can confirm");
    fx.fail_read_lba = FX_NO_FAULT;                 /* the sector reads again; its writes go on failing */
    fx.fault_reads = 0;
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "Long name.txt", &at), 1, "the file is seen");
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "Long name.txt", "LONGNA~1.TXT", 0u) != 0,
                "the rename is refused");
    fx.fault_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "Long name.txt", "LONGNA~1.TXT", 0u), 0,
                   "it goes through once the device is well");
    TEST_ASSERT_EQ(fx_cut_has(&fx, "LONGNA~1.TXT", first), 1, "a new mount has the file");
    TEST_ASSERT_EQ(fx_cut_has(&fx, "Long name.txt", first), 0, "by that name alone");
    fx_close(&fx);
}

/* The file to be replaced has a long-name slot the device still owes: the rename is refused, so
 * no success is reported for a name a power cut would lose. */
static void test_fat32_replace_needs_the_whole_name(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc at;
    uint32_t src;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fx_split_name(&fx, &at), 0, "a name in two sectors");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "NEW.TMP"), 0, "source created");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    src = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "NEW.TMP");
    fx_one_landed(&fx, at.run_cluster, at.run_offset);
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "Long name.txt", "LONGNA~1.TXT", 0u) != 0,
                "a rename that cannot put the long name back");
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "NEW.TMP", "Long name.txt",
                                 VFS_RENAME_REPLACE_EXISTING) != 0, "the replace is refused");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "NEW.TMP", &at), 1, "the source keeps its name");
    fx.fault_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "NEW.TMP", "Long name.txt",
                                    VFS_RENAME_REPLACE_EXISTING), 0, "it goes through once the device is well");
    TEST_ASSERT_EQ(fx_cut_has(&fx, "Long name.txt", src), 1, "a new mount has the name");
    TEST_ASSERT_EQ(fx_cut_has(&fx, "NEW.TMP", src), 0, "and not the source");
    fx_close(&fx);
}

/* A slot of the file's long name is still owed: an overwrite, a write and a close all say no,
 * since a power cut would leave the file its 8.3 name alone. A file beside it goes on. */
static void test_fat32_changes_need_the_whole_name(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc at;
    struct fat32_file f, other;
    uint32_t old = 0;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fx_split_name(&fx, &at), 0, "a name in two sectors");
    /* Its short name has the checksum of the long name's: only its place says it is another file. */
    TEST_ASSERT_EQ(fat32_lfn_checksum((const uint8_t *)"1Y      TXT"),
                   fat32_lfn_checksum((const uint8_t *)"LONGNA~1TXT"), "one checksum for both");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "1Y.TXT"), 0, "a file beside it");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    fx_file_from_entry(&fx, "Long name.txt", &f);
    fx_file_from_entry(&fx, "1Y.TXT", &other);
    fx_one_landed(&fx, at.run_cluster, at.run_offset);
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "Long name.txt", "LONGNA~1.TXT", 0u) != 0,
                "a rename that cannot put the long name back");
    TEST_ASSERT_EQ(fat32_replace_entry(fx.vol, &f, 0u, 0, &old), -1, "an overwrite is refused");
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 5, (const uint8_t *)"hello"), -1, "and a write");
    TEST_ASSERT_EQ(fat32_file_ops.close(&f.node), -1, "a close reports it");
    TEST_ASSERT_EQ(fat32_truncate_file(fx.vol, &f, 0u), -1, "a truncate is refused");
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, f.first_cluster) != FAT32_FREE, "and keeps the data");
    TEST_ASSERT(fat32_set_attr(fx.vol, &f, FAT32_ATTR_HIDDEN) != 0, "so is a change of attributes");
    TEST_ASSERT_EQ(fat32_file_ops.close(&other.node), 0, "the other file closes");
    TEST_ASSERT_EQ(fat32_set_attr(fx.vol, &other, FAT32_ATTR_ARCHIVE), 0, "and takes changes");
    fx.fault_lba = FX_NO_FAULT;
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_file_ops.close(&f.node), 0, "it closes once the device is well");
    TEST_ASSERT_EQ(fat32_replace_entry(fx.vol, &f, 0u, 0, &old), 0, "and is overwritten");
    TEST_ASSERT_EQ(fx_cut_has(&fx, "Long name.txt", 0u), 1, "a new mount has the long name");
    fx_close(&fx);
}

/* The device keeps what it was handed in a cache and makes the sectors of a rename durable in
 * reverse: the old name's removal first. A power cut there leaves the file one of its names,
 * and a sync that fails refuses the rename. */
static void test_fat32_rename_orders_the_two_names(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct fat32_dirent_loc at;
    struct vfs_node *n;
    uint64_t lba;
    uint32_t first;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 1u);
    n = fx_populated(&fx, &root, "OLD.TXT", 0u);
    TEST_ASSERT(n != NULL, "a file in the last entry of its sector");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "ROOM"), 0, "the directory has room after it,");
    TEST_ASSERT_EQ(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "ROOM"), 0, "so the new name adds no cluster");
    fx.synced = (uint8_t *)pmm_alloc_run(fx.disk_pages);
    if (!n || !fx.synced) {
        TEST_ASSERT(fx.synced != NULL, "room for the durable copy");
        fx_close(&fx);
        return;
    }
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT", &at), 1, "found");
    first = fx_first_cluster(&at);
    lba = cluster_to_sector(fx.vol, at.cluster) + at.byte_offset / 512u;
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "handed over");
    TEST_ASSERT_EQ(blkdev_sync(&fx.dev), 0, "and durable");

    fx.fail_sync = FX_SYNC_ONCE;
    fx.syncs = 0;
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT", "NEW.TXT", 0u) != 0,
                "an old entry that cannot be made durable is not copied");
    TEST_ASSERT_EQ(fx.syncs, 1u, "and nothing has to be taken back");
    TEST_ASSERT_EQ(fx_cut_has(&fx, "NEW.TXT", first), 0, "since no new name was written");
    fx.fail_sync = FX_SYNC_ONCE;
    fx.fail_sync_skip = 1u;
    fx.syncs = 0;
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT", "NEW.TXT", 0u) != 0,
                "a new name that cannot be made durable refuses the rename");
    TEST_ASSERT_EQ(fx.syncs, 3u, "whose removal is made durable");
    TEST_ASSERT_EQ(fx.vol->read_only, 0, "so the volume goes on");
    TEST_ASSERT_EQ(fx_cut_has(&fx, "OLD.TXT", first), 1, "the old name stays");
    TEST_ASSERT_EQ(fx_cut_has(&fx, "NEW.TXT", first), 0, "alone");

    TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT", "NEW.TXT", 0u), 0, "renamed");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "NEW.TXT", &at), 1, "the new name is found");
    TEST_ASSERT(cluster_to_sector(fx.vol, at.cluster) + at.byte_offset / 512u != lba, "in another sector");
    memcpy(fx.synced + lba * 512u, fx.disk + lba * 512u, 512u);     /* the removal, and no later write */
    memcpy(fx.disk, fx.synced, (size_t)fx.sectors * 512u);
    TEST_ASSERT_EQ(fx_cut_has(&fx, "OLD.TXT", first), 0, "after the cut the old name is gone");
    TEST_ASSERT_EQ(fx_cut_has(&fx, "NEW.TXT", first), 1, "and the new one has the file");
    pmm_free_run(fx.synced, fx.disk_pages);
    fx_close(&fx);
}

/* A rename's new name goes over to the device, and no sync works from there on. Its removal may
 * not be durable, so a change of the old entry could be the only thing a power cut keeps beside
 * it: the volume takes none, and the repair keeps one of the two names. */
static void test_fat32_rename_taken_back_unproved(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;
    uint32_t first;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 1u);
    n = fx_populated(&fx, &root, "OLD.TXT", 0u);
    TEST_ASSERT(n != NULL, "a file in the last entry of its sector");
    if (!n) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "ROOM"), 0, "the directory has room after it,");
    TEST_ASSERT_EQ(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "ROOM"), 0, "so the new name adds no cluster");
    first = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "handed over");
    fx.fail_sync_skip = 1u;                 /* the one before the new name works */
    fx.fail_sync = 1;
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT", "NEW.TXT", 0u) != 0, "the rename is refused");
    fx.fail_sync = 0;
    TEST_ASSERT_EQ(fx.vol->read_only, 1, "and the volume takes no more changes");
    TEST_ASSERT(fx_set_attr(&fx, "OLD.TXT", FAT32_ATTR_HIDDEN) != 0, "of the old entry least of all");
    TEST_ASSERT_EQ(fx_cut_has(&fx, "OLD.TXT", first), 1, "which is the file's name");
    fx_close(&fx);
}

/* A replace took the old name away and cannot make that durable: it is put back. Unless the
 * device then says that is durable, the next start looks at the volume. */
static void test_fat32_replace_put_back_unproved(void)
{
    int always;

    TEST_KLOG_SUPPRESS("fat32");
    for (always = 0; always < 2; always++) {
        struct fx_volume fx;
        struct fat32_file root;
        uint32_t was, src;
        int both;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_root_dir(&fx, &root);
        fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 1u);
        both = fx_populated(&fx, &root, "SRC.TXT", 0u) != NULL && fx_populated(&fx, &root, "DST.TXT", 0u) != NULL;
        TEST_ASSERT(both, "two files in two sectors");
        if (!both) { fx_close(&fx); return; }
        src = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "SRC.TXT");
        was = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "DST.TXT");
        fx.fail_sync_skip = 1u;             /* the one before anything changes works */
        fx.fail_sync = always ? 1 : FX_SYNC_ONCE;
        TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "SRC.TXT", "DST.TXT", VFS_RENAME_REPLACE_EXISTING) != 0,
                    "the replace is refused");
        fx.fail_sync = 0;
        TEST_ASSERT_EQ(fx.vol->needs_repair != 0, always, "and looked at later only when nothing proves it whole");
        TEST_ASSERT(fx_cut_has(&fx, "SRC.TXT", src) == 1 && fx_cut_has(&fx, "DST.TXT", was) == 1, "both files stand");
        fx_close(&fx);
    }
}

/* A write of an entry reports failure, and the first read after it gives other bytes than the
 * device holds: the entry before a write that landed, or a removal that did not. Neither read
 * decides: the file keeps one name, and its clusters. */
static void test_fat32_failed_write_one_wrong_read(void)
{
    static uint8_t stale[512];
    int gone;

    TEST_KLOG_SUPPRESS("fat32");
    for (gone = 0; gone < 2; gone++) {
        struct fx_volume fx;
        struct fat32_file root;
        struct fat32_dirent_loc at, next;
        struct vfs_node *n;
        uint32_t first, link;
        uint64_t lba;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_root_dir(&fx, &root);
        fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 1u);
        n = fx_populated(&fx, &root, "OLD.TXT", 0u);
        TEST_ASSERT(n != NULL, "a file in the last entry of its sector");
        if (!n) { fx_close(&fx); return; }
        /* A new name goes after this one, in the directory's next sector. */
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "TAIL.TXT"), 0, "and one in the next");
        TEST_ASSERT(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT", &at) == 1 &&
                    fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "TAIL.TXT", &next) == 1, "found");
        first = fx_first_cluster(&at);
        TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
        lba = gone ? cluster_to_sector(fx.vol, at.cluster) + at.byte_offset / 512u
                   : cluster_to_sector(fx.vol, next.cluster) + next.byte_offset / 512u;
        memcpy(stale, fx.disk + lba * 512u, 512u);
        fx.wrong_from = stale;
        fx.wrong_waits = 1;
        fx.wrong_lba = lba;
        if (gone) {
            stale[at.byte_offset % 512u] = 0xE5;
            fx.fail_write_lba = lba;
            TEST_ASSERT(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT") != 0, "it is not deleted");
            fx.fail_write_lba = FX_NO_FAULT;
        } else {
            fx.landed_fail_lba = lba;
            TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT", "NEW.TXT", 0u), 0, "it is renamed");
            fx.landed_fail_lba = FX_NO_FAULT;
        }
        TEST_ASSERT_EQ(fx.wrong_lba, 0u, "with one wrong read on the way");
        (void)scache_flush(fx.vol);
        memcpy(&link, fx.disk + FX_RESERVED * 512u + first * 4u, 4u);
        TEST_ASSERT(link != 0u, "its cluster is its own");
        TEST_ASSERT(fx_cut_has(&fx, "OLD.TXT", first) == gone && fx_cut_has(&fx, "NEW.TXT", first) == !gone,
                    "under one name");
        fx_close(&fx);
    }
}

/* Two reads agree when their bytes are the same, not when their checksums are: these five bytes hold
 * the polynomial of CRC-32C, so changing a sector by them leaves its checksum what it was. In a read of
 * many sectors each is held to it. */
static void test_fat32_reads_agree_by_their_bytes(void)
{
    static const uint8_t poly[5] = { 0xF1, 0x76, 0xEC, 0x05, 0x01 };
    static uint8_t other[512], got[20u * 512u];
    const uint32_t first = FX_RESERVED + 2u * FX_FAT_SECTORS + 8u;
    struct fx_volume fx;
    uint32_t i, n;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    for (i = 0; i < 20u * 512u; i++)
        fx.disk[first * 512u + i] = (uint8_t)(i * 7u + i / 512u);
    for (n = 1u; n <= 20u; n += 19u) {
        const uint32_t lba = first + (n > 1u ? 17u : 0u);

        memcpy(other, fx.disk + lba * 512u, 512u);
        for (i = 0; i < 5u; i++)
            other[100u + i] ^= poly[i];
        TEST_ASSERT(kcrc32c(other, 512u) == kcrc32c(fx.disk + lba * 512u, 512u) &&
                        memcmp(other, fx.disk + lba * 512u, 512u) != 0, "other bytes, the same checksum");
        fx.wrong_from = other;
        fx.wrong_skip = 1u;
        fx.wrong_lba = lba;
        TEST_ASSERT_EQ(fat32_read_proved(fx.vol, first, n, got), 0, "the sectors are read");
        TEST_ASSERT_EQ(fx.wrong_lba, 0u, "with the second read wrong");
        TEST_ASSERT_EQ(memcmp(got, fx.disk + first * 512u, n * 512u), 0, "and are what the device holds");
    }
    fx_close(&fx);
}

#define FX_SPLIT_NAME  "A long old name.txt"    /* two long-name slots and its short entry */
#define FX_SPLIT_ALIAS "ALONGO~1.TXT"

/* The operation of one round of the sweep below. 0 when it did what it says. */
static int fx_reorder_step(struct fx_volume *fx, int which)
{
    struct fat32_file f;

    if (which == 0)     /* the destination is after the source, in another sector */
        return fat32_rename_vol(fx->vol, FX_ROOT_CLUSTER, "SRC.TXT", "DST.TXT", VFS_RENAME_REPLACE_EXISTING);
    if (which == 1)     /* the new run crosses into the next sector, before the source */
        return fat32_rename_vol(fx->vol, FX_ROOT_CLUSTER, "SRC.TXT", "A long new name.txt", 0u);
    if (which == 3)     /* the source changed since the last sync, and the new entry copies the change */
        return fx_set_attr(fx, "SRC.TXT", FAT32_ATTR_HIDDEN) != 0 ? -1
             : fat32_rename_vol(fx->vol, FX_ROOT_CLUSTER, "SRC.TXT", "NEW.TXT", 0u);
    if (which >= 4)     /* the old run is in two sectors, before the new name or the replaced one */
        return fat32_rename_vol(fx->vol, FX_ROOT_CLUSTER, FX_SPLIT_NAME, which == 4 ? "NEW.TXT" : "DST.TXT",
                                which == 4 ? 0u : VFS_RENAME_REPLACE_EXISTING);
    /* a change made through the new name, which is in another sector than the old one */
    if (fat32_rename_vol(fx->vol, FX_ROOT_CLUSTER, "SRC.TXT", "NEW.TXT", 0u) != 0)
        return -1;
    fx_file_from_entry(fx, "NEW.TXT", &f);
    return fat32_set_attr(fx->vol, &f, FAT32_ATTR_HIDDEN);
}

/* A device may make any write since the last sync durable before the others. For every write of
 * a rename, a power cut that leaves that one alone must leave a volume the repair settles, with
 * the file under one of its two names; a replaced name holds the old file or the new one. */
static void test_fat32_rename_survives_any_write_first(void)
{
    static const char *const to[6] = { "DST.TXT", "A long new name.txt", "NEW.TXT", "NEW.TXT", "NEW.TXT",
                                       "DST.TXT" };
    int which;

    TEST_KLOG_SUPPRESS("fat32");
    for (which = 0; which < 6; which++) {
        const char *from = which >= 4 ? FX_SPLIT_NAME : "SRC.TXT";
        const int replaces = which == 0 || which == 5;
        uint32_t at, total = 1;

        for (at = 0; at < total; at++) {
            struct fx_volume fx, after;
            struct fat32_file root;
            struct vfs_node *src;
            uint32_t data, old = 0, now, was;

            TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
            TEST_ASSERT_EQ(fx_open(&after), 0, "second view allocated");
            if (!fx.vol || !fx.disk || !after.vol || !after.disk) {
                fx_close(&fx);
                fx_close(&after);
                return;
            }
            fx_root_dir(&fx, &root);
            if (which == 1) {   /* a hole of three entries, two of them in the first sector */
                fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 2u);
                TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "A long old hole.txt"), 0, "a hole");
            } else {            /* the last entry of the first sector, or the last two */
                fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - (which >= 4 ? 2u : 1u));
            }
            src = fx_populated(&fx, &root, from, 0u);
            TEST_ASSERT(src != NULL, "the file");
            if (which == 1)
                TEST_ASSERT_EQ(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "A long old hole.txt"), 0, "made");
            if (replaces) {
                TEST_ASSERT(fx_populated(&fx, &root, "DST.TXT", 0u) != NULL, "and the one it replaces");
                old = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "DST.TXT");
            }
            data = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, from);
            if (which >= 4)
                TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, FX_SPLIT_ALIAS), data, "and its alias");
            TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "handed over");
            fx.synced = (uint8_t *)pmm_alloc_run(fx.disk_pages);
            TEST_ASSERT(fx.synced != NULL, "room for the durable copy");
            if (src && fx.synced) {
                TEST_ASSERT_EQ(blkdev_sync(&fx.dev), 0, "and durable");
                memcpy(after.disk, fx.disk, (size_t)fx.sectors * 512u);
                fx.early = after.disk;
                fx.early_at = at;
                fx.writes = 0;
                TEST_ASSERT_EQ(fx_reorder_step(&fx, which), 0, "the rename is done");
                total = fx.writes;
                fx.early = (uint8_t *)0;

                after.synced = fx.synced;       /* what the device of the second view has stored */
                memcpy(after.synced, after.disk, (size_t)after.sectors * 512u);
                TEST_ASSERT_EQ(fat32_fsck(after.vol, 1), 0, "the repair settles the volume");
                TEST_ASSERT_EQ(memcmp(after.synced, after.disk, (size_t)after.sectors * 512u), 0,
                               "and is stored before the volume takes another change");
                after.synced = (uint8_t *)0;
                now = fx_cluster_of(after.vol, FX_ROOT_CLUSTER, to[which]);
                was = fx_cluster_of(after.vol, FX_ROOT_CLUSTER, from);
                if (which >= 4)
                    TEST_ASSERT(was == data || fx_cluster_of(after.vol, FX_ROOT_CLUSTER, FX_SPLIT_ALIAS) != data,
                                "it never goes by the alias of its old name alone");
                if (replaces)
                    TEST_ASSERT(now == old || now == data, "the replaced name has the old file or the new one");
                else
                    TEST_ASSERT((now == data) != (was == data), "one of the two names has the file");
            }
            if (fx.synced)
                pmm_free_run(fx.synced, fx.disk_pages);
            fx_close(&fx);
            fx_close(&after);
        }
        TEST_ASSERT(total > 1u, "each rename writes more than once");
    }
}

/* Old directory entries in the free clusters of `fx`, and one behind the end of the root when
 * `behind`: each names the chain of KEEP.TXT with a size it does not have, which no repair settles. */
static void fx_old_entries(struct fx_volume *fx, uint32_t keep, uint32_t behind)
{
    const uint32_t *fat = (const uint32_t *)(void *)(fx->disk + FX_RESERVED * 512u);
    struct fat32_dir_entry de;
    uint32_t c, i;

    memset(&de, 0, sizeof(de));
    memcpy(de.name, "STALE   TXT", 11);
    de.attr = FAT32_ATTR_ARCHIVE;
    de.first_cluster_lo = (uint16_t)keep;
    de.file_size = 9000u;
    if (behind)
        memcpy(fx->disk + cluster_to_sector(fx->vol, FX_ROOT_CLUSTER) * 512u + behind * FX_ENTRY_SIZE, &de,
               sizeof(de));
    for (c = 3u; c < 40u; c++) {
        uint8_t *at = fx->disk + cluster_to_sector(fx->vol, c) * 512u;

        if (fat[c] != 0)
            continue;
        for (i = 0; i < 2u * FX_DIR_ENTRIES; i++) {
            memcpy(at + i * FX_ENTRY_SIZE, &de, sizeof(de));
            if (i != 3u)
                at[i * FX_ENTRY_SIZE] = 0xE5;
        }
    }
    fx_cold(fx);
}

/* Space of a directory that held other bytes is cleared before it is used, and a device may store
 * any write since the last sync first. A name over the directory's end, a directory that takes one
 * more cluster, also behind a slot it clears, and a new directory: no power cut brings an old
 * entry back. */
static void test_fat32_cleared_directory_space_is_stored_first(void)
{
    static const uint32_t pads[4] = { FX_DIR_ENTRIES - 2u, 2u * FX_DIR_ENTRIES - 1u, 1u,
                                       2u * FX_DIR_ENTRIES - 2u };
    int which;

    TEST_KLOG_SUPPRESS("fat32");
    for (which = 0; which < 4; which++) {
        uint32_t at, total = 1;

        for (at = 0; at < total; at++) {
            struct fx_volume fx, after;
            struct fat32_file root;
            uint32_t keep, made;

            TEST_ASSERT_EQ(fx_open_sized(&fx, FX_SECTORS, 2u), 0, "fixture volume allocated");
            TEST_ASSERT_EQ(fx_open_sized(&after, FX_SECTORS, 2u), 0, "second view allocated");
            fx.synced = fx.disk ? (uint8_t *)pmm_alloc_run(fx.disk_pages) : (uint8_t *)0;
            TEST_ASSERT(fx.synced != NULL, "room for the durable copy");
            if (!fx.vol || !fx.synced || !after.vol || !after.disk) {
                if (fx.synced)
                    pmm_free_run(fx.synced, fx.disk_pages);
                fx_close(&fx);
                fx_close(&after);
                return;
            }
            fx_root_dir(&fx, &root);
            TEST_ASSERT(fx_populated(&fx, &root, "KEEP.TXT", 0u) != NULL, "a file");
            keep = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "KEEP.TXT");
            fx_pad_short(&fx, FX_ROOT_CLUSTER, pads[which]);
            TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "handed over");
            fx_old_entries(&fx, keep, which == 0 ? FX_DIR_ENTRIES : 0u);
            if (which == 3) {   /* a long-name slot nobody owns ends the root: it is cleared as well */
                uint8_t *slot = fx.disk + cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u +
                                (2u * FX_DIR_ENTRIES - 1u) * FX_ENTRY_SIZE;

                slot[0] = 0x41;
                slot[11] = FAT32_ATTR_LFN;
            }
            TEST_ASSERT_EQ(blkdev_sync(&fx.dev), 0, "and durable");
            memcpy(after.disk, fx.disk, (size_t)fx.sectors * 512u);

            if (at == 0) {      /* a device that cannot say so: the space is not used, then or later */
                fx.fail_sync = 1;
                for (made = 0; made < 2u; made++)
                    TEST_ASSERT(which == 2 ? fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "NEW") != 0
                                           : fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "NEW") != 0,
                                "no name is made over space the device did not confirm");
                fx.fail_sync = 0;
                memcpy(fx.disk, after.disk, (size_t)fx.sectors * 512u);
                fx_cold(&fx);
            }
            fx.early = after.disk;
            fx.early_at = at;
            fx.writes = 0;
            TEST_ASSERT_EQ(which == 2 ? fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "NEW")
                                      : fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "NEW"), 0, "it is made");
            total = fx.writes;
            fx.early = (uint8_t *)0;

            TEST_ASSERT_EQ(fat32_fsck(after.vol, 1), 0, "the repair settles the volume");
            TEST_ASSERT_EQ(fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "STALE.TXT"), 0u, "no old entry is back");
            made = which == 2 ? fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "NEW") : 0u;
            if (made != 0)
                TEST_ASSERT_EQ(fx_cluster_of(after.vol, made, "STALE.TXT"), 0u, "nor in the new directory");
            TEST_ASSERT_EQ(fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "KEEP.TXT"), keep, "and the file stays");
            pmm_free_run(fx.synced, fx.disk_pages);
            fx.synced = (uint8_t *)0;
            fx_close(&fx);
            fx_close(&after);
        }
        TEST_ASSERT(total > 1u, "each writes more than once");
    }
}

/* The clusters of a deleted file are freed in one copy of the FAT, and the other refuses the write.
 * Once the device is well a single repair, online, leaves both copies alike; while it is not, the
 * repair changes nothing. */
static void test_fat32_repair_first_writes_what_is_owed(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    uint8_t *fat1, *fat2;
    uint32_t writes;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_KLOG_SUPPRESS("fsck");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fat1 = fx.disk + FX_RESERVED * 512u;
    fat2 = fat1 + FX_FAT_SECTORS * 512u;
    fx_root_dir(&fx, &root);
    TEST_ASSERT(fx_populated(&fx, &root, "GONE.TXT", 0u) != NULL, "a file");
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "handed over");
    TEST_ASSERT_EQ(memcmp(fat1, fat2, 512u), 0, "in both copies");

    fx.fault_lba = FX_RESERVED;
    fx.fault_from = 0;
    fx.fault_to = FX_NO_CRASH;
    fx.fault_seen = 0;
    TEST_ASSERT_EQ(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "GONE.TXT"), 0, "it is deleted");
    (void)scache_flush_all(fx.vol);
    TEST_ASSERT(memcmp(fat1, fat2, 512u) != 0, "and only the second copy has its cluster free");
    writes = fx.writes;
    TEST_ASSERT(fat32_run_fsck(fx.vol, 1) != 0, "a repair is refused while that cannot be written");
    TEST_ASSERT(memcmp(fat1, fat2, 512u) != 0, "and does not undo the copy that has it");
    TEST_ASSERT(fx.writes - writes <= 1u, "nor change anything else");

    fx.fault_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_run_fsck(fx.vol, 1), 0, "one repair settles it once the device is well");
    TEST_ASSERT_EQ(memcmp(fat1, fat2, FX_FAT_SECTORS * 512u), 0, "in both copies alike");
    fx_close(&fx);
}

/* A new name and the old one are both in the device's cache, and only the old one is stored: a
 * rename whose sync failed, and then a mount. The repair drops the old name. Whatever single
 * write of it a power cut keeps, the file has one of the two. */
static void test_fat32_repair_drops_no_only_name(void)
{
    uint32_t at, total = 1;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_KLOG_SUPPRESS("fsck");
    for (at = 0; at < total; at++) {
        struct fx_volume fx, after;
        struct fat32_dirent_loc old;
        struct fat32_file root;
        uint8_t was[512];
        uint32_t data, lba;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        TEST_ASSERT_EQ(fx_open(&after), 0, "second view allocated");
        fx.synced = fx.disk ? (uint8_t *)pmm_alloc_run(fx.disk_pages) : (uint8_t *)0;
        TEST_ASSERT(fx.synced != NULL, "room for the durable copy");
        if (!fx.vol || !fx.synced || !after.vol || !after.disk) {
            if (fx.synced)
                pmm_free_run(fx.synced, fx.disk_pages);
            fx_close(&fx);
            fx_close(&after);
            return;
        }
        fx_root_dir(&fx, &root);
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "HOLE"), 0, "a place before");
        fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 1u);
        TEST_ASSERT(fx_populated(&fx, &root, "SRC.TXT", 0u) != NULL, "the file, in the next sector");
        TEST_ASSERT_EQ(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "HOLE"), 0, "the place is free");
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "SRC.TXT", &old), 1, "found");
        data = fx_first_cluster(&old);
        lba = cluster_to_sector(fx.vol, old.cluster) + old.byte_offset / 512u;
        TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "handed over");
        TEST_ASSERT_EQ(blkdev_sync(&fx.dev), 0, "and durable");
        memcpy(after.disk, fx.disk, (size_t)fx.sectors * 512u);
        memcpy(was, fx.disk + lba * 512u, 512u);

        /* The rename as far as its new name, which no sync has stored. */
        TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "SRC.TXT", "NEW.TXT", 0u), 0, "renamed");
        memcpy(fx.disk + lba * 512u, was, 512u);
        memcpy(fx.synced, after.disk, (size_t)fx.sectors * 512u);
        fx_cold(&fx);
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "NEW.TXT"), data, "both names are there");
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "SRC.TXT"), data, "for one file");

        fx.early = after.disk;
        fx.early_at = at;
        fx.writes = 0;
        TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "the repair settles it");
        total = fx.writes;
        fx.early = (uint8_t *)0;
        TEST_ASSERT_EQ(fat32_fsck(after.vol, 1), 0, "and again after a power cut");
        TEST_ASSERT((fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "NEW.TXT") == data) !=
                        (fx_cluster_of(after.vol, FX_ROOT_CLUSTER, "SRC.TXT") == data),
                    "with the file under one name");
        pmm_free_run(fx.synced, fx.disk_pages);
        fx.synced = (uint8_t *)0;
        fx_close(&fx);
        fx_close(&after);
    }
    TEST_ASSERT(total != 0, "the repair wrote");
}

/* The second copy of the FAT is behind, and one read of the first gives the same old bytes: that
 * read hides the difference from no repair. */
static void test_fat32_wrong_read_hides_no_mismatch(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    uint8_t old[512];
    uint8_t *fat2;
    uint32_t cluster;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_KLOG_SUPPRESS("fsck");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    TEST_ASSERT(fx_populated(&fx, &root, "KEEP.TXT", 0u) != NULL, "a file");
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "handed over");
    cluster = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "KEEP.TXT");
    fat2 = fx.disk + (FX_RESERVED + FX_FAT_SECTORS) * 512u;
    memset(fat2 + cluster * 4u, 0, 4u);
    memcpy(old, fat2, 512u);
    fx_cold(&fx);
    fx.wrong_from = old;
    fx.wrong_skip = 0;
    fx.wrong_lba = FX_RESERVED;
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "the repair is done");
    TEST_ASSERT_EQ(fx.wrong_lba, 0u, "with a first read wrong");
    TEST_ASSERT_EQ(memcmp(fx.disk + FX_RESERVED * 512u, fat2, FX_FAT_SECTORS * 512u), 0, "and both copies agree");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "KEEP.TXT"), cluster, "on the file's cluster");
    fx_close(&fx);
}

/* The cache holds the second copy of a FAT sector as it was before a repair. A change of a neighbour
 * after the repair writes that sector whole, and does not bring the old bytes back. */
static void fx_mirror_repair_reaches_the_cache(int fails_first)
{
    struct fx_volume fx;
    struct fat32_file root;
    uint8_t *fat1, *fat2;
    uint32_t cluster;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_KLOG_SUPPRESS("fsck");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fat1 = fx.disk + FX_RESERVED * 512u;
    fat2 = fat1 + FX_FAT_SECTORS * 512u;
    fx_root_dir(&fx, &root);
    TEST_ASSERT(fx_populated(&fx, &root, "KEEP.TXT", 0u) != NULL, "a file");
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "handed over");
    cluster = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "KEEP.TXT");
    memset(fat2 + cluster * 4u, 0, 4u);
    fx_cold(&fx);
    TEST_ASSERT_EQ(fat32_read_sector(fx.vol, FX_RESERVED + FX_FAT_SECTORS, fx.vol->sector_buf), 0,
                   "the old second copy is in the cache");
    if (fails_first) {
        fx.landed_fail_lba = FX_RESERVED + FX_FAT_SECTORS;
        TEST_ASSERT(fat32_run_fsck(fx.vol, 1) != 0, "a repair whose write lands but reports an error");
        fx.landed_fail_lba = FX_NO_FAULT;
        TEST_ASSERT_EQ(memcmp(fat1, fat2, FX_FAT_SECTORS * 512u), 0, "leaves nothing to write to the next");
    }
    TEST_ASSERT_EQ(fat32_run_fsck(fx.vol, 1), 0, "a repair settles it");
    TEST_ASSERT_EQ(memcmp(fat1, fat2, FX_FAT_SECTORS * 512u), 0, "on the disk");
    TEST_ASSERT(fx_populated(&fx, &root, "NEXT.TXT", 0u) != NULL, "a neighbour changes");
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "and is handed over");
    TEST_ASSERT_EQ(memcmp(fat1, fat2, FX_FAT_SECTORS * 512u), 0, "both copies still agree");
    fx_close(&fx);
}

static void test_fat32_mirror_repair_reaches_the_cache(void)
{
    fx_mirror_repair_reaches_the_cache(0);
    fx_mirror_repair_reaches_the_cache(1);
}

/* A rename could not take the old name away, and hides it in the cache. An online repair would not
 * see it and call the volume sound, so it is refused; the next mount finds both names on the disk
 * and settles them. */
static void test_fat32_online_repair_sees_no_hidden_name(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct fat32_dirent_loc at;
    uint32_t data;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_KLOG_SUPPRESS("fsck");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 1u);
    TEST_ASSERT(fx_populated(&fx, &root, "OLD.TXT", 0u) != NULL, "a file in the last entry of its sector");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "ROOM"), 0, "the directory has room after it,");
    TEST_ASSERT_EQ(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "ROOM"), 0, "in another sector");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT", &at), 1, "found");
    data = fx_first_cluster(&at);
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "handed over");

    fx.fault_lba = cluster_to_sector(fx.vol, at.cluster) + at.byte_offset / 512u;
    fx.fault_from = 0;
    fx.fault_to = FX_NO_CRASH;
    fx.fault_seen = 0;
    TEST_ASSERT_EQ(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT", "NEW.TXT", 0u), 0, "the new name stands");
    fx.fault_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx.vol->read_only, 1, "so the volume takes no more changes");
    TEST_ASSERT(fat32_run_fsck(fx.vol, 1) != 0, "and no repair says it is sound");

    fx_cold(&fx);
    fx.vol->read_only = 0;                  /* the next mount */
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT"), data, "the disk has the old name");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "NEW.TXT"), data, "and the new one");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "its repair settles them");
    TEST_ASSERT((fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "OLD.TXT") == data) !=
                    (fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "NEW.TXT") == data), "and the file has one name");
    fx_close(&fx);
}

/* A directory far down names ones above it: those entries go, however deep, and its tree stays.
 * One that names a directory beside its path is a second parent, and nothing is dropped. */
static void test_fat32_fsck_finds_ancestors_of_a_deep_tree(void)
{
    enum { DEEP = 40, WIDE = 400 };
    struct fx_volume fx;
    uint32_t path[DEEP], beside = 0, dir, i;
    int shared;

    TEST_KLOG_SUPPRESS("fsck");
    for (shared = 0; shared < 2; shared++) {
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        /* Enough directories beside it that the list of them grows twice. */
        for (i = 0, dir = FX_ROOT_CLUSTER; i < WIDE; i++) {
            char name[] = "W0";

            name[1] = (char)('0' + i % 10u);
            if (i % 10u == 0) {
                fat32_create_dir_vol(fx.vol, dir, "NEXT");
                dir = fx_cluster_of(fx.vol, dir, "NEXT");
            }
            fat32_create_dir_vol(fx.vol, dir, name);
        }
        for (i = 0, dir = FX_ROOT_CLUSTER; i < DEEP; i++) {
            fat32_create_dir_vol(fx.vol, dir, "DOWN");
            fat32_create_dir_vol(fx.vol, dir, "BESIDE");
            if (i == DEEP / 2)
                beside = fx_cluster_of(fx.vol, dir, "BESIDE");
            dir = path[i] = fx_cluster_of(fx.vol, dir, "DOWN");
        }
        TEST_ASSERT(dir != 0u && beside != 0u, "a deep tree");
        for (i = 0; i < 10u; i++) {
            char name[] = "UP0        ";

            name[2] = (char)('0' + i);
            fx_plant_dir_entry(&fx, dir, name, path[i * 4u + 1u]);
        }
        if (shared)
            fx_plant_dir_entry(&fx, dir, "OTHER      ", beside);
        scache_flush(fx.vol);
        TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), shared ? -1 : 0, "cycles are repaired, a second parent is not");
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, path[DEEP - 2], "DOWN"), dir, "the tree stays");
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, path[DEEP / 2 - 1], "BESIDE"), beside, "with what is beside it");
        if (!shared)
            for (i = 0; i < 10u; i++) {
                char name[] = "UP0";

                name[2] = (char)('0' + i);
                TEST_ASSERT_EQ(fx_cluster_of(fx.vol, dir, name), 0u, "no entry names one above");
            }
        fx_close(&fx);
    }
}

/* Directory sectors that fail, and whose writers were told, are retried by every flush for the
 * volume's sake. While the device goes on failing that costs an ordinary flush one write, not one
 * for each, and a bad one does not keep the others back. A flush of everything tries them all. */
static void test_fat32_failing_sectors_cost_a_flush_one_write(void)
{
    enum { DIRS = 4 };
    struct fx_volume fx;
    uint32_t lba[DIRS], i;
    uint8_t buf[512];

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    for (i = 0; i < DIRS; i++) {
        char name[] = "D0";

        name[1] = (char)('0' + i);
        fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, name);
        lba[i] = cluster_to_sector(fx.vol, fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, name));
        TEST_ASSERT_EQ(lba[i], lba[0] + i, "directories side by side");
    }
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "on the device");
    fx.fail_write_lba = lba[0];
    fx.fail_write_more = DIRS - 1u;
    for (i = 0; i < DIRS; i++) {
        TEST_ASSERT_EQ(fat32_read_sector(fx.vol, lba[i], buf), 0, "read");
        buf[13] ^= 1u;                          /* a time in its first entry */
        TEST_ASSERT_EQ(fat32_write_dir_sector(fx.vol, lba[i], buf), 0, "changed");
    }
    fx.watch_lo = lba[0];
    fx.watch_hi = lba[0] + DIRS;
    TEST_ASSERT_EQ(scache_flush(fx.vol), -1, "the flush that first fails says so");
    TEST_ASSERT_EQ(fx.watch_writes, (uint32_t)DIRS, "having tried each");
    fx.watch_writes = 0;
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "a later one is another operation's");
    TEST_ASSERT_EQ(fx.watch_writes, 1u, "and tries one");
    fx.watch_writes = 0;
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), -1, "a flush of everything fails");
    TEST_ASSERT_EQ(fx.watch_writes, (uint32_t)DIRS, "having tried each");
    TEST_ASSERT_EQ(scache_entries_still_owed(fx.vol, lba[3], 0u, 1u), 1, "one that is asked for is tried");
    fx.fail_write_more = 0;                     /* only the first goes on failing */
    (void)scache_flush(fx.vol);
    (void)scache_flush(fx.vol);
    for (i = 0; i < DIRS; i++)
        TEST_ASSERT_EQ(scache_sector_owed(fx.vol, lba[i]), i == 0u, "it keeps no other back");
    fx_close(&fx);
}

/* `count` files of one entry each in the directory. */
static void fx_fill_dir_at(struct fx_volume *fx, uint32_t dir, uint32_t count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        char name[] = "F000";

        name[1] = (char)('0' + i / 100u);
        name[2] = (char)('0' + i / 10u % 10u);
        name[3] = (char)('0' + i % 10u);
        TEST_ASSERT_EQ(fat32_create_file_vol(fx->vol, dir, name), 0, "a large directory");
    }
}

/* While a file's long name is owed, another file whose name has the same checksum, at the end of a
 * large directory, finds its own slots beside its entry and does not read the directory, also when
 * a cluster begins between them. The entries of one sector are compared with one reading of it. */
static void test_fat32_owed_name_costs_no_directory_walk(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc at, far[2];
    struct fat32_file f, other;
    uint8_t buf[512];
    uint32_t i, sub[2];

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open_sized(&fx, 16384u, 8u), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fx_split_name(&fx, &at), 0, "a name in two sectors of one cluster");
    fx_fill_dir_at(&fx, FX_ROOT_CLUSTER, 150u);
    for (i = 0; i < 2u; i++) {          /* a long name over the edge, and a short one after it */
        fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, i ? "SUB1" : "SUB0");
        sub[i] = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, i ? "SUB1" : "SUB0");
        fx_fill_dir_at(&fx, sub[i], 253u + i);
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, sub[i], i ? "1Y.TXT" : "Long name.txt"), 0, "the last file");
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, sub[i], i ? "1Y.TXT" : "Long name.txt", &far[i]), 1, "found");
        TEST_ASSERT(far[i].byte_offset == 0 && far[i].cluster != sub[i] && far[i].run_entries == 2u - i,
                    "its entry begins a cluster");
    }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "1Y.TXT"), 0, "a file of the same checksum");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    fx_file_from_entry(&fx, "Long name.txt", &f);
    fx_file_from_entry(&fx, "1Y.TXT", &other);
    fx_one_landed(&fx, at.run_cluster, at.run_offset);
    TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "Long name.txt", "LONGNA~1.TXT", 0u) != 0,
                "a rename that cannot put the long name back");
    fx.watch_lo = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    fx.watch_hi = fx.sectors;
    fx.watch_sectors = 0;
    TEST_ASSERT_EQ(fat32_file_ops.close(&other.node), 0, "the other file closes");
    TEST_ASSERT(fx.watch_sectors <= 8u, "after a few sectors");
    for (i = 0; i < 2u; i++) {
        fx.watch_sectors = 0;
        TEST_ASSERT_EQ(fat32_name_still_owed(fx.vol, sub[i], cluster_to_sector(fx.vol, far[i].cluster), 0u,
                                             far[i].de.name), 0, "nor is a name at the edge of a cluster owed");
        TEST_ASSERT(fx.watch_sectors <= 4u, "after a few sectors too");
    }
    TEST_ASSERT_EQ(fat32_file_ops.close(&f.node), -1, "the first one's close reports its name");
    fx.fault_lba = FX_NO_FAULT;
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_file_ops.close(&f.node), 0, "until the device is well");

    /* Six slots and their entry in one sector, which stays owed for the entry before them. */
    fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "SUB");
    i = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "SUB");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, i, "FIRST"), 0, "an entry,");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, i, "A name of more than sixty-five letters, in six slots of a "
                                         "directory.txt"), 0, "and a long name");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, i, "A name of more than sixty-five letters, in six slots of a "
                                    "directory.txt", &at), 1, "found");
    TEST_ASSERT_EQ(at.run_entries, 7u, "in six slots");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    fx.fail_write_lba = cluster_to_sector(fx.vol, i);
    TEST_ASSERT_EQ(fat32_read_sector(fx.vol, cluster_to_sector(fx.vol, i), buf), 0, "its sector");
    buf[2u * 32u + 13u] ^= 1u;
    TEST_ASSERT_EQ(fat32_write_dir_sector(fx.vol, cluster_to_sector(fx.vol, i), buf), 0, "has a change");
    TEST_ASSERT_EQ(scache_flush(fx.vol), -1, "that is owed");
    fx.watch_calls = 0;
    TEST_ASSERT_EQ(fat32_dir_run_still_owed(fx.vol, &at), 0, "the name is whole");
    TEST_ASSERT_EQ(fx.watch_calls, 1u, "from one look at its slots and its entry");
    fx.watch_calls = 0;
    TEST_ASSERT_EQ(fat32_name_still_owed(fx.vol, i, cluster_to_sector(fx.vol, i), at.byte_offset, at.de.name), 0,
                   "nor is it owed");
    TEST_ASSERT_EQ(fx.watch_calls, 1u, "from one look too");
    fx_close(&fx);
}

/* Puts on the disk a full directory NAME of `clusters` clusters, the second at 200 and each `step`
 * after the one before, of files F0000 on: empty, or of one cluster each from `files` on. */
static void fx_plant_large_dir(struct fx_volume *fx, const char *name, uint32_t clusters, uint32_t step,
                               uint32_t files)
{
    uint32_t *fat1 = (uint32_t *)&fx->disk[FX_RESERVED * 512u];
    uint32_t *fat2 = (uint32_t *)&fx->disk[(FX_RESERVED + FX_FAT_SECTORS) * 512u];
    uint32_t at, k, i, n = 0;

    fat32_create_dir_vol(fx->vol, FX_ROOT_CLUSTER, name);
    at = fx_cluster_of(fx->vol, FX_ROOT_CLUSTER, name);
    TEST_ASSERT(at != 0u && scache_flush_all(fx->vol) == 0, "a directory on the device");
    scache_invalidate(fx->vol);
    for (k = 0; k < clusters; k++) {
        struct fat32_dir_entry *de =
            (struct fat32_dir_entry *)&fx->disk[cluster_to_sector(fx->vol, at) * 512u];
        uint32_t next = k + 1u < clusters ? 200u + k * step : 0x0FFFFFFFu;

        for (i = k ? 0u : 2u; i < FX_DIR_ENTRIES; i++, n++) {
            memset(&de[i], 0, sizeof(de[i]));
            memcpy(de[i].name, "F0000      ", 11);
            de[i].name[1] = (uint8_t)('0' + n / 1000u);
            de[i].name[2] = (uint8_t)('0' + n / 100u % 10u);
            de[i].name[3] = (uint8_t)('0' + n / 10u % 10u);
            de[i].name[4] = (uint8_t)('0' + n % 10u);
            de[i].attr = FAT32_ATTR_ARCHIVE;
            if (files) {
                de[i].first_cluster_lo = (uint16_t)(files + n);
                de[i].file_size = 512u;
                fat1[files + n] = fat2[files + n] = 0x0FFFFFFFu;
            }
        }
        fat1[at] = fat2[at] = next;
        at = next;
    }
}

/* The cluster before a name's is looked for once in the FAT chain of its directory, not on every
 * write, while another name with the same checksum is owed. A long name over three clusters needs
 * the clusters before two. */
static void test_fat32_cluster_before_a_name_is_remembered(void)
{
    enum { CLUSTERS = 31, STEP = 128, LAST = 200 + (CLUSTERS - 2) * STEP };     /* each link in its own sector */
    struct fx_volume fx;
    struct fat32_dirent_loc at;
    uint8_t buf[512];
    uint32_t sub, i;
    int slots;

    TEST_KLOG_SUPPRESS("fat32");
    for (slots = 0; slots <= 18; slots += 18) {
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        TEST_ASSERT_EQ(fx_split_name(&fx, &at), 0, "a long name");
        fx_plant_large_dir(&fx, "SUB", CLUSTERS, STEP, 0u);
        memcpy(&fx.disk[cluster_to_sector(fx.vol, LAST) * 512u], "1Y      TXT", 11);
        for (i = 1; i <= (uint32_t)slots; i++) {    /* its slots, backward through the clusters before */
            uint8_t *slot = &fx.disk[(cluster_to_sector(fx.vol, LAST - (i + 15u) / 16u * STEP) + 1u) * 512u -
                                     ((i - 1u) % 16u + 1u) * 32u];

            memset(slot, 'a', 32);
            slot[0] = (uint8_t)(i | (i == (uint32_t)slots ? LFN_LAST_ENTRY : 0u));
            slot[11] = FAT32_ATTR_LFN;
            slot[13] = fat32_lfn_checksum((const uint8_t *)"1Y      TXT");
        }
        sub = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "SUB");
        fx_one_landed(&fx, at.run_cluster, at.run_offset);
        TEST_ASSERT(fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "Long name.txt", "LONGNA~1.TXT", 0u) != 0,
                    "a rename that cannot put the long name back");
        fx.watch_lo = FX_RESERVED;
        fx.watch_hi = FX_RESERVED + FX_FAT_SECTORS;
        for (i = 0; i < 2u; i++) {
            uint32_t k;

            for (k = 0; k < SCACHE_SLOTS; k++)      /* the cache keeps no sector of the FAT */
                TEST_ASSERT_EQ(fat32_read_sector(fx.vol, cluster_to_sector(fx.vol, 3000u + k), buf), 0, "read");
            fx.watch_calls = 0;
            TEST_ASSERT_EQ(fat32_name_still_owed(fx.vol, sub, cluster_to_sector(fx.vol, LAST), 0u,
                                                 (const uint8_t *)"1Y      TXT"), 0, "the other name is not owed");
            TEST_ASSERT(i == 0 ? fx.watch_calls >= CLUSTERS - 2u : fx.watch_calls <= 2u, "the chain is walked once");
        }
        for (i = 0; i < FAT32_DIR_BEFORE && fx.vol->dir_before[i].cluster != LAST - STEP; i++)
            ;
        TEST_ASSERT(i < FAT32_DIR_BEFORE, "for the two clusters before, also when it needs one");
        fx_close(&fx);
    }
}

/* Two names of one file far apart in a directory of more names than the first pages of the
 * repair's list hold: the repair still finds the first of them. */
static void test_fat32_fsck_two_names_in_a_large_directory(void)
{
    enum { CLUSTERS = 70, LAST = 200 + CLUSTERS - 2 };
    struct fx_volume fx;
    struct fat32_dir_entry *second;
    struct fat32_dirent_loc at;
    uint32_t sub;

    TEST_KLOG_SUPPRESS("fsck");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_plant_large_dir(&fx, "SUB", CLUSTERS, 1u, 1000u);
    sub = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "SUB");
    second = (struct fat32_dir_entry *)&fx.disk[(cluster_to_sector(fx.vol, LAST) + 1u) * 512u] - 1;
    ((uint32_t *)&fx.disk[FX_RESERVED * 512u])[second->first_cluster_lo] = 0;
    ((uint32_t *)&fx.disk[(FX_RESERVED + FX_FAT_SECTORS) * 512u])[second->first_cluster_lo] = 0;
    second->first_cluster_lo = 1000u;           /* the file of F0000 */
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "repaired");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, sub, "F0000", &at) == 1, fat32_dir_lookup(fx.vol, sub, "F1117", &at) != 1,
                   "one of the two names is left");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, sub, "F1116", &at), 1, "and every other");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "with nothing more to repair");
    fx_close(&fx);
}

/* With free memory only in small pieces the copies of the FAT are compared in smaller requests,
 * not a sector at a time; and so is a run that is read twice. */
/* An allocation goes on from the start of the FAT when it reaches the end: a run that failed near
 * the end does not make it read all before it a sector at a time. */
static void test_fat32_scan_wraps_after_failed_run(void)
{
    struct fx_volume fx;
    struct fat32_fat_scan scan = { 0 };
    enum { FREE_ONE = (FX_FAT_SECTORS - 6u) * 128u + 5u };
    uint8_t last[512];
    uint32_t *disk_fat;
    uint32_t s, k, val, bad = 0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    scache_invalidate(fx.vol);
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + FX_FAT_SECTORS;
    fx.fail_read_lba = FX_RESERVED + FX_FAT_SECTORS - 2u;
    fx.fail_read_once = 1;
    fx.watch_calls = 0;
    fat32_fat_scan_begin(&scan, fat32_last_cluster(fx.vol));
    for (s = FX_FAT_SECTORS - 4u; s < FX_FAT_SECTORS; s++)
        bad += fat32_fat_scan_entry(fx.vol, &scan, s * FAT32_ENTRIES_PER_SECTOR, &val) != 0;
    TEST_ASSERT_EQ(fx.watch_calls, 5u, "two sectors, a run of two that fails, and those two alone");
    fx.watch_calls = 0;
    fat32_fat_scan_begin(&scan, (FX_FAT_SECTORS - 4u) * FAT32_ENTRIES_PER_SECTOR - 1u);
    for (s = 0; s < FX_FAT_SECTORS - 4u; s++)
        bad += fat32_fat_scan_entry(fx.vol, &scan, s * FAT32_ENTRIES_PER_SECTOR, &val) != 0;
    TEST_ASSERT_EQ(fx.watch_calls, 6u, "from the start again in runs of 1, 1, 2, 4, 8 and 12 sectors");
    TEST_ASSERT_EQ(bad, 0u, "every entry is read");
    fat32_fat_scan_end(&scan);

    /* An allocation from near the end: a cached sector there that cannot be read is asked of the
     * device once, not again by the pass over what lies before the hint. */
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    for (k = 2; k < FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR; k++)
        disk_fat[k] = 0x0FFFFFFFu;
    disk_fat[FREE_ONE] = FAT32_FREE;
    scache_invalidate(fx.vol);
    TEST_ASSERT_EQ(fat32_read_sector(fx.vol, FX_RESERVED + FX_FAT_SECTORS - 2u, last), 0, "a sector is cached");
    fx.fail_read_once = 0;
    fx.fail_read_lba = FX_RESERVED + FX_FAT_SECTORS - 2u;
    fx.watch_lo = fx.fail_read_lba;
    fx.watch_hi = fx.fail_read_lba + 1u;
    fx.watch_calls = 0;
    fx.vol->fsinfo_next_free = (FX_FAT_SECTORS - 4u) * FAT32_ENTRIES_PER_SECTOR;
    TEST_ASSERT_EQ(fat32_alloc_cluster(fx.vol), FREE_ONE, "the one free cluster is found before the hint");
    TEST_ASSERT_EQ(fx.watch_calls, 1u, "and the bad sector behind the hint was asked for once");
    fx.fail_read_lba = FX_NO_FAULT;
    fx_close(&fx);
}

/* A count of the free clusters reads the FAT in runs that double, takes a changed sector from the
 * cache, and makes do with shorter runs. */
static void test_fat32_whole_fat_in_runs(void)
{
    struct fx_volume fx;
    uint8_t last[512];
    uint32_t real, taken;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + FX_FAT_SECTORS;
    real = fat32_count_free_clusters(fx.vol);
    scache_invalidate(fx.vol);
    fx.watch_calls = 0;
    TEST_ASSERT_EQ(fat32_count_free_clusters(fx.vol), real, "the free clusters are counted");
    TEST_ASSERT_EQ(fx.watch_calls, 6u, "from runs of 1, 1, 2, 4, 8 and 16 sectors");
    taken = fat32_alloc_cluster(fx.vol);
    TEST_ASSERT(taken != 0, "a cluster is taken, in the cache alone");
    fx.vol->fsinfo_next_free = 3000u;               /* and one whose sector is in the middle of a run */
    TEST_ASSERT_EQ(fat32_alloc_cluster(fx.vol), 3000u, "and another far from it");
    TEST_ASSERT_EQ(fat32_count_free_clusters(fx.vol), real - 2u, "and both are counted as the cache has them");
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "both are stored");
    scache_invalidate(fx.vol);
    pmm_alloc_fail_runs_set(task_current(), 2u);
    fx.watch_calls = 0;
    TEST_ASSERT_EQ(fat32_count_free_clusters(fx.vol), real - 2u, "with single pages alone the count is the same");
    pmm_alloc_fail_runs_clear();
    TEST_ASSERT_EQ(fx.watch_calls, 7u, "from runs of at most eight sectors");
    scache_invalidate(fx.vol);
    TEST_ASSERT_EQ(fat32_read_sector(fx.vol, FX_RESERVED + FX_FAT_SECTORS - 1u, last), 0, "the last sector is cached");
    fx.fail_read_lba = FX_RESERVED + FX_FAT_SECTORS - 1u;          /* and can no longer be read */
    fx.watch_lo = fx.fail_read_lba;
    fx.watch_calls = 0;
    TEST_ASSERT_EQ(fat32_count_free_clusters(fx.vol), real - 2u, "the count takes it from the cache");
    TEST_ASSERT_EQ(fx.watch_calls, 1u, "after one run that held it");
    scache_invalidate(fx.vol);
    fx.watch_calls = 0;
    TEST_ASSERT_EQ(fat32_count_free_clusters(fx.vol), (uint32_t)FSINFO_UNKNOWN, "uncached, it leaves no count");
    TEST_ASSERT_EQ(fx.watch_calls, 2u, "after one run and one look at it alone");
    fx.fail_read_lba = FX_NO_FAULT;
    fx_close(&fx);
}

static void test_fat32_compare_with_less_memory(void)
{
    struct fx_volume fx;
    uint8_t *buf;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + 2u * FX_FAT_SECTORS;
    buf = (uint8_t *)pmm_alloc_run(FX_FAT_SECTORS / 8u);
    TEST_ASSERT(buf != (uint8_t *)0, "a buffer");
    pmm_alloc_fail_runs_set(task_current(), 9u);
    fx.watch_calls = 0;
    TEST_ASSERT_EQ(fat32_compare_repair_fats(fx.vol, 0), 0, "the copies are equal");
    TEST_ASSERT_EQ(fx.watch_calls, 2u, "in one request for each copy from eight pages");
    pmm_alloc_fail_runs_set(task_current(), 3u);
    fx.watch_calls = 0;
    TEST_ASSERT_EQ(fat32_compare_repair_fats(fx.vol, 0), 0, "the copies are equal");
    TEST_ASSERT_EQ(fx.watch_calls, 2u * FX_FAT_SECTORS / 8u, "a page of each at a time from two");
    pmm_alloc_fail_runs_set(task_current(), 2u);
    fx.watch_calls = 0;
    TEST_ASSERT_EQ(fat32_compare_repair_fats(fx.vol, 0), 0, "the copies are equal");
    TEST_ASSERT_EQ(fx.watch_calls, 2u * FX_FAT_SECTORS / 4u, "and half a page of each from one");
    pmm_alloc_fail_runs_set(task_current(), 3u);
    if (buf) {
        fx.watch_calls = 0;
        TEST_ASSERT_EQ(fat32_read_proved(fx.vol, FX_RESERVED, FX_FAT_SECTORS, buf), 0, "a run is read");
        TEST_ASSERT_EQ(fx.watch_calls, FX_FAT_SECTORS / 16u, "two pages at a time");
    }
    pmm_alloc_fail_runs_clear();
    if (buf)
        pmm_free_run(buf, FX_FAT_SECTORS / 8u);
    fx_close(&fx);
}

/* An overwrite asks once whether the file's name is on the device. */
static void test_fat32_overwrite_asks_for_the_name_once(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    struct fat32_dirent_loc at;
    uint8_t buf[512];
    uint32_t lba, old = 0;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "FIRST"), 0, "an entry");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "OVER.TXT"), 0, "and the file's");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    fx_file_from_entry(&fx, "OVER.TXT", &f);
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "FIRST", &at), 1, "found");
    lba = cluster_to_sector(fx.vol, at.cluster);
    TEST_ASSERT_EQ(fat32_read_sector(fx.vol, lba, buf), 0, "their sector");
    buf[at.byte_offset + 13u] ^= 1u;
    TEST_ASSERT_EQ(fat32_write_dir_sector(fx.vol, lba, buf), 0, "has a change");
    fx.fail_write_lba = lba;
    TEST_ASSERT_EQ(scache_flush(fx.vol), -1, "that is owed");
    fx.fail_write_lba = FX_NO_FAULT;
    fx.watch_lo = lba;
    fx.watch_hi = lba + 1u;
    fx.watch_calls = 0;
    TEST_ASSERT_EQ(fat32_replace_entry(fx.vol, &f, 0u, 0, &old), 0, "it is overwritten");
    TEST_ASSERT_EQ(fx.watch_calls, 3u, "the walk to it, its name, and what its sector owes");
    fx_close(&fx);
}

/* An overwrite beside a directory sector the device refuses: its own chain is freed, and once
 * the device is well the volume shuts down clean. */
static void test_fat32_replace_asks_no_repair_for_others(void)
{
    struct fx_volume fx;
    struct fat32_file root, other;
    struct vfs_node *n;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES - 1u);
    TEST_ASSERT(fx_populated(&fx, &root, "OTHER.TXT", 0u) != NULL, "a file in the first sector");
    n = fx_populated(&fx, &root, "MINE.TXT", 0u);
    TEST_ASSERT(n != NULL, "and one in the next");
    if (!n) { fx_close(&fx); return; }
    fx_file_from_entry(&fx, "OTHER.TXT", &other);
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    fx_owe_entry(&fx, &other);
    TEST_ASSERT(scache_sector_owed(fx.vol, (uint32_t)fx.fault_lba), "the first sector is owed");
    TEST_ASSERT_EQ(n->ops->replace(n, 0u), 0, "the other file is overwritten");
    fx.fault_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_flush_disk(fx.vol), 0, "a device that is well takes it all");
    TEST_ASSERT(!fx.vol->needs_repair, "nothing is left for a repair");
    fx_close(&fx);
}

/* The same beside a FAT sector the device refuses, and over the overwrite's own: a free that is
 * owed is stored by the volume's flush, and leaves nothing for a repair. */
static void test_fat32_replace_beside_an_owed_free(void)
{
    static const uint8_t one[512];
    struct fx_volume fx;
    struct fat32_file root;
    struct fat32_dirent_loc at;
    struct vfs_node *gone, *mine;
    uint32_t own, was;

    TEST_KLOG_SUPPRESS("fat32");
    for (own = 0; own < 2u; own++) {
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_root_dir(&fx, &root);
        fx.vol->fsinfo_next_free = 3u * FAT32_ENTRIES_PER_SECTOR + 1u;
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "GONE.TXT"), 0, "a file in FAT sector 3");
        fx.vol->fsinfo_next_free = 5u * FAT32_ENTRIES_PER_SECTOR + 1u;
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "MINE.TXT"), 0, "one in FAT sector 5");
        gone = fat32_dir_ops.finddir(&root.node, "GONE.TXT");
        mine = fat32_dir_ops.finddir(&root.node, "MINE.TXT");
        TEST_ASSERT(gone != NULL && mine != NULL, "both open");
        if (!gone || !mine) { fx_close(&fx); return; }
        TEST_ASSERT_EQ(fat32_file_ops.write(gone, 0, sizeof(one), one), (int)sizeof(one), "of one cluster");
        TEST_ASSERT_EQ(fat32_file_ops.write(mine, 0, sizeof(one), one), (int)sizeof(one), "each");
        TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "on the device");
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "MINE.TXT", &at), 1, "found");
        was = fx_first_cluster(&at);
        TEST_ASSERT_EQ(was / FAT32_ENTRIES_PER_SECTOR, 5u, "as said");

        fx.fail_write_lba = FX_RESERVED + (own ? 5u : 3u);
        if (!own)
            (void)fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "GONE.TXT");
        TEST_ASSERT_EQ(mine->ops->replace(mine, 0u), 0, "the other is overwritten");
        TEST_ASSERT_EQ(fat32_flush_disk(fx.vol), -1, "a free is owed");
        fx.fail_write_lba = FX_NO_FAULT;
        TEST_ASSERT_EQ(fat32_flush_disk(fx.vol), 0, "a device that is well takes it");
        TEST_ASSERT_EQ(((uint32_t *)(fx.disk + FX_RESERVED * 512u))[was] & 0x0FFFFFFFu, 0u, "the cluster is free");
        TEST_ASSERT(!fx.vol->needs_repair, "and nothing is left for a repair");
        TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "as a check finds");
        fx_close(&fx);
    }
}

/* A free the device refused is stored at the shutdown. A power cut there keeps the disk of the last
 * sync and any one write since: no disk with a clean marker still has the cluster taken. */
static void test_fat32_clean_marker_after_an_owed_free(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *mine;
    const uint32_t *fat;
    uint32_t at, was, clean = 0, writes = 1u;

    TEST_KLOG_SUPPRESS("fat32");
    for (at = 0; at < writes; at++) {
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_root_dir(&fx, &root);
        fx.vol->fsinfo_next_free = 5u * FAT32_ENTRIES_PER_SECTOR + 1u;
        mine = fx_populated(&fx, &root, "MINE.TXT", 0u);
        TEST_ASSERT(mine != NULL, "a file in FAT sector 5");
        was = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "MINE.TXT");
        TEST_ASSERT_EQ(was / FAT32_ENTRIES_PER_SECTOR, 5u, "as said");
        TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "on the device");
        fx.fail_write_lba = FX_RESERVED + 5u;
        if (mine)
            TEST_ASSERT_EQ(mine->ops->replace(mine, 0u), 0, "it is overwritten");
        TEST_ASSERT_EQ(fat32_flush_disk(fx.vol), -1, "and its free is owed");
        fx.fail_write_lba = FX_NO_FAULT;

        fx.synced = (uint8_t *)pmm_alloc_run(fx.disk_pages);
        fx.early = (uint8_t *)pmm_alloc_run(fx.disk_pages);
        TEST_ASSERT(fx.synced != NULL && fx.early != NULL, "two more disks");
        if (fx.synced && fx.early) {
            memcpy(fx.synced, fx.disk, FX_SECTORS * 512u);
            memcpy(fx.early, fx.disk, FX_SECTORS * 512u);
            writes = fx.writes;
            fx.early_at = writes + at;
            TEST_ASSERT_EQ(fat32_mark_clean(fx.vol), 0, "the volume is marked clean");
            TEST_ASSERT_EQ(fat32_flush_disk(fx.vol), 0, "and stored");
            writes = fx.writes - writes;
            fat = (const uint32_t *)(fx.early + FX_RESERVED * 512u);
            if (fat[1] & 0x08000000u) {
                clean++;
                TEST_ASSERT_EQ(fat[was] & 0x0FFFFFFFu, 0u, "a clean disk has the cluster free");
            }
        }
        if (fx.synced)
            pmm_free_run(fx.synced, fx.disk_pages);
        if (fx.early)
            pmm_free_run(fx.early, fx.disk_pages);
        fx.synced = NULL;
        fx.early = NULL;
        fx_close(&fx);
    }
    TEST_ASSERT(clean != 0u, "one of the writes is the marker");
}

/* A deleted file's clusters cannot be marked free: that is owed to the volume, not to the other
 * files, which close; its flush reports it. A write that needs the same sector does fail. */
static void test_fat32_owed_free_fails_no_other_close(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *keep, *grow;
    struct fat32_dirent_loc at;
    static const uint8_t two[1024];
    uint32_t gone;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    keep = fx_populated(&fx, &root, "KEEP.TXT", 0u);
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "GONE.TXT"), 0, "another file");
    grow = fat32_dir_ops.finddir(&root.node, "GONE.TXT");
    TEST_ASSERT(keep != NULL && grow != NULL, "both open");
    if (!keep || !grow) { fx_close(&fx); return; }
    /* Two clusters, so that a new file on the first of them needs a change of its FAT sector. */
    TEST_ASSERT_EQ(fat32_file_ops.write(grow, 0, sizeof(two), two), (int)sizeof(two), "of two clusters");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "GONE.TXT", &at), 1, "found");
    gone = fx_first_cluster(&at);
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");

    fx.fail_write_lba = FX_RESERVED;                /* the first FAT sector */
    (void)fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "GONE.TXT");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "GONE.TXT", &at), 0, "the file is gone");
    TEST_ASSERT_EQ(fat32_file_ops.close(keep), 0, "another file closes");
    TEST_ASSERT(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "NONE.TXT") != 0,
                "a new file needs the sector and is refused");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, gone), FAT32_FREE, "with its cluster given back");
    TEST_ASSERT_EQ(fat32_file_ops.close(keep), 0, "another file still closes");
    TEST_ASSERT_EQ(fat32_flush_disk(fx.vol), -1, "the volume's flush reports what is owed");
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_flush_disk(fx.vol), 0, "a device that is well takes it all");
    TEST_ASSERT_EQ(((uint32_t *)(fx.disk + FX_RESERVED * 512u))[gone] & 0x0FFFFFFFu, 0u, "the cluster is free");
    fx_close(&fx);
}

/* An empty file is grown, its first cluster lands and its size does not. The directory was
 * listed before: a later open sees the cluster, and the growth goes through. */
static void test_fat32_failed_growth_drops_the_listing(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "GROW.BIN"), 0, "an empty file");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on the device");
    fx_root_dir(&fx, &root);
    n = fat32_dir_ops.finddir(&root.node, "GROW.BIN");
    TEST_ASSERT(n != NULL, "opened");
    if (!n) { fx_close(&fx); return; }
    /* A new file has its cluster already: cut to nothing, it has none. */
    TEST_ASSERT(fat32_file_ops.truncate(n, 100u) == 0 && fat32_file_ops.truncate(n, 0u) == 0 &&
                scache_flush(fx.vol) == 0, "grown, and cut to nothing");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "GROW.BIN"), 0u, "it has no cluster");
    n = fat32_dir_ops.finddir(&root.node, "GROW.BIN");
    TEST_ASSERT(n != NULL && fx.vol->dir_cache_valid, "opened from a listing");
    if (!n) { fx_close(&fx); return; }
    fx.fault_from = 1u;                     /* past the write that names the cluster */
    fx.fault_to = ~0u;
    fx.fault_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT(fat32_file_ops.truncate(n, 100u) != 0, "the growth fails with its size");
    fx.fault_lba = FX_NO_FAULT;
    TEST_ASSERT(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "GROW.BIN") != 0u, "the entry has its cluster");
    n = fat32_dir_ops.finddir(&root.node, "GROW.BIN");
    TEST_ASSERT(n != NULL, "opened again");
    if (n) {
        TEST_ASSERT_EQ(((struct fat32_file *)n->fs_data)->first_cluster,
                       fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "GROW.BIN"), "with that cluster");
        TEST_ASSERT_EQ(fat32_file_ops.truncate(n, 100u), 0, "and it grows");
    }
    fx_close(&fx);
}

/* An overwrite that cannot be confirmed stops the volume's writes. Nothing else was owed, so
 * another file closes without an error, and lookups still see the old entry. */
static void test_fat32_unverifiable_overwrite_owes_nothing(void)
{
    struct fx_volume fx;
    struct fat32_file root, f;
    struct fat32_dirent_loc at;
    struct vfs_node *other;
    uint32_t old = 0;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    TEST_ASSERT(fx_populated(&fx, &root, "FILE.TXT", 0u) != NULL, "a file with data");
    other = fx_populated(&fx, &root, "OTHER.TXT", 0u);
    TEST_ASSERT(other != NULL, "and another");
    if (!other) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(other->ops->close(other), 0, "which closes");
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "nothing is owed");
    fx_file_from_entry(&fx, "FILE.TXT", &f);
    fx.fault_from = 0u;
    fx.fault_to = ~0u;
    fx.fault_reads = 1;
    fx.fault_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT_EQ(fat32_replace_entry(fx.vol, &f, 0u, 0, &old), -1, "an overwrite nobody can confirm");
    fx.fault_reads = 0;
    fx.fail_read_lba = FX_NO_FAULT;
    fx.fault_lba = FX_NO_FAULT;
    TEST_ASSERT(fx.vol->read_only && fx.vol->needs_repair, "stops the volume until a repair");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "with nothing left to write");
    TEST_ASSERT_EQ(other->ops->close(other), 0, "the other file still closes");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "FILE.TXT", &at), 1, "the file is seen");
    TEST_ASSERT_EQ(at.de.file_size, 5u, "as it was");
    fx_close(&fx);
}

/* The same where the entry was owed, and the overwrite's first write lands it: once it has, the
 * unconfirmed overwrite leaves nothing owed either. */
static void test_fat32_unverifiable_overwrite_after_an_owed_one(void)
{
    struct fx_volume fx;
    struct fat32_file root, f;
    struct vfs_node *other;
    uint32_t old = 0;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    TEST_ASSERT(fx_populated(&fx, &root, "FILE.TXT", 0u) != NULL, "a file with data");
    other = fx_populated(&fx, &root, "OTHER.TXT", 0u);
    TEST_ASSERT(other != NULL, "and another");
    if (!other) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "nothing is owed");
    fx_file_from_entry(&fx, "FILE.TXT", &f);
    fx_owe_entry(&fx, &f);
    fx.fault_reads = 1;         /* the device takes one write, and then answers nothing */
    fx.fault_seen = 0u;
    fx.fault_from = 1u;
    TEST_ASSERT_EQ(fat32_replace_entry(fx.vol, &f, 0u, 0, &old), -1, "an overwrite nobody can confirm");
    TEST_ASSERT(fx.fault_seen >= 2u, "after the write that landed what was owed");
    fx.fault_reads = 0;
    fx.fail_read_lba = FX_NO_FAULT;
    fx.fault_lba = FX_NO_FAULT;
    TEST_ASSERT(fx.vol->read_only && fx.vol->needs_repair, "stops the volume until a repair");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "with nothing left to write");
    TEST_ASSERT_EQ(other->ops->close(other), 0, "the other file still closes");
    fx_close(&fx);
}

/* The same with a sector of another directory still owed, whose writer has been told: it fails no
 * other file's close, before the volume stops or after, and a flush of everything reports it. */
static void test_fat32_unverifiable_overwrite_beside_an_owed_directory(void)
{
    struct fx_volume fx;
    struct fat32_file root, f;
    struct vfs_node *other;
    uint8_t buf[512];
    uint32_t old = 0, owed;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    TEST_ASSERT(fx_populated(&fx, &root, "FILE.TXT", 0u) != NULL, "a file with data");
    other = fx_populated(&fx, &root, "OTHER.TXT", 0u);
    TEST_ASSERT(other != NULL, "and another");
    if (!other) { fx_close(&fx); return; }
    fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "SUB");
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "nothing is owed");
    owed = cluster_to_sector(fx.vol, fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "SUB"));
    TEST_ASSERT_EQ(fat32_read_sector(fx.vol, owed, buf), 0, "the other directory");
    memcpy(&buf[64], "NEW     TXT", 11);
    buf[64 + 11] = FAT32_ATTR_ARCHIVE;
    fx.fail_write_lba = owed;
    TEST_ASSERT_EQ(fat32_write_dir_sector(fx.vol, owed, buf), 0, "gets a name");
    TEST_ASSERT(scache_flush(fx.vol) != 0, "that does not land, and its writer hears of it");
    TEST_ASSERT_EQ(other->ops->close(other), 0, "a file closes");
    fx_file_from_entry(&fx, "FILE.TXT", &f);
    fx.fault_from = 0u;
    fx.fault_to = ~0u;
    fx.fault_reads = 1;
    fx.fault_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT_EQ(fat32_replace_entry(fx.vol, &f, 0u, 0, &old), -1, "an overwrite nobody can confirm");
    fx.fault_reads = 0;
    fx.fail_read_lba = FX_NO_FAULT;
    fx.fault_lba = FX_NO_FAULT;
    TEST_ASSERT(fx.vol->read_only && fx.vol->needs_repair, "stops the volume until a repair");
    TEST_ASSERT_EQ(other->ops->close(other), 0, "the file still closes");
    TEST_ASSERT(scache_flush_all(fx.vol) != 0, "and a flush of everything reports the name");
    fx_close(&fx);
}

/* Every slot holds a sector whose failure was reported, and the device recovers: the next write
 * of another sector gets a slot, with no flush asked for. */
static void test_fat32_recovered_device_frees_slots(void)
{
    struct fx_volume fx;
    uint8_t buf[512];
    uint32_t i, base;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    base = FX_SECTORS - SCACHE_SLOTS;
    memset(buf, 0x41, sizeof(buf));
    fx.fail_write_lba = base;
    fx.fail_write_more = SCACHE_SLOTS - 1u;
    for (i = 0; i < SCACHE_SLOTS; i++)
        TEST_ASSERT_EQ(fat32_write_dir_sector(fx.vol, base + i, buf), 0, "a sector is cached");
    TEST_ASSERT(scache_flush(fx.vol) != 0, "none lands, and the writer hears of it");
    TEST_ASSERT(fat32_write_dir_sector(fx.vol, base - 1u, buf) != 0, "no slot while none can land");
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_write_dir_sector(fx.vol, base - 1u, buf), 0, "one as soon as they can");
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "and nothing was lost");
    for (i = 0; i <= SCACHE_SLOTS; i++)
        TEST_ASSERT_EQ(fx.disk[(base - 1u + i) * 512u], 0x41u, "each sector is on the device");
    fx_close(&fx);
}

/* What became of an entry is told by its own sector: a FAT sector that fails in the same flush
 * takes nothing back, though the entry's sector can no longer be read. */
static void test_fat32_entry_result_is_its_own(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    struct fat32_dirent_loc at;
    uint8_t buf[512];

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "FILE.TXT");
    fx_file_from_entry(&fx, "FILE.TXT", &f);
    TEST_ASSERT_EQ(fat32_read_sector(fx.vol, FX_RESERVED + 1u, buf), 0, "a FAT sector");
    buf[511] ^= 0x08u;
    TEST_ASSERT_EQ(fat32_write_sector(fx.vol, FX_RESERVED + 1u, buf), 0, "that changes");
    fx.fail_write_lba = FX_RESERVED + 1u;
    fx.fail_read_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT_EQ(fat32_set_basic(fx.vol, &f, NULL, NULL, NULL, FAT32_ATTR_HIDDEN), 0, "the entry landed");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT(scache_flush(fx.vol) != 0, "the FAT sector did not");
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(scache_flush_all(fx.vol), 0, "until the device is well");
    fx_cold(&fx);
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "FILE.TXT", &at), 1, "the file is found");
    TEST_ASSERT(at.de.attr & FAT32_ATTR_HIDDEN, "with the attribute reported set");
    fx_close(&fx);
}

/* An overwrite that did not land is judged by its own entry: another one the sector still owes
 * does not make the volume read-only. */
static void test_fat32_replace_ignores_other_owed_entries(void)
{
    struct fx_volume fx;
    struct fat32_file a, b;
    uint32_t old = 0, chain;

    TEST_KLOG_SUPPRESS("fat32");
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "OWED.TXT");
    fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "FILE.TXT");
    fx_file_from_entry(&fx, "FILE.TXT", &b);
    TEST_ASSERT_EQ(fat32_file_ops.write(&b.node, 0, 5, (const uint8_t *)"hello"), 5, "a file with data");
    chain = b.first_cluster;
    fx_file_from_entry(&fx, "OWED.TXT", &a);
    fx.fault_from = 0u;
    fx.fault_to = ~0u;
    fx.fault_landed = ~0u;
    fx.fault_reads = 1;
    fx.fault_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT(fat32_set_basic(fx.vol, &a, NULL, NULL, NULL, FAT32_ATTR_HIDDEN) != 0, "a change nobody can confirm");
    fx.fault_landed = 0u;
    fx.fault_reads = 0;
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_replace_entry(fx.vol, &b, 0u, 0, &old), -1, "the overwrite does not land");
    TEST_ASSERT_EQ(old, 0u, "so its data is not given up");
    TEST_ASSERT_EQ(fx.vol->read_only, 0, "and the volume goes on");
    fx.fault_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_replace_entry(fx.vol, &b, 0u, 0, &old), 0, "it lands once the device is well");
    TEST_ASSERT_EQ(old, chain, "and gives up the old data");
    fx_cold(&fx);
    TEST_ASSERT_EQ(fx_size_on_disk(&fx, "FILE.TXT"), 0u, "the file is empty on the device");
    fx_close(&fx);
}

/* A directory entry that leads back to the root, or to a grandparent, ends the
 * walk: neither has an earlier owner in its own directory (the ".." there
 * names the parent), so only the walk's own record of directories already
 * walked can stop it. fsck reports both, repair drops them, and the tree
 * under the first path stays whole. */
static void test_fat32_fsck_directory_cycle_ends(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc loc;
    uint32_t d1, d2, d3;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "D1"), 0, "D1 created");
    d1 = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "D1");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, d1, "D2"), 0, "D2 created");
    d2 = fx_cluster_of(fx.vol, d1, "D2");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, d2, "D3"), 0, "D3 created");
    d3 = fx_cluster_of(fx.vol, d2, "D3");
    TEST_ASSERT(d1 >= 2u && d2 >= 2u && d3 >= 2u, "the directories have clusters");
    fx_plant_dir_entry(&fx, d2, "ROOT       ", FX_ROOT_CLUSTER);
    fx_plant_dir_entry(&fx, d3, "LOOP       ", d1);
    TEST_ASSERT(fat32_fsck(fx.vol, 0) != 0, "a read-only pass reports the loops and returns");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "a repair pass drops them");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "and the volume reads clean");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, d2, "ROOT", &loc), 0, "the entry back to the root is gone");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, d3, "LOOP", &loc), 0, "and so is the loop");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, d2, "D3"), d3, "while D3 stays where it was");
    fx_close(&fx);
}

/* A half-done FAT update writes the unknown count to FSInfo at the next flush,
 * so a later clean mount cannot trust the number from before it. */
static void test_fat32_partial_update_unknowns_fsinfo_on_disk(void)
{
    struct fx_volume fx;
    uint32_t *disk_fat;
    uint8_t *fsi;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.vol->bpb.fs_info_sector = 1u;
    fsi = fx.disk + 512u;
    *(uint32_t *)(fsi + 0) = FSINFO_LEAD_SIG;
    *(uint32_t *)(fsi + 484) = FSINFO_STRUCT_SIG;
    *(uint32_t *)(fsi + 488) = 100u;
    *(uint32_t *)(fsi + 492) = 3u;
    *(uint32_t *)(fsi + 508) = FSINFO_TRAIL_SIG;
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[300] = 0x0FFFFFFFu;
    disk_fat[FX_FAT_SECTORS * 128u + 300u] = 0x0FFFFFFFu;
    scache_invalidate(fx.vol);
    fat32_load_fsinfo(fx.vol, 1, FSINFO_UNKNOWN);
    TEST_ASSERT_EQ(fx.vol->fsinfo_dirty, 0, "a trusted count needs no write-back");
    fx.fail_read_lba = FX_RESERVED + FX_FAT_SECTORS + 300u / 128u;
    fat32_free_chain(fx.vol, 300u);
    fx.fail_read_lba = FX_NO_FAULT;
    fat32_fsinfo_flush(fx.vol);
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "FSInfo on disk");
    TEST_ASSERT_EQ(*(uint32_t *)(fsi + 488), (uint32_t)FSINFO_UNKNOWN, "the stale count is replaced by unknown");
    fx_close(&fx);
}

/* A count taken from the FAT is the count: confirming it reads nothing. */
static void test_fat32_count_free_bytes_trusts_a_counted_value(void)
{
    struct fx_volume fx;
    uint64_t first = 0, second = 0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_get_free_bytes(fx.vol, &first), 0, "the first query counts the FAT");
    scache_invalidate(fx.vol);
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + 2u * FX_FAT_SECTORS;
    fx.watch_sectors = 0;
    TEST_ASSERT_EQ(fat32_count_free_bytes(fx.vol, &second), 0, "the confirmation answers");
    TEST_ASSERT_EQ(second, first, "with the same count");
    TEST_ASSERT_EQ(fx.watch_sectors, 0u, "without reading the FAT again");
    fx_close(&fx);
}

/* A shrink of a tail fragmented past one page of recorded runs frees all of it,
 * and counts each cluster once. */
static void test_fat32_shrink_frees_fragmented_tail(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc loc;
    struct fat32_dir_entry *de;
    uint32_t *disk_fat;
    uint32_t c, left = 0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "frag.bin"), 0, "file created");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "frag.bin", &loc), 1, "and found");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "the cache is on disk first");
    scache_invalidate(fx.vol);
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    for (c = 1000u; c < 2200u; c += 2u) {            /* 600 clusters, no two adjacent */
        uint32_t v = (c + 2u < 2200u) ? c + 2u : 0x0FFFFFFFu;

        disk_fat[c] = v;
        disk_fat[FX_FAT_SECTORS * 128u + c] = v;
    }
    de = (struct fat32_dir_entry *)(fx.disk + cluster_to_sector(fx.vol, loc.cluster) * 512u
                                    + loc.byte_offset);
    de->first_cluster_hi = 0;
    de->first_cluster_lo = 1000u;
    de->file_size = 600u * 512u;
    fat32_dir_cache_invalidate(fx.vol);
    fx.vol->fsinfo_free_count = 100u;
    TEST_ASSERT_EQ(fat32_truncate(fx.vol, FX_ROOT_CLUSTER, "frag.bin", 512u), 0, "shrunk to one cluster");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "and on disk");
    TEST_ASSERT_EQ(disk_fat[1000] & 0x0FFFFFFFu, 0x0FFFFFFFu, "the kept cluster ends the chain");
    for (c = 1002u; c < 2200u; c += 2u)
        if ((disk_fat[c] & 0x0FFFFFFFu) != 0u)
            left++;
    TEST_ASSERT_EQ(left, 0u, "every fragment of the tail is free");
    TEST_ASSERT_EQ(fx.vol->fsinfo_free_count, 100u + 599u, "and each is counted once");
    fx_close(&fx);
}

/* A directory whose FAT sector cannot be read is not walked, and is not queued
 * again and again: on a self-referencing directory the walk used to loop. */
static void test_fat32_fsck_unreadable_directory_chain_ends(void)
{
    TEST_KLOG_EXPECT("fsck", "FAT entry for cluster 300 unreadable");
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    struct fat32_dir_entry *de;
    uint32_t *disk_fat;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.vol->bpb.num_fats = 1u;
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[300] = 0x0FFFFFFFu;
    de = (struct fat32_dir_entry *)(fx.disk + cluster_to_sector(fx.vol, 300u) * 512u);
    memcpy(de[0].name, ".          ", 11);
    de[0].attr = FAT32_ATTR_DIRECTORY;
    de[0].first_cluster_lo = 300u;
    memcpy(de[1].name, "..         ", 11);
    de[1].attr = FAT32_ATTR_DIRECTORY;
    fx_plant_dir_entry(&fx, FX_ROOT_CLUSTER, "D1         ", 300u);
    fx_plant_dir_entry(&fx, 300u, "SELF       ", 300u);
    scache_invalidate(fx.vol);
    fx.fail_read_lba = FX_RESERVED + 300u / 128u;
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "fsck reports the unreadable chain and returns");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(disk_fat[300], 0x0FFFFFFFu, "and frees nothing");
    fx_close(&fx);
}

/* A file and a directory starting at the same cluster, met in either order:
 * fsck cannot tell which owns it, so it drops neither and frees nothing. */
static void test_fat32_fsck_file_directory_collision_refused(void)
{
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    struct fat32_dirent_loc loc;
    struct fat32_file f;
    static uint8_t blk[512];
    uint32_t x, d1, d2;

    /* The file first: a directory in another parent claims its cluster. */
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'f', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, sizeof(blk), blk), (int)sizeof(blk), "file written");
    x = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "F.BIN");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "D1"), 0, "D1 created");
    d1 = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "D1");
    fx_plant_dir_entry(&fx, d1, "DX         ", x);
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "fsck refuses the collision");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, d1, "DX", &loc), 1, "and drops no directory entry");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), x, "nor the file");
    fx_close(&fx);

    /* The directory first: a file in another parent claims its first cluster. */
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "D1"), 0, "D1 created");
    d1 = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "D1");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "D2"), 0, "D2 created");
    d2 = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "D2");
    fx_plant_entry(&fx, d2, "FX      BIN", d1, 0x20u);
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "fsck refuses the collision");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, d2, "FX.BIN", &loc), 1, "and drops no file entry");
    TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "D1"), d1, "nor the directory");
    fx_close(&fx);
}

/* A directory whose chain links to itself is scanned a few times, not once
 * per cluster of the volume. */
static void test_fat32_fsck_self_linked_directory_scan_bounded(void)
{
    struct fx_volume fx;
    uint32_t *disk_fat;
    uint32_t d1, lba;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "D1"), 0, "D1 created");
    d1 = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "D1");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[d1] = d1;
    disk_fat[FX_FAT_SECTORS * 128u + d1] = d1;
    lba = cluster_to_sector(fx.vol, d1);
    {
        /* A full cluster (no end marker), so the scan follows the chain. */
        struct fat32_dir_entry *de = (struct fat32_dir_entry *)(fx.disk + lba * 512u);
        uint32_t i;

        for (i = 2; i < 16u; i++) {
            memcpy(de[i].name, "FILLER  BIN", 11);
            de[i].name[6] = (uint8_t)('A' + i);
            de[i].attr = 0x20u;
        }
    }
    fx.watch_lo = lba;
    fx.watch_hi = lba + 1u;
    fx.watch_sectors = 0;
    TEST_ASSERT(fat32_fsck(fx.vol, 0) != 0, "a read-only pass reports the loop");
    TEST_ASSERT(fx.watch_sectors <= 4u, "and reads the directory a few times, not thousands");
    fx_close(&fx);
}

/* fsck's lost-cluster pass reads an unreadable FAT sector once in a run and once alone, not
 * once for each of its 128 entries. */
static void test_fat32_fsck_unreadable_fat_sector_read_once(void)
{
    struct fx_volume fx;
    uint32_t lba;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.vol->bpb.num_fats = 1u;
    scache_invalidate(fx.vol);
    lba = FX_RESERVED + 5u;                          /* clusters 640..767: no chain */
    fx.fail_read_lba = lba;
    fx.watch_lo = lba;
    fx.watch_hi = lba + 1u;
    fx.watch_calls = 0;
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "the unreadable sector fails the pass");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx.watch_calls, 2u, "after reading it once in a run and once alone");
    TEST_ASSERT_EQ(fx.vol->fsinfo_free_count, (uint32_t)FSINFO_UNKNOWN, "and the count is unknown");
    fx_close(&fx);
}

/* The clean marker waits for the FSInfo count to reach the device: a volume
 * whose count did not land stays dirty, so its next mount counts again. */
static void test_fat32_clean_marker_waits_for_fsinfo(void)
{
    struct fx_volume fx;
    uint32_t *disk_fat;
    uint8_t *fsi;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.vol->bpb.fs_info_sector = 1u;
    fsi = fx.disk + 512u;
    *(uint32_t *)(fsi + 0) = FSINFO_LEAD_SIG;
    *(uint32_t *)(fsi + 484) = FSINFO_STRUCT_SIG;
    *(uint32_t *)(fsi + 488) = 100u;
    *(uint32_t *)(fsi + 492) = 3u;
    *(uint32_t *)(fsi + 508) = FSINFO_TRAIL_SIG;
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[1] &= ~0x08000000u;                     /* in use: not clean */
    disk_fat[FX_FAT_SECTORS * 128u + 1u] &= ~0x08000000u;
    scache_invalidate(fx.vol);
    fat32_load_fsinfo(fx.vol, 1, FSINFO_UNKNOWN);
    fat32_free_count_lost(fx.vol);                   /* the count must be rewritten */
    fx.fail_write_lba = 1u;
    fat32_mark_clean(fx.vol);
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_flush_disk(fx.vol), 0, "the next sync writes everything");
    TEST_ASSERT_EQ(disk_fat[1] & 0x08000000u, 0u, "the volume is not marked clean");
    TEST_ASSERT_EQ(*(uint32_t *)(fsi + 488), (uint32_t)FSINFO_UNKNOWN, "and the count lands later");
    fx_close(&fx);
}

/* A directory whose chain runs into a file's cluster (the directory met
 * first, or the file): neither chain is cut and nothing is freed, since the
 * shared cluster may hold the directory's entries or the file's data. */
static void fx_dir_tail_collision(int file_first)
{
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[512];
    uint32_t *disk_fat;
    uint32_t x, d;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    if (!file_first)
        TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "DD"), 0, "directory created");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'f', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, sizeof(blk), blk), (int)sizeof(blk), "file written");
    if (file_first)
        TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "DD"), 0, "directory created");
    x = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "F.BIN");
    d = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "DD");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[d] = x;                                  /* the directory runs on into the file */
    disk_fat[FX_FAT_SECTORS * 128u + d] = x;
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "fsck refuses the shared cluster");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "flushed");
    TEST_ASSERT_EQ(disk_fat[d], x, "the directory chain is not cut");
    TEST_ASSERT_EQ(disk_fat[x] & 0x0FFFFFFFu, 0x0FFFFFFFu, "and the file keeps its cluster");
    fx_close(&fx);
}

static void test_fat32_fsck_directory_tail_collision_refused(void)
{
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    fx_dir_tail_collision(1);
    fx_dir_tail_collision(0);
}

/* A walk that failed on an unreadable FAT sector stops: ten files whose
 * first clusters share that sector read it a couple of times, not ten. */
static void test_fat32_fsck_failed_walk_stops(void)
{
    TEST_KLOG_EXPECT("fsck", "FAT entry for cluster 300 unreadable");
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    uint32_t *disk_fat;
    uint32_t lba, i;
    char name[12];

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.vol->bpb.num_fats = 1u;
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    for (i = 0; i < 10u; i++) {
        memcpy(name, "FILE0   BIN", 12);
        name[4] = (char)('0' + i);
        disk_fat[300u + i] = 0x0FFFFFFFu;
        fx_plant_entry(&fx, FX_ROOT_CLUSTER, name, 300u + i, 0x20u);
    }
    scache_invalidate(fx.vol);
    lba = FX_RESERVED + 300u / 128u;
    fx.fail_read_lba = lba;
    fx.watch_lo = lba;
    fx.watch_hi = lba + 1u;
    fx.watch_sectors = 0;
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "the unreadable sector fails the repair");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT(fx.watch_sectors <= 2u, "after one or two reads of it, not one per file");
    fx_close(&fx);
}

static void fx_fsinfo_sector(struct fx_volume *fx, uint32_t count)
{
    uint8_t *fsi = fx->disk + 512u;

    fx->vol->bpb.fs_info_sector = 1u;
    *(uint32_t *)(fsi + 0) = FSINFO_LEAD_SIG;
    *(uint32_t *)(fsi + 484) = FSINFO_STRUCT_SIG;
    *(uint32_t *)(fsi + 488) = count;
    *(uint32_t *)(fsi + 492) = 3u;
    *(uint32_t *)(fsi + 508) = FSINFO_TRAIL_SIG;
}

/* A long name goes live before its short entry, whichever bytes of a sector a power
 * cut lets land: an empty file has one of the two names it was given at every cut. */
static void test_fat32_rename_tail_torn_publication(void)
{
    uint32_t keep;

    for (keep = 32u; keep < 512u; keep += 32u) {
        uint32_t cut, total = 0;

        for (cut = 0; cut <= total; cut++) {        /* the first pass counts the writes */
            struct fx_volume fx;

            TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
            if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
            fx_two_empty_files(&fx, 0, 0u);
            fx.writes = 0;
            if (cut != 0) {
                fx.crash_after = cut - 1u;
                fx.crash_tear = keep;
                fx.crash_tail = 1;
            }
            (void)fat32_rename_vol(fx.vol, FX_ROOT_CLUSTER, "draft.txt", "final.txt", 0u);
            if (cut == 0)
                total = fx.writes;
            fx_check_empty_names(&fx, cut == 0 ? 1 : 0);
            fx_close(&fx);
        }
    }
}

/* A free count goes to the one FSInfo sector the boot sector names. The sector six after
 * it, where a usual format keeps the backup, may be anything: it is never written. */
static void test_fat32_fsinfo_writes_one_sector(void)
{
    struct fx_volume fx;
    uint8_t *other;
    uint32_t i, kept = 0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_fsinfo_sector(&fx, 100u);
    other = fx.disk + 7u * 512u;
    memset(other, 0xA5, 512u);
    *(uint32_t *)other = FSINFO_LEAD_SIG;
    scache_invalidate(fx.vol);
    fat32_load_fsinfo(fx.vol, 1, FSINFO_UNKNOWN);
    fat32_free_count_lost(fx.vol);
    TEST_ASSERT_EQ(fat32_flush_disk(fx.vol), 0, "the flush succeeds");
    TEST_ASSERT_EQ(*(uint32_t *)(fx.disk + 512u + 488u), (uint32_t)FSINFO_UNKNOWN, "the count is written");
    for (i = 4; i < 512u; i++)
        kept += other[i] == 0xA5;
    TEST_ASSERT_EQ(kept, 508u, "and no other sector");
    fx_close(&fx);
}

/* A boot sector that points FSInfo at the backup boot sector gets no FSInfo, so
 * nothing this driver writes there can replace the backup, readable or not. */
static void test_fat32_fsinfo_spares_backup_boot_sector(void)
{
    struct fx_volume fx;
    struct fat32_volume *mounted;
    const uint32_t backup = FX_RESERVED - 1u;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_two_empty_files(&fx, 0, 0u);
    fx_write_boot_sector(&fx);
    *(uint16_t *)(fx.disk + 48) = (uint16_t)backup;
    *(uint16_t *)(fx.disk + 50) = (uint16_t)backup;
    memcpy(fx.disk + backup * 512u, fx.disk, 512u);
    fx_cold(&fx);
    fx.fail_read_lba = backup;
    mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted != NULL, "the volume mounts");
    if (mounted) {
        TEST_ASSERT_EQ(fat32_rename_vol(mounted, FX_ROOT_CLUSTER, "draft.txt", "final.txt", 0u), 0, "renames");
        TEST_ASSERT_EQ(fat32_flush_disk(mounted), 0, "and flushes");
        fat32_dir_index_release(mounted);
        pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    }
    TEST_ASSERT(memcmp(fx.disk + backup * 512u, fx.disk, 512u) == 0, "the backup is as it was");
    fx_close(&fx);
}

/* One passing read error at a clean mount loses neither hint and writes nothing. */
static void test_fat32_fsinfo_mount_reads_twice(void)
{
    struct fx_volume fx;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_fsinfo_sector(&fx, 100u);
    scache_invalidate(fx.vol);
    fx.fail_read_lba = 1u;
    fx.fail_read_once = 1;
    fat32_load_fsinfo(fx.vol, 1, FSINFO_UNKNOWN);
    TEST_ASSERT_EQ(fx.vol->fsinfo_free_count, 100u, "the free count");
    TEST_ASSERT_EQ(fx.vol->fsinfo_next_free, 3u, "and the search hint are kept");
    TEST_ASSERT_EQ(fx.vol->fsinfo_dirty || fx.vol->fsinfo_unread, 0, "with no write owed");
    fx_close(&fx);
}

/* An FSInfo sector the mount could not read is written at the first flush
 * that can read it; until then the volume is not marked clean. */
static void test_fat32_unread_fsinfo_withholds_clean_marker(void)
{
    struct fx_volume fx;
    uint32_t *disk_fat;
    uint8_t *fsi;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_fsinfo_sector(&fx, 100u);
    fsi = fx.disk + 512u;
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[1] &= ~0x08000000u;
    disk_fat[FX_FAT_SECTORS * 128u + 1u] &= ~0x08000000u;
    scache_invalidate(fx.vol);
    fx.fail_read_lba = 1u;
    fat32_load_fsinfo(fx.vol, 1, FSINFO_UNKNOWN);
    TEST_ASSERT_EQ(fx.vol->fsinfo_valid, 0, "the mount could not read FSInfo");
    fat32_mark_clean(fx.vol);
    (void)scache_flush(fx.vol);
    TEST_ASSERT_EQ(disk_fat[1] & 0x08000000u, 0u, "no clean marker while it stays unreadable");
    fx.fail_read_lba = FX_NO_FAULT;
    fat32_mark_clean(fx.vol);
    (void)scache_flush(fx.vol);                      /* the marker itself, as vfs_flush does */
    TEST_ASSERT_EQ(*(uint32_t *)(fsi + 488), (uint32_t)FSINFO_UNKNOWN, "the old count is overwritten");
    TEST_ASSERT(disk_fat[1] & 0x08000000u, "then the volume is marked clean");
    fx_close(&fx);
}

/* fat32_flush_disk reports an FSInfo sector it could not write, and the
 * count stays dirty for the next flush. */
static void test_fat32_flush_reports_fsinfo_failure(void)
{
    struct fx_volume fx;
    uint8_t *fsi;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_fsinfo_sector(&fx, 100u);
    fsi = fx.disk + 512u;
    scache_invalidate(fx.vol);
    fat32_load_fsinfo(fx.vol, 1, FSINFO_UNKNOWN);
    fat32_free_count_lost(fx.vol);
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "nothing else pending");
    scache_invalidate(fx.vol);
    fx.fail_read_lba = 1u;
    TEST_ASSERT(fat32_flush_disk(fx.vol) != 0, "the flush reports the FSInfo failure");
    TEST_ASSERT_EQ(fx.vol->fsinfo_dirty, 1, "and keeps the count dirty");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_flush_disk(fx.vol), 0, "the next flush writes it");
    TEST_ASSERT_EQ(*(uint32_t *)(fsi + 488), (uint32_t)FSINFO_UNKNOWN, "on disk");
    fx_close(&fx);
}

/* A directory loop whose cut cannot be written stops the walk: a scan
 * following the loop could meet its own entries again and take a live name
 * for a second one. The directory is not read at all. */
static void test_fat32_fsck_failed_loop_cut_stops(void)
{
    TEST_KLOG_EXPECT("fsck", "truncate FAT write failed");
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    uint32_t *disk_fat;
    uint32_t d, e, lba;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "D1"), 0, "D1 created");
    d = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "D1");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    e = 900u;                                        /* a free cluster */
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[d] = e;                                 /* D1 -> e -> e */
    disk_fat[e] = e;
    disk_fat[FX_FAT_SECTORS * 128u + d] = e;
    disk_fat[FX_FAT_SECTORS * 128u + e] = e;
    lba = cluster_to_sector(fx.vol, d);
    fx.watch_lo = lba;
    fx.watch_hi = lba + 1u;
    fx.watch_sectors = 0;
    fx.vol->read_only = 1;                           /* the cut cannot be written */
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "the uncut loop fails the repair");
    fx.vol->read_only = 0;
    TEST_ASSERT_EQ(fx.watch_sectors, 0u, "and the looping directory is never scanned");
    fx_close(&fx);
}

/* A cluster a live file reaches whose FAT entry reads free is given back to
 * the file (end of chain), never left for the allocator. */
static void test_fat32_fsck_ends_chain_on_free_entry(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[512];
    uint32_t *disk_fat;
    uint32_t x;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'f', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, sizeof(blk), blk), (int)sizeof(blk), "file written");
    x = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "F.BIN");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[x] = 0u;                                /* the live cluster reads free */
    disk_fat[FX_FAT_SECTORS * 128u + x] = 0u;
    TEST_ASSERT(fat32_fsck(fx.vol, 0) != 0, "a read-only pass reports it");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "a repair fixes it");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "flushed");
    TEST_ASSERT_EQ(disk_fat[x] & 0x0FFFFFFFu, 0x0FFFFFFFu, "the cluster ends the file's chain");
    TEST_ASSERT_EQ(disk_fat[FX_FAT_SECTORS * 128u + x] & 0x0FFFFFFFu, 0x0FFFFFFFu, "in both FATs");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "and the volume checks clean");
    fx_close(&fx);
}

/* A walk failing on the last entry of a directory cluster stops there: the
 * directory's next cluster is not read. */
static void test_fat32_fsck_last_slot_failure_stops(void)
{
    TEST_KLOG_EXPECT("fsck", "FAT entry for cluster 300 unreadable");
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    struct fat32_dir_entry *de;
    uint32_t *disk_fat;
    uint32_t next, lba;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_pad_short(&fx, FX_ROOT_CLUSTER, FX_DIR_ENTRIES + 1u);
    next = fat32_get_fat_entry(fx.vol, FX_ROOT_CLUSTER);
    TEST_ASSERT(next >= 2u && next < FAT32_EOC, "the root spans two clusters");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    fx.vol->bpb.num_fats = 1u;
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[300] = 0x0FFFFFFFu;
    de = (struct fat32_dir_entry *)(fx.disk + cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u);
    de[FX_DIR_ENTRIES - 1u].first_cluster_hi = 0;
    de[FX_DIR_ENTRIES - 1u].first_cluster_lo = 300u;   /* the last slot's chain is unreadable */
    fx.fail_read_lba = FX_RESERVED + 300u / 128u;
    lba = cluster_to_sector(fx.vol, next);
    fx.watch_lo = lba;
    fx.watch_hi = lba + 1u;
    fx.watch_sectors = 0;
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "the unreadable chain fails the repair");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx.watch_sectors, 0u, "the root's next cluster is never read");
    fx_close(&fx);
}

/* A two-cluster file whose first link reads free: the end marker would cut
 * off its second cluster, which the size says is live, so nothing is
 * repaired or freed and the repair fails. */
static void test_fat32_fsck_short_chain_refused(void)
{
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[1024];
    uint32_t *disk_fat;
    uint32_t x, y;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'f', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, sizeof(blk), blk), (int)sizeof(blk), "file written");
    x = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "F.BIN");
    y = fat32_get_fat_entry(fx.vol, x);
    TEST_ASSERT(y >= 2u && y < FAT32_EOC, "two clusters");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[x] = 0u;                                /* the link to the second cluster is gone */
    disk_fat[FX_FAT_SECTORS * 128u + x] = 0u;
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "the repair fails");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "flushed");
    TEST_ASSERT_EQ(disk_fat[x], 0u, "no end marker cuts the file short");
    TEST_ASSERT_EQ(disk_fat[y] & 0x0FFFFFFFu, 0x0FFFFFFFu, "and its second cluster is not freed");
    fx_close(&fx);
}

/* A file whose link is a bad or reserved marker: repair refuses it, and a
 * write does not take the marker for a cluster. */
static void test_fat32_bad_link_refused(void)
{
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[1024];
    uint32_t *disk_fat;
    uint32_t x, out;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'f', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 512u, blk), 512, "one cluster written");
    x = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "F.BIN");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[x] = FAT32_BAD;
    disk_fat[FX_FAT_SECTORS * 128u + x] = FAT32_BAD;
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "repair refuses the bad link");
    TEST_ASSERT(fat32_next_cluster_checked(fx.vol, x, &out) != 0, "a bad marker is no successor");
    disk_fat[x] = 0x0FFFFFF0u;
    scache_invalidate(fx.vol);
    TEST_ASSERT(fat32_next_cluster_checked(fx.vol, x, &out) != 0, "nor is a reserved value");
    disk_fat[x] = 0x0FFFFFFFu;
    scache_invalidate(fx.vol);
    TEST_ASSERT_EQ(fat32_next_cluster_checked(fx.vol, x, &out), 0, "an end marker reads");
    TEST_ASSERT_EQ(out, 0x0FFFFFFFu, "as the end");
    disk_fat[x] = FAT32_BAD;
    scache_invalidate(fx.vol);
    TEST_ASSERT(fat32_file_ops.write(&f.node, 512u, 512u, blk) != 512, "an append stops at the bad link");
    fx_close(&fx);
}

/* A drop that cannot be written stops the repair: the directory after it is
 * not read. */
static void test_fat32_fsck_failed_drop_stops(void)
{
    TEST_KLOG_EXPECT("fsck", "could not drop the second name");
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    struct fat32_dirent_loc first, alias;
    uint32_t d1, d2, lba;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "D1"), 0, "D1 created");
    d1 = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "D1");
    fx_plant_dir_entry(&fx, FX_ROOT_CLUSTER, "ALIAS      ", d1);
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "D1", &first), 1, "found");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "ALIAS", &alias), 1, "found too");
    fx_same_file(&alias, &first);
    TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx.vol, &alias), 0, "one directory under two names");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "D2"), 0, "D2 created");
    d2 = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "D2");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    lba = cluster_to_sector(fx.vol, d2);
    fx.watch_lo = lba;
    fx.watch_hi = lba + 1u;
    fx.watch_sectors = 0;
    fx.vol->read_only = 1;                           /* the drop cannot be written */
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "the repair fails");
    fx.vol->read_only = 0;
    TEST_ASSERT_EQ(fx.watch_sectors, 0u, "and stops before the next directory");
    fx_close(&fx);
}

/* A two-cluster file whose first cluster links to itself: cutting the loop
 * would leave one cluster of the two its size needs, and free the second. */
static void test_fat32_fsck_short_loop_cut_refused(void)
{
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[1024];
    uint32_t *disk_fat;
    uint32_t x, y;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'f', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, sizeof(blk), blk), (int)sizeof(blk), "file written");
    x = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "F.BIN");
    y = fat32_get_fat_entry(fx.vol, x);
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[x] = x;
    disk_fat[FX_FAT_SECTORS * 128u + x] = x;
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "the repair fails");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "flushed");
    TEST_ASSERT_EQ(disk_fat[x], x, "the loop is not cut short of the size");
    TEST_ASSERT_EQ(disk_fat[y] & 0x0FFFFFFFu, 0x0FFFFFFFu, "and the second cluster is kept");
    fx_close(&fx);
}

/* Two names of one first cluster with different sizes, the first link read
 * free: neither order may drop the longer name or free its second cluster. */
static void fx_two_sizes_case(int shorter_first, int broken)
{
    struct fx_volume fx;
    struct fat32_file f;
    struct fat32_dirent_loc a, b;
    static uint8_t blk[1024];
    uint32_t *disk_fat;
    uint32_t x, y;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "A.BIN"), 0, "A created");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "B.BIN"), 0, "B created");
    fx_file_from_entry(&fx, "A.BIN", &f);
    memset(blk, 'a', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, sizeof(blk), blk), (int)sizeof(blk), "A written");
    x = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "A.BIN");
    y = fat32_get_fat_entry(fx.vol, x);
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "A.BIN", &a), 1, "A found");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "B.BIN", &b), 1, "B found");
    fat32_free_chain(fx.vol, fx_first_cluster(&b));
    a.de.file_size = shorter_first ? 512u : 1024u;
    b.de.file_size = shorter_first ? 1024u : 512u;
    b.de.first_cluster_hi = a.de.first_cluster_hi;
    b.de.first_cluster_lo = a.de.first_cluster_lo;
    TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx.vol, &a), 0, "A resized");
    TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx.vol, &b), 0, "B shares A's chain");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    if (broken) {
        disk_fat[x] = 0u;
        disk_fat[FX_FAT_SECTORS * 128u + x] = 0u;
    }
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "the repair fails");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "flushed");
    TEST_ASSERT_EQ(disk_fat[y] & 0x0FFFFFFFu, 0x0FFFFFFFu, "the second cluster is not freed");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "A.BIN", &a), 1, "A keeps its name");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "B.BIN", &b), 1, "B keeps its name");
    fx_close(&fx);
}

static void test_fat32_fsck_duplicate_shorter_first(void)
{
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    fx_two_sizes_case(1, 1);
}

static void test_fat32_fsck_duplicate_longer_first(void)
{
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    fx_two_sizes_case(0, 1);
}

/* The same two names over an intact chain: the sizes disagree, so which
 * length is the file's cannot be told, and neither name is dropped. */
static void test_fat32_fsck_duplicate_intact_shorter_first(void)
{
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    fx_two_sizes_case(1, 0);
}

static void test_fat32_fsck_duplicate_intact_longer_first(void)
{
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    fx_two_sizes_case(0, 0);
}

/* A file with bytes whose entry lost its first cluster: its chain is still
 * allocated and must not be freed as lost. */
static void test_fat32_fsck_data_without_first_cluster_refused(void)
{
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    struct fat32_file f;
    struct fat32_dirent_loc loc;
    static uint8_t blk[1024];
    uint32_t *disk_fat;
    uint32_t x, y;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'f', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, sizeof(blk), blk), (int)sizeof(blk), "file written");
    x = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "F.BIN");
    y = fat32_get_fat_entry(fx.vol, x);
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "F.BIN", &loc), 1, "found");
    loc.de.first_cluster_hi = 0;
    loc.de.first_cluster_lo = 0;
    TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx.vol, &loc), 0, "the entry lost its cluster");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "the repair fails");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "flushed");
    TEST_ASSERT_EQ(disk_fat[x], y, "the chain is not freed");
    TEST_ASSERT_EQ(disk_fat[y] & 0x0FFFFFFFu, 0x0FFFFFFFu, "to its end");
    fx_close(&fx);
}

/* fsck refuses a mirror it could not repair: the walk and the lost pass do
 * not run on it. */
static void test_fat32_fsck_failed_mirror_write_stops(void)
{
    TEST_KLOG_EXPECT("fsck", "FAT mirror unreadable or unrepairable; refusing to walk or repair");
    struct fx_volume fx;
    uint32_t *disk_fat;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[FX_FAT_SECTORS * 128u + 120u] = 0x0FFFFFFFu;    /* FAT2 sector 0 differs */
    disk_fat[700u] = 0x0FFFFFFFu;                            /* a lost cluster */
    disk_fat[FX_FAT_SECTORS * 128u + 700u] = 0x0FFFFFFFu;
    fx.fail_write_lba = FX_RESERVED + FX_FAT_SECTORS;
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "fsck refuses");
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "flushed");
    TEST_ASSERT_EQ(disk_fat[700u], 0x0FFFFFFFu, "nothing is freed");
    fx_close(&fx);
}

/* A one-cluster file of 'a' whose FAT entry is `link`: an append past it must
 * fail and leave the data, the FAT entry and the size as they were. */
static void fx_append_over_link(int self_link)
{
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[512], back[512];
    uint32_t c, link;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'a', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 512u, blk), 512, "one cluster written");
    c = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "F.BIN");
    link = self_link ? c : 0u;
    TEST_ASSERT_EQ(fat32_set_fat_entry(fx.vol, c, link), 0, "the link is corrupted");
    memset(blk, 'b', sizeof(blk));
    TEST_ASSERT(fat32_file_ops.write(&f.node, 512u, 512u, blk) != 512, "the append is refused");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, c), link, "the FAT entry is unchanged");
    TEST_ASSERT_EQ(f.file_size, 512u, "and so is the size");
    TEST_ASSERT_EQ(fat32_file_ops.read(&f.node, 0, 512u, back), 512, "the data reads");
    TEST_ASSERT_EQ(back[0], (uint8_t)'a', "unchanged at its start");
    TEST_ASSERT_EQ(back[511], (uint8_t)'a', "and its end");
    fx_close(&fx);
}

static void test_fat32_append_over_free_link_refused(void)
{
    fx_append_over_link(0);
}

static void test_fat32_append_over_self_link_refused(void)
{
    fx_append_over_link(1);
}

/* A 513-byte file whose first cluster links to itself: an append at 513 would
 * land on byte 1 of the first cluster, inside the recorded size. */
static void test_fat32_append_inside_self_loop_refused(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[513], back[4];
    uint32_t c;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'a', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 513u, blk), 513, "513 bytes written");
    c = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "F.BIN");
    fat32_free_chain(fx.vol, fat32_get_fat_entry(fx.vol, c));
    TEST_ASSERT_EQ(fat32_set_fat_entry(fx.vol, c, c), 0, "the first cluster links to itself");
    TEST_ASSERT(fat32_file_ops.write(&f.node, 513u, 1u, (const uint8_t *)"b") != 1, "the append is refused");
    TEST_ASSERT_EQ(f.file_size, 513u, "the size is unchanged");
    TEST_ASSERT_EQ(fat32_file_ops.read(&f.node, 0, 4u, back), 4, "the start reads");
    TEST_ASSERT_EQ(back[1], (uint8_t)'a', "byte 1 is unchanged");
    fx_close(&fx);
}

/* A three-cluster file whose second cluster links back to the first, after a
 * write proved the chain: an overwrite at its third cluster (inside the size)
 * would land on the first. */
static void test_fat32_overwrite_inside_cycle_refused(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[1536], back[512];
    uint32_t x, y;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'a', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 1536u, blk), 1536, "three clusters written");
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 1100u, 1u, (const uint8_t *)"a"), 1, "a write proves the chain");
    x = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "F.BIN");
    y = fat32_get_fat_entry(fx.vol, x);
    fat32_free_chain(fx.vol, fat32_get_fat_entry(fx.vol, y));
    TEST_ASSERT_EQ(fat32_set_fat_entry(fx.vol, y, x), 0, "the second cluster links back to the first");
    memset(blk, 'b', 512u);
    TEST_ASSERT(fat32_file_ops.write(&f.node, 1024u, 512u, blk) != 512, "the overwrite is refused");
    TEST_ASSERT_EQ(fat32_file_ops.read(&f.node, 0, 512u, back), 512, "the first cluster reads");
    TEST_ASSERT_EQ(back[0], (uint8_t)'a', "unchanged");
    fx_close(&fx);
}

/* A one-cluster file grown to two: the link reaches the disk before the size.
 * With the link's FAT sector failing to write, the growth fails and the entry
 * keeps its size; a retry once the device recovers succeeds and reads zeros. */
static void test_fat32_grow_link_before_size(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    struct fat32_dirent_loc loc;
    static uint8_t blk[512], back[1000];
    uint32_t c, k, bad = 0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'x', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 512u, blk), 512, "one cluster written");
    c = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "F.BIN");
    TEST_ASSERT(c < 128u, "its FAT entry is in the first FAT sector");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    fx.vol->fsinfo_next_free = 300u;                 /* the new cluster's entry is in another sector */
    fx.fail_write_lba = fx.vol->bpb.first_fat_sector + (c * 4u) / 512u;
    TEST_ASSERT(fat32_file_ops.truncate(&f.node, 1000u) != 0, "the growth fails with its link");
    TEST_ASSERT(fat32_file_ops.truncate(&f.node, 1000u) != 0, "and so does a retry while the sector fails");
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "F.BIN", &loc), 1, "the entry is found");
    TEST_ASSERT_EQ(loc.de.file_size, 512u, "and keeps its size");
    TEST_ASSERT_EQ(fat32_file_ops.truncate(&f.node, 1000u), 0, "the retry succeeds");
    TEST_ASSERT_EQ(fat32_file_ops.read(&f.node, 0, 1000u, back), 1000, "every byte reads");
    for (k = 512u; k < 1000u; k++)
        bad += back[k] != 0;
    TEST_ASSERT_EQ(bad, 0u, "the grown bytes are zeros");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "fsck finds the chain whole");
    fx_close(&fx);
}

/* A growth whose size update failed leaves a longer chain under the old size;
 * the same growth again reuses it. */
static void test_fat32_grow_retry_after_failed_size(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[512], back[1000];
    uint32_t k, bad = 0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'x', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 512u, blk), 512, "one cluster written");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    fx.fail_write_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);   /* the entry's sector */
    TEST_ASSERT(fat32_file_ops.truncate(&f.node, 1000u) != 0, "the size update fails");
    fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(f.file_size, 512u, "the size is unchanged");
    TEST_ASSERT_EQ(fat32_file_ops.truncate(&f.node, 1000u), 0, "the same growth succeeds");
    TEST_ASSERT_EQ(fat32_file_ops.read(&f.node, 0, 1000u, back), 1000, "every byte reads");
    for (k = 512u; k < 1000u; k++)
        bad += back[k] != 0;
    TEST_ASSERT_EQ(bad, 0u, "the grown bytes are zeros");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "fsck finds the chain whole");
    fx_close(&fx);
}

/* Growing a one-byte file to two bytes on an eight-sector cluster reads and
 * writes one sector, not the rest of the cluster. */
static void test_fat32_small_grow_writes_one_sector(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    uint8_t back[2];
    uint32_t c;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.vol->bpb.sectors_per_cluster = 8u;
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 1u, (const uint8_t *)"x"), 1, "one byte written");
    c = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "F.BIN");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    fx.watch_lo = cluster_to_sector(fx.vol, c);
    fx.watch_hi = fx.watch_lo + 8u;
    fx.watch_sectors = 0;
    fx.watch_writes = 0;
    TEST_ASSERT_EQ(fat32_file_ops.truncate(&f.node, 2u), 0, "grown by one byte");
    TEST_ASSERT_EQ(fx.watch_writes, 1u, "writing one data sector");
    TEST_ASSERT_EQ(fx.watch_sectors, 1u, "after reading it");
    TEST_ASSERT_EQ(fat32_file_ops.read(&f.node, 0, 2u, back), 2, "both bytes read");
    TEST_ASSERT(back[0] == 'x' && back[1] == 0, "the old byte and a zero");
    fx_close(&fx);
}

/* An append after a long write starts where that write ended: with the cache
 * cold, it reads the FAT sector of the chain's end, not every sector the chain
 * crosses from its start. */
static void test_fat32_append_starts_at_cursor(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[300u * 512u];

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'a', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, sizeof(blk), blk), (int)sizeof(blk),
                   "300 clusters written (three FAT sectors of links)");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    fx.watch_lo = fx.vol->bpb.first_fat_sector;
    fx.watch_hi = fx.watch_lo + FX_FAT_SECTORS;
    fx.watch_sectors = 0;
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, sizeof(blk), 1u, (const uint8_t *)"b"), 1, "a byte appended");
    TEST_ASSERT(fx.watch_sectors <= 2u, "reading the FAT near the end only");
    fx_close(&fx);
}

/* Growing a long file whose chain a write proved reads the FAT at its end
 * only, not every sector the chain crosses. */
static void test_fat32_grow_reads_fat_at_end(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[300u * 512u];

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'a', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, sizeof(blk), blk), (int)sizeof(blk),
                   "300 clusters written (three FAT sectors of links)");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    fx.watch_lo = fx.vol->bpb.first_fat_sector;
    fx.watch_hi = fx.watch_lo + FX_FAT_SECTORS;
    fx.watch_sectors = 0;
    TEST_ASSERT_EQ(fat32_file_ops.truncate(&f.node, sizeof(blk) + 512u), 0, "grown by a cluster");
    TEST_ASSERT(fx.watch_sectors <= 2u, "reading the FAT near the end only");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "fsck finds the chain whole");
    fx_close(&fx);
}

/* Appends beside another file's create, write and delete stay correct: the
 * delete makes the appender prove its chain again. */
static void test_fat32_append_beside_delete(void)
{
    struct fx_volume fx;
    struct fat32_file f, g;
    static uint8_t blk[512], back[512];
    uint32_t k, bad = 0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    for (k = 0; k < 4u; k++) {
        memset(blk, 'a' + (int)k, sizeof(blk));
        TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, k * 512u, 512u, blk), 512, "a cluster appended");
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "G.BIN"), 0, "another file");
        fx_file_from_entry(&fx, "G.BIN", &g);
        TEST_ASSERT_EQ(fat32_file_ops.write(&g.node, 0, 512u, blk), 512, "written");
        TEST_ASSERT_EQ(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "G.BIN"), 0, "and deleted");
    }
    for (k = 0; k < 4u; k++) {
        TEST_ASSERT_EQ(fat32_file_ops.read(&f.node, k * 512u, 512u, back), 512, "a cluster reads");
        bad += back[0] != (uint8_t)('a' + (int)k) || back[511] != (uint8_t)('a' + (int)k);
    }
    TEST_ASSERT_EQ(bad, 0u, "every cluster holds its own bytes");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "fsck finds the volume clean");
    fx_close(&fx);
}

/* A two-cluster file whose second cluster links back to the first: an append
 * would write onto the first cluster's bytes. */
static void test_fat32_append_over_cycle_refused(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[1024], back[1024];
    uint32_t x, y;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'a', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 1024u, blk), 1024, "two clusters written");
    x = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "F.BIN");
    y = fat32_get_fat_entry(fx.vol, x);
    TEST_ASSERT_EQ(fat32_set_fat_entry(fx.vol, y, x), 0, "the chain loops");
    memset(blk, 'b', sizeof(blk));
    TEST_ASSERT(fat32_file_ops.write(&f.node, 1024u, 512u, blk) != 512, "the append is refused");
    TEST_ASSERT_EQ(f.file_size, 1024u, "the size is unchanged");
    TEST_ASSERT_EQ(fat32_file_ops.read(&f.node, 0, 512u, back), 512, "the first cluster reads");
    TEST_ASSERT_EQ(back[0], (uint8_t)'a', "unchanged");
    fx_close(&fx);
}

/* Growing a file by its size gives it the clusters and the zeros: the bytes
 * past the old size read 0 (not what the cluster held), and fsck finds the
 * chain whole. */
static void test_fat32_grow_allocates_zeros(void)
{
    struct fx_volume fx;
    struct fat32_file f;
    static uint8_t blk[512], back[1500];
    uint32_t k, bad = 0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    fx_file_from_entry(&fx, "F.BIN", &f);
    memset(blk, 'x', sizeof(blk));
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, 512u, blk), 512, "a cluster of x");
    TEST_ASSERT_EQ(fat32_file_ops.truncate(&f.node, 100u), 0, "cut to 100 bytes");
    TEST_ASSERT_EQ(fat32_file_ops.truncate(&f.node, 1500u), 0, "grown to 1500 bytes");
    TEST_ASSERT_EQ(fat32_file_ops.read(&f.node, 0, 1500u, back), 1500, "every byte reads");
    for (k = 100u; k < 1500u; k++)
        bad += back[k] != 0;
    TEST_ASSERT_EQ(bad, 0u, "the grown bytes are zeros");
    TEST_ASSERT_EQ(back[99], (uint8_t)'x', "the kept bytes are not");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "fsck finds the chain whole");

    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "E.BIN"), 0, "an empty file");
    fx_file_from_entry(&fx, "E.BIN", &f);
    TEST_ASSERT_EQ(fat32_file_ops.truncate(&f.node, 1100u), 0, "grown from empty");
    TEST_ASSERT_EQ(fat32_file_ops.read(&f.node, 0, 1100u, back), 1100, "every byte reads");
    bad = 0;
    for (k = 0; k < 1100u; k++)
        bad += back[k] != 0;
    TEST_ASSERT_EQ(bad, 0u, "all zeros");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "fsck finds both chains whole");
    fx_close(&fx);
}

/* A directory with more names than the name table starts with: the table grows and still
 * finds an interrupted rename's second name at the end, and the first one's place when the
 * second cannot go. A first name that cannot be read again is not judged: both stay. */
static void test_fat32_fsck_names_table_grows(void)
{
    enum { SECOND_GOES, SECOND_STUCK, FIRST_UNREAD, SHAPES };
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    struct fat32_dirent_loc first, last;
    char name[13];
    uint32_t k, c;

    for (c = SECOND_GOES; c < SHAPES; c++) {
        uint32_t d;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "D"), 0, "D created");
        d = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "D");
        for (k = 0; k < 300u; k++) {
            name[0] = 'F';
            name[1] = (char)('0' + k / 100u);
            name[2] = (char)('0' + (k / 10u) % 10u);
            name[3] = (char)('0' + k % 10u);
            memcpy(name + 4, ".BIN", 5);
            if (fat32_create_file_vol(fx.vol, d, name) != 0)
                break;
        }
        TEST_ASSERT_EQ(k, 300u, "300 names created");
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, d, "F000.BIN", &first), 1, "the first found");
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, d, "F299.BIN", &last), 1, "the last found");
        fat32_free_chain(fx.vol, fx_first_cluster(&last));
        fx_same_file(&last, &first);
        TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx.vol, &last), 0, "the last names the first's chain");
        TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
        scache_invalidate(fx.vol);
        if (c == SECOND_STUCK) {
            fx.fault_lba = cluster_to_sector(fx.vol, last.cluster) + last.byte_offset / 512u;
            fx.fault_from = 0u;
            fx.fault_to = ~0u;
        }
        if (c == FIRST_UNREAD) {        /* after the walk has passed it */
            fx.fail_read_lba = cluster_to_sector(fx.vol, first.cluster) + first.byte_offset / 512u;
            fx.fail_read_skip = 1u;
        }
        TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1) != 0, c == FIRST_UNREAD, "the repair judges what it can read");
        fx.fail_read_lba = FX_NO_FAULT;
        fx.fail_read_skip = 0u;
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, d, "F299.BIN", &last), c != SECOND_GOES,
                       "the second name is dropped where it can be");
        TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, d, "F000.BIN", &first), c != SECOND_STUCK,
                       "the first is kept unless it goes instead");
        fx_close(&fx);
    }
}

/* The largest clusters hold 2048 entries: the place of a first name near the end of one is
 * kept whole, so its size is compared and, when the second name cannot go, it goes itself. */
static void test_fat32_fsck_place_in_the_largest_cluster(void)
{
    enum { FILE_CLUSTER = FX_ROOT_CLUSTER + 2u, FIRST_INDEX = 2045u, SPC = 128u };
    struct fx_volume fx;
    uint32_t stuck;

    for (stuck = 0; stuck < 2u; stuck++) {
        struct fat32_dir_entry *first, *second;
        uint32_t copy, k;

        TEST_ASSERT_EQ(fx_open_sized(&fx, FX_SECTORS, SPC), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        for (copy = 0; copy < 2u; copy++) {
            uint32_t *fat = (uint32_t *)(fx.disk + (FX_RESERVED + copy * FX_FAT_SECTORS) * 512u);

            fat[FX_ROOT_CLUSTER] = FX_ROOT_CLUSTER + 1u;
            fat[FX_ROOT_CLUSTER + 1u] = 0x0FFFFFFFu;
            fat[FILE_CLUSTER] = 0x0FFFFFFFu;
        }
        first = (struct fat32_dir_entry *)(fx.disk + cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u);
        for (k = 0; k < SPC * FX_DIR_ENTRIES; k++)
            first[k].name[0] = 0xE5;
        first += FIRST_INDEX;
        memcpy(first->name, "FIRST      ", 11);
        first->attr = 0x20;
        first->first_cluster_lo = (uint16_t)FILE_CLUSTER;
        first->file_size = 1000u;
        second = (struct fat32_dir_entry *)(fx.disk + cluster_to_sector(fx.vol, FX_ROOT_CLUSTER + 1u) * 512u);
        *second = *first;
        memcpy(second->name, "SECOND     ", 11);
        if (stuck) {
            fx.fault_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER + 1u);
            fx.fault_from = 0u;
            fx.fault_to = ~0u;
        }
        TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "the repair finds the first name's entry");
        TEST_ASSERT_EQ(first->name[0] == 0xE5, stuck, "the first goes only when the second cannot");
        TEST_ASSERT_EQ(second->name[0] == 0xE5, !stuck, "the second goes when it can");
        TEST_ASSERT_EQ((stuck ? second : first)->file_size, 1000u, "the name left has the file's size");
        fx_close(&fx);
    }
}

/* A walk that has failed already reads no rename record: a failing device is asked no more. */
static void test_fat32_fsck_failed_walk_reads_no_record(void)
{
    TEST_KLOG_EXPECT("fsck", "FAT entry for cluster");
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.watch_lo = fx.vol->bpb.fs_info_sector;
    fx.watch_hi = fx.watch_lo + 1u;
    fx.fail_read_lba = FX_RESERVED;             /* the root's own chain, */
    fx.fail_read_skip = 1u;                     /* once the copies were compared */
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "the repair fails");
    TEST_ASSERT_EQ(fx.watch_calls, 0u, "and never asked for the FSInfo sector");
    fx.fail_read_lba = FX_NO_FAULT;
    fx_close(&fx);
}

/* A live file's last cluster reads free: the repair marks its end. It succeeds only once
 * that is on the device, whether or not a second name of another file went meanwhile. */
static void test_fat32_fsck_repair_reaches_the_device(void)
{
    enum { FREED = FX_ROOT_CLUSTER + 1u, SHARED = FX_ROOT_CLUSTER + 2u };
    TEST_KLOG_EXPECT("fsck", "the repair did not reach the device");
    struct fx_volume fx;
    uint32_t c, k;

    for (c = 0; c < 4u; c++) {
        uint32_t names = (c & 1u) ? 3u : 2u, stuck = c >> 1;
        struct fat32_dir_entry *de;
        uint32_t *fat;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
        fat[SHARED] = 0x0FFFFFFFu;
        fat[FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR + SHARED] = 0x0FFFFFFFu;
        de = (struct fat32_dir_entry *)(fx.disk + cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u);
        for (k = 0; k < names; k++) {
            memcpy(de[k].name, "A          ", 11);
            de[k].name[0] = (uint8_t)('A' + k);
            de[k].attr = 0x20;
            de[k].first_cluster_lo = (uint16_t)(k == 0 ? FREED : SHARED);
            de[k].file_size = 100u;
        }
        if (stuck) {
            fx.fault_lba = FX_RESERVED;
            fx.fault_from = 0u;
            fx.fault_to = ~0u;
        }
        TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1) != 0, stuck, "the repair fails when the FAT takes no write");
        TEST_ASSERT_EQ(fat[FREED], stuck ? 0u : 0x0FFFFFFFu, "and has marked the end on the device when it succeeds");
        fx_close(&fx);
    }
}

/* A repair that could not clear a rename record leaves the sector marked: the first close
 * after the mount, with the repair's count owed, does not try it again. */
static void test_fat32_mount_remembers_a_failed_fsinfo_write(void)
{
    struct fx_volume fx;
    struct fat32_volume *mounted;
    struct fat32_dirent_loc a, b;
    struct fat32_rename_record rec;
    struct fat32_file root;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_write_boot_sector(&fx);
    *(uint16_t *)(fx.disk + 48) = 1u;       /* the FSInfo sector */
    fx_two_empty_files(&fx, 0, 0u);
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "draft.txt", &a), 1, "found");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "other.txt", &b), 1, "found");
    fx_fsinfo_sector(&fx, 100u);
    fat32_rename_record_write(fx.vol, &a, &b);
    TEST_ASSERT_EQ(fat32_rename_record_read(fx.vol, &rec), 1, "a rename on record");
    fx_cold(&fx);
    fx.fail_write_lba = 1u;
    mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted != NULL, "it mounts");
    if (mounted) {
        struct fat32_volume *fixture = fx.vol;
        struct vfs_node *n;

        fx.vol = mounted;
        TEST_ASSERT_EQ(mounted->fsinfo_dirty, 1, "the repair's count is owed");
        fx_root_dir(&fx, &root);
        n = fx_populated(&fx, &root, "first.txt", 0);
        TEST_ASSERT(n != NULL, "a file is made");
        fx.watch_lo = 1u;
        fx.watch_hi = 2u;
        fx.watch_sectors = fx.watch_writes = 0u;
        if (n)
            TEST_ASSERT_EQ(fat32_file_ops.close(n), 0, "and closed");
        TEST_ASSERT_EQ(fx.watch_sectors + fx.watch_writes, 0u, "without the sector known to fail");
        fx.fail_write_lba = FX_NO_FAULT;
        TEST_ASSERT_EQ(fat32_flush_disk(mounted), 0, "a flush tries it, and the count lands");
        TEST_ASSERT_EQ(mounted->fsinfo_dirty, 0, "so none is owed");
        fx.vol = fixture;
        fat32_dir_index_release(mounted);
        pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    }
    fx_close(&fx);
}

/* An entry naming cluster 1 (whose sector is the last of the FAT) or a bad
 * marker: fsck refuses it, and the file's data path does not read or write it. */
static void test_fat32_invalid_first_cluster_refused(void)
{
    TEST_KLOG_EXPECT("fsck", "directory traversal incomplete; SKIPPING lost-cluster pass");
    struct fx_volume fx;
    struct fat32_file f;
    struct fat32_dirent_loc loc;
    static uint8_t blk[512];

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "F.BIN", &loc), 1, "found");
    fat32_free_chain(fx.vol, fx_first_cluster(&loc));
    loc.de.first_cluster_hi = 0;
    loc.de.first_cluster_lo = 1;
    loc.de.file_size = 512u;
    TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx.vol, &loc), 0, "entry names cluster 1");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "fsck refuses cluster 1");
    fx_file_from_entry(&fx, "F.BIN", &f);
    TEST_ASSERT_EQ(fat32_file_ops.read(&f.node, 0, sizeof(blk), blk), -1, "a read does not read the FAT");
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, sizeof(blk), blk), -1, "nor does a write replace it");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "F.BIN", &loc), 1, "still listed");
    TEST_ASSERT_EQ(fx_first_cluster(&loc), 1u, "the entry is unchanged");
    TEST_ASSERT_EQ(loc.de.file_size, 512u, "and so is its size");
    loc.de.first_cluster_lo = 0;                     /* a size with no chain */
    TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx.vol, &loc), 0, "entry names no cluster");
    fx_file_from_entry(&fx, "F.BIN", &f);
    TEST_ASSERT_EQ(fat32_file_ops.write(&f.node, 0, sizeof(blk), blk), -1, "a write keeps the size's data");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "F.BIN", &loc), 1, "still listed");
    TEST_ASSERT_EQ(fx_first_cluster(&loc), 0u, "with no chain hung on it");
    fx_close(&fx);
}

/* A repair leaves lost chains allocated, as chkdsk without /f does: single
 * clusters, a chain and a cycle keep their FAT entries, the repair succeeds,
 * and the free count it installs does not count them as free. */
static void test_fat32_fsck_keeps_lost_chains(void)
{
    struct fx_volume fx;
    uint32_t *fat1, *fat2, c;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    fat1 = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    fat2 = fat1 + FX_FAT_SECTORS * 128u;
#define FX_LOST(c, v) do { fat1[(c)] = (v); fat2[(c)] = (v); } while (0)
    for (c = 500u; c < 506u; c++)
        FX_LOST(c, 0x0FFFFFFFu);                  /* six lost clusters */
    FX_LOST(600u, 601u); FX_LOST(601u, 602u); FX_LOST(602u, 0x0FFFFFFFu);
    FX_LOST(700u, 701u); FX_LOST(701u, 700u);     /* a cycle */
#undef FX_LOST
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "the repair succeeds");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, 501u), 0x0FFFFFFFu, "a lost cluster is not freed");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, 600u), 601u, "a lost chain keeps its links");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, 701u), 700u, "and so does a cycle");
    TEST_ASSERT_EQ(fx.vol->fsinfo_count_exact, 1, "the free count is exact");
    TEST_ASSERT_EQ(fx.vol->fsinfo_free_count, fat32_count_free_clusters(fx.vol),
                   "and does not count the lost clusters as free");
    fx_close(&fx);
}

/* A torn replacement write that leaves an entry naming a free cluster: the
 * repair gives the entry that cluster, and the file's real chain, which no
 * entry names any more, stays allocated with its data, across a remount,
 * instead of being freed for the next file. */
static void test_fat32_fsck_torn_first_cluster_keeps_data(void)
{
    struct fx_volume fx;
    struct fat32_dirent_loc loc;
    uint32_t orig, i;
    uint8_t *data;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN"), 0, "file created");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "F.BIN", &loc), 1, "listed");
    orig = fx_first_cluster(&loc);
    TEST_ASSERT(orig >= 2u && orig != 900u, "the file has its own cluster");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, 900u), 0u, "cluster 900 is free");
    loc.de.file_size = 512u;
    loc.de.first_cluster_hi = 0;
    loc.de.first_cluster_lo = 900u;               /* the torn write's first cluster */
    TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx.vol, &loc), 0, "entry torn");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    data = fx.disk + (uint64_t)cluster_to_sector(fx.vol, orig) * 512u;
    for (i = 0; i < 512u; i++)
        data[i] = (uint8_t)(i * 7u + 3u);
    fx_cold(&fx);
    TEST_ASSERT_EQ(fat32_fsck(fx.vol, 1), 0, "the repair succeeds");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    fx_cold(&fx);
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, orig) >= FAT32_EOC, "the original chain stays allocated");
    TEST_ASSERT_EQ(fat32_get_fat_entry(fx.vol, 900u) >= FAT32_EOC, 1, "the entry's cluster is its own");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "G.BIN"), 0, "a new file");
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "G.BIN", &loc), 1, "is listed");
    TEST_ASSERT(fx_first_cluster(&loc) != orig, "and is not handed the old chain");
    for (i = 0; i < 512u; i++)
        if (data[i] != (uint8_t)(i * 7u + 3u))
            break;
    TEST_ASSERT_EQ(i, 512u, "whose data is intact");
    fx_close(&fx);
}

/* fsck refuses an incomplete mirror compare, so the compare stops at the
 * first request that fails instead of trying its sectors or the rest of the FAT. */
static void test_fat32_fsck_compare_stops_on_unreadable(void)
{
    TEST_KLOG_EXPECT("fsck", "FAT mirror unreadable or unrepairable; refusing to walk or repair");
    struct fx_volume fx;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    scache_invalidate(fx.vol);
    fx.fail_read_lba = FX_RESERVED;
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + FX_FAT_SECTORS;
    fx.watch_calls = 0;
    TEST_ASSERT(fat32_fsck(fx.vol, 1) != 0, "fsck refuses");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx.watch_calls, 1u, "after the one request that failed");
    fx_close(&fx);
}

/* fat32_run_list_sort orders a list's runs by first cluster across all its
 * chunks, so a tail frees sector by sector whatever order its chain took. */
static void test_fat32_runs_sort_orders_by_cluster(void)
{
    struct fat32_run_list list = FAT32_RUN_LIST_INIT;
    const struct fat32_run_chunk *c;
    const uint32_t n = 3u * FAT32_RUN_CHUNK + 7u;
    uint32_t i, k = 0, ordered = 1, prev = 0, first = 0, last = 0;

    for (i = 0; i < n; i++)
        fat32_run_list_add(&list, ((i * 7919u) % n) * 4u + 64u);   /* scattered, none adjacent */
    TEST_ASSERT_EQ(list.failed, 0, "the list is whole");
    TEST_ASSERT_EQ(fat32_run_list_sort(&list, n), 0, "it sorts");
    for (c = list.head; c; c = c->next)
        for (i = 0; i < c->n; i++, k++) {
            if (k == 0)
                first = c->runs[i].start;
            else if (prev > c->runs[i].start)
                ordered = 0;
            prev = last = c->runs[i].start;
        }
    TEST_ASSERT_EQ(k, n, "every run is kept");
    TEST_ASSERT_EQ(ordered, 1u, "the runs come out in cluster order");
    TEST_ASSERT_EQ(first, 64u, "from the lowest");
    TEST_ASSERT_EQ(last, (n - 1u) * 4u + 64u, "to the highest");
    fat32_run_list_free(&list);
}

/* Write a boot sector that describes the fixture, so fat32_init can mount it. */
static void fx_write_boot_sector(struct fx_volume *fx)
{
    uint8_t *b = fx->disk;

    b[0] = 0xEB; b[1] = 0x58; b[2] = 0x90;
    *(uint16_t *)(b + 11) = 512u;
    b[13] = 1u;
    *(uint16_t *)(b + 14) = FX_RESERVED;
    b[16] = 2u;
    b[21] = 0xF8;
    *(uint32_t *)(b + 32) = FX_SECTORS;
    *(uint32_t *)(b + 36) = FX_FAT_SECTORS;
    *(uint32_t *)(b + 44) = FX_ROOT_CLUSTER;
    *(uint16_t *)(b + 48) = 0u;
    *(uint16_t *)(b + 50) = 0u;
    b[66] = 0x29;
    memcpy(b + 71, "FIXTURE    ", 11);
    memcpy(b + 82, "FAT32   ", 8);
    b[510] = 0x55; b[511] = 0xAA;
}

/* The same torn replacement met by the next boot: a fresh volume over the
 * device repairs it at mount, keeps the old chain, stays usable, and does not
 * call the volume clean while the chain is still lost, at that shutdown or at
 * the mount after it. */
static void test_fat32_torn_entry_survives_remount(void)
{
    struct fx_volume fx;
    struct fat32_volume *mounted;
    struct fat32_dirent_loc loc;
    const uint32_t *disk_fat;
    uint32_t orig = 0, i;
    uint8_t *data;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_write_boot_sector(&fx);
    if (fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "F.BIN") == 0 &&
        fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "F.BIN", &loc) == 1)
        orig = fx_first_cluster(&loc);
    TEST_ASSERT(orig >= 2u && orig < 900u, "the file has its own cluster");
    if (orig < 2u || orig >= 900u) { fx_close(&fx); return; }
    loc.de.file_size = 512u;
    loc.de.first_cluster_hi = 0;
    loc.de.first_cluster_lo = 900u;               /* the torn write's first cluster */
    TEST_ASSERT_EQ(fat32_dir_rewrite_entry(fx.vol, &loc), 0, "entry torn");
    TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "on disk");
    disk_fat = (const uint32_t *)(fx.disk + FX_RESERVED * 512u);
    TEST_ASSERT_EQ(disk_fat[1] & 0x08000000u, 0u, "on a volume left in use");
    data = fx.disk + (uint64_t)cluster_to_sector(fx.vol, orig) * 512u;
    for (i = 0; i < 512u; i++)
        data[i] = (uint8_t)(i * 7u + 3u);

    mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the volume mounts after its repair");
    if (!mounted) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(mounted->read_only, 0, "writable");
    TEST_ASSERT_EQ(fat32_is_dirty(mounted), 1, "and still reports the chain left for repair");
    TEST_ASSERT(fat32_get_fat_entry(mounted, orig) >= FAT32_EOC, "the original chain stays allocated");
    TEST_ASSERT_EQ(fat32_create_file_vol(mounted, FX_ROOT_CLUSTER, "G.BIN"), 0, "a new file");
    TEST_ASSERT_EQ(fat32_dir_lookup(mounted, FX_ROOT_CLUSTER, "G.BIN", &loc), 1, "is listed");
    TEST_ASSERT(fx_first_cluster(&loc) != orig, "and is not handed the old chain");
    TEST_ASSERT_EQ((uint64_t)(int64_t)fat32_mark_clean(mounted), (uint64_t)(int64_t)-1,
                   "shutdown withholds the clean marker");
    TEST_ASSERT_EQ(scache_flush(mounted), 0, "flushed");
    TEST_ASSERT_EQ(disk_fat[1] & 0x08000000u, 0u, "so the device still says in use");
    fat32_dir_index_release(mounted);
    pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);

    mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the next boot mounts it too");
    if (mounted) {
        TEST_ASSERT_EQ(fat32_is_dirty(mounted), 1, "and finds the chain again");
        TEST_ASSERT(fat32_get_fat_entry(mounted, orig) >= FAT32_EOC, "still allocated");
        fat32_dir_index_release(mounted);
        pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    }
    for (i = 0; i < 512u; i++)
        if (data[i] != (uint8_t)(i * 7u + 3u))
            break;
    TEST_ASSERT_EQ(i, 512u, "with its data intact");
    fx_close(&fx);
}

/* The newest fsck report in the log ring contains `text`. */
static int fx_fsck_reported(const char *text)
{
    uint32_t n, head, i;
    const klog_entry_t *ring = klog_get_ring(&n, &head);

    for (i = 1; ring && i <= n; i++) {
        const klog_entry_t *e = &ring[(head + KLOG_RING_SIZE - i) % KLOG_RING_SIZE];

        if (strcmp(e->subsystem, "fsck") == 0 && strstr(e->message, "lost clusters -- "))
            return strstr(e->message, text) != (char *)0;
    }
    return 0;
}

/* A marker that could not be read at mount, over a device that still says
 * clean: the repair that keeps lost clusters marks the volume in use itself,
 * because nothing else in the session need write, and the next mount would
 * otherwise trust the old clean marker. */
static void test_fat32_kept_chain_marks_unread_marker(void)
{
    TEST_KLOG_EXPECT("fat32", "auto-fsck: errors remain (-1); refusing to mount");
    TEST_KLOG_EXPECT("fsck", "the repair did not reach the device");
    struct fx_volume fx;
    struct fat32_volume *mounted;
    uint32_t *disk_fat;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_write_boot_sector(&fx);
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[500] = 0x0FFFFFFFu;                     /* a lost cluster, in both copies */
    disk_fat[FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR + 500u] = 0x0FFFFFFFu;
    fx_disk_clean(&fx);

    /* The marker cannot be written, then cannot be made durable: no mount is
     * reported usable on a marker a power loss could take back. */
    fx.fail_read_lba = FX_RESERVED;                  /* the marker's sector fails its first read */
    fx.fail_read_once = 1;
    fx.fail_write_lba = FX_RESERVED;
    mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted == (struct fat32_volume *)0, "a marker that cannot be written refuses the mount");
    TEST_ASSERT(fx_fsck_reported("Errors remain"), "and the repair says it failed");
    fx.fail_write_lba = FX_NO_FAULT;
    fx.fail_read_lba = FX_RESERVED;
    fx.fail_read_once = 1;
    fx.fail_sync = 1;
    fx.fail_sync_skip = 1u;             /* the one before the repair works */
    if (!mounted)
        mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted == (struct fat32_volume *)0, "and so does one the device cannot sync");
    TEST_ASSERT(fx_fsck_reported("Errors remain"), "whose repair the device did not store");
    fx.fail_sync = 0;

    /* The retry reads the marker back from the device's cache, so it has
     * nothing to write; what it read still has to be made durable. */
    fx.synced_fat1[0] = fx.synced_fat1[1] = 0x0FFFFFFFu;
    if (!mounted)
        mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the retry mounts");
    TEST_ASSERT_EQ((fx.synced_fat1[0] | fx.synced_fat1[1]) & 0x08000000u, 0u,
                   "with the marker the failed sync left behind made durable");
    if (mounted) {
        fat32_dir_index_release(mounted);
        pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    }

    fx_disk_clean(&fx);
    fx.fail_read_lba = FX_RESERVED;
    fx.fail_read_once = 1;
    fx.synced_fat1[0] = fx.synced_fat1[1] = 0x0FFFFFFFu;   /* what the device holds: clean */
    mounted = fat32_init(&fx.dev);
    fx.fail_read_lba = FX_NO_FAULT;
    fx.fail_read_once = 0;
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the volume mounts after its repair");
    if (!mounted) { fx_close(&fx); return; }
    TEST_ASSERT_EQ((fx.synced_fat1[0] | fx.synced_fat1[1]) & 0x08000000u, 0u,
                   "and the marker was written before the device was synced");
    fx.syncs = 0;
    TEST_ASSERT_EQ((uint64_t)(int64_t)fat32_device_sync(mounted), 0ull, "a flush with nothing new succeeds");
    TEST_ASSERT_EQ(fx.syncs, 0u, "and costs no second device flush");
    disk_fat[1] = fx.synced_fat1[0];                 /* a power loss: only what was synced is left */
    disk_fat[FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR + 1u] = fx.synced_fat1[1];
    TEST_ASSERT_EQ((uint64_t)(int64_t)fat32_mark_clean(mounted), (uint64_t)(int64_t)-1,
                   "shutdown withholds the clean marker");
    TEST_ASSERT_EQ(disk_fat[1] & 0x08000000u, 0u, "and the old one is gone from the device");
    fat32_dir_index_release(mounted);
    pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the next boot mounts it");
    if (mounted) {
        TEST_ASSERT_EQ(fat32_is_dirty(mounted), 1, "and finds the lost cluster again");
        fat32_dir_index_release(mounted);
        pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    }
    fx_close(&fx);
}

/* A dirty mount compares the two FATs once (in the repair), not twice. */
static void test_fat32_dirty_mount_compares_mirrors_once(void)
{
    struct fx_volume fx;
    struct fat32_volume *mounted;
    uint32_t *disk_fat;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_write_boot_sector(&fx);
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[1] &= ~0x08000000u;          /* bit 27 clear: not cleanly unmounted */
    disk_fat[FX_FAT_SECTORS * 128u + 1u] &= ~0x08000000u;
    fx.watch_lo = FX_RESERVED + FX_FAT_SECTORS;        /* the second FAT */
    fx.watch_hi = FX_RESERVED + 2u * FX_FAT_SECTORS;
    fx.watch_sectors = 0;
    mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the dirty volume mounts after its repair");
    TEST_ASSERT(fx.watch_sectors <= FX_FAT_SECTORS + 2u, "the second FAT is read about once");
    if (mounted)
        pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    fx_close(&fx);
}

/* The first change to a cleanly mounted volume puts the in-use marker on the
 * device before anything else: a session cut short after it is repaired at
 * the next mount, whatever it left half done (a rename whose old name could
 * not be removed left two names on one chain on a volume that mounted clean). */
static void test_fat32_first_write_marks_volume_in_use(void)
{
    struct fx_volume fx;
    struct fat32_volume *mounted;
    const uint32_t *disk_fat;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_write_boot_sector(&fx);
    fx_disk_clean(&fx);
    disk_fat = (const uint32_t *)(fx.disk + FX_RESERVED * 512u);
    mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the clean volume mounts");
    if (!mounted) { fx_close(&fx); return; }
    TEST_ASSERT((disk_fat[1] & 0x08000000u) != 0u, "a mount that writes nothing leaves the clean marker");
    fx.crash_after = fx.writes + 1u;                 /* only the first write of the session lands */
    (void)fat32_create_file_vol(mounted, mounted->bpb.root_cluster, "NEW.TXT");
    (void)scache_flush(mounted);
    TEST_ASSERT_EQ(disk_fat[1] & 0x08000000u, 0u, "the first write to land is the in-use marker");
    fx.crash_after = FX_NO_CRASH;
    fat32_dir_index_release(mounted);
    pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    mounted = fat32_init(&fx.dev);                   /* the next boot, after the cut-short session */
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the cut-short volume mounts after its repair");
    if (mounted) {
        fat32_dir_index_release(mounted);
        pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    }
    fx_close(&fx);
}

/* A marker that could not be read at mount is not one seen dirty: the
 * session's first write still puts the in-use marker on the device. */
static void test_fat32_unreadable_marker_still_marked(void)
{
    struct fx_volume fx;
    struct fat32_volume *mounted;
    const uint32_t *disk_fat;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_write_boot_sector(&fx);
    fx_disk_clean(&fx);
    disk_fat = (const uint32_t *)(fx.disk + FX_RESERVED * 512u);
    fx.fail_read_lba = FX_RESERVED;                  /* the marker's sector fails its first read */
    fx.fail_read_once = 1;
    mounted = fat32_init(&fx.dev);
    fx.fail_read_lba = FX_NO_FAULT;
    fx.fail_read_once = 0;
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the volume mounts after its repair");
    if (!mounted) { fx_close(&fx); return; }
    (void)fat32_create_file_vol(mounted, mounted->bpb.root_cluster, "NEW.TXT");
    (void)scache_flush(mounted);
    TEST_ASSERT_EQ(disk_fat[1] & 0x08000000u, 0u, "the session's writes put the in-use marker on the device");
    fat32_dir_index_release(mounted);
    pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    fx_close(&fx);
}

/* A session whose changes are all still in the cache at shutdown has not
 * marked its volume in use yet: the clean-shutdown flush marks it first, so
 * a flush cut short leaves a volume the next mount repairs. */
static void test_fat32_shutdown_flush_marks_in_use_first(void)
{
    struct fx_volume fx;
    struct fat32_volume *mounted;
    const uint32_t *disk_fat;
    uint32_t before;
    uint8_t sector[512];

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_write_boot_sector(&fx);
    fx_disk_clean(&fx);
    disk_fat = (const uint32_t *)(fx.disk + FX_RESERVED * 512u);
    mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the clean volume mounts");
    if (!mounted) { fx_close(&fx); return; }
    before = fx.writes;
    TEST_ASSERT_EQ(fat32_read_sector(mounted, mounted->bpb.first_fat_sector + 1u, sector), 0, "a FAT sector is read");
    sector[0] = 0xF7;                                /* a change to it, still only in the cache */
    TEST_ASSERT_EQ(fat32_write_sector(mounted, mounted->bpb.first_fat_sector + 1u, sector), 0, "and changed");
    TEST_ASSERT_EQ(fx.writes, before, "the change waits in the cache");
    fx.crash_after = fx.writes + 1u;                 /* only the first write of the shutdown lands */
    fat32_mark_clean(mounted);
    TEST_ASSERT_EQ(disk_fat[1] & 0x08000000u, 0u, "the first write to land is the in-use marker");
    fx.crash_after = FX_NO_CRASH;
    fat32_dir_index_release(mounted);
    pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the cut-short volume mounts after its repair");
    if (mounted) {
        fat32_dir_index_release(mounted);
        pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    }
    fx_close(&fx);
}

/* An orderly shutdown seals every mounted FAT32 volume, not only X:, and
 * passes over a root another filesystem mounted. */
static struct vfs_node *s_seal_fat_root;
static struct vfs_node *s_seal_other_root;

static struct vfs_node *fx_seal_root_of(char letter)
{
    if (letter == 'D')
        return s_seal_fat_root;
    if (letter == 'E')
        return s_seal_other_root;
    return (struct vfs_node *)0;
}

/* A session that writes nothing meets an entry naming the root: before the shutdown, after
 * one clean seal, between the staging and the write-back of the clean mark, or in the
 * shutdown's device sync, also with one read error as the mark is taken back. Each time the
 * mark is off the device at once, unless that error came, durably after the shutdown, and the
 * next mount repairs the entry. */
static void test_fat32_refusal_reaches_the_next_mount(void)
{
    enum { BEFORE, RESEALED, STAGED, SYNCING, UNMARKED, UNMARKED_FIRST, WHEN_COUNT };
    uint32_t when;

    for (when = BEFORE; when < WHEN_COUNT; when++) {
        struct fx_volume fx;
        struct fat32_volume *vol;
        struct fat32_dir_entry *de;
        struct vfs_node *root;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_write_boot_sector(&fx);
        de = fx_raw(&fx, FX_ROOT_CLUSTER, 0u);
        memcpy(de->name, "ROOTDIR    ", 11);
        de->attr = FAT32_ATTR_DIRECTORY;
        de->first_cluster_lo = FX_ROOT_CLUSTER;
        fx_disk_clean(&fx);
        vol = fat32_init(&fx.dev);
        TEST_ASSERT(vol != (struct fat32_volume *)0, "a clean volume mounts");
        if (!vol) { fx_close(&fx); return; }
        root = fat32_get_root(vol);
        s_seal_fat_root = root;
        s_seal_other_root = (struct vfs_node *)0;
        if (when == RESEALED)
            TEST_ASSERT_EQ(fat32_seal_mounted(fx_seal_root_of), 0, "it is sealed once, clean");
        if (when == STAGED)
            TEST_ASSERT_EQ(fat32_mark_clean(vol), 0, "the clean mark is staged");
        fx.synced_fat1[0] = fx.synced_fat1[1] = 0x0FFFFFFFu;
        fx.look_unmarked = when == UNMARKED;
        if (when == SYNCING || when == UNMARKED) {
            fx.look_during_sync = root;
            fx.look_skip = 1u;      /* the sync before the marker holds the volume's lock: no lookup runs */
        } else {
            if (when == UNMARKED_FIRST) {       /* the marker's first read fails, once */
                fx.fail_read_lba = FX_RESERVED;
                fx.fail_read_once = 1;
            }
            TEST_ASSERT(fat32_dir_ops.finddir(root, "ROOTDIR") == NULL, "the entry is refused");
            if (when != UNMARKED_FIRST)
                TEST_ASSERT_EQ((((uint32_t *)(fx.disk + FX_RESERVED * 512u))[1] |
                                ((uint32_t *)(fx.disk + (FX_RESERVED + FX_FAT_SECTORS) * 512u))[1]) & 0x08000000u,
                               0u, "and the device marked at once");
        }
        if (when == STAGED)
            TEST_ASSERT_EQ(vfs_flush(root), 0, "and the shutdown's flush goes on");
        else
            TEST_ASSERT_EQ(fat32_seal_mounted(fx_seal_root_of), 1, "the shutdown leaves it for repair");
        TEST_ASSERT_EQ(vol->needs_repair, 1, "a repair is due");
        TEST_ASSERT_EQ((fx.synced_fat1[0] | fx.synced_fat1[1]) & 0x08000000u, 0u, "durably, in both copies");
        fat32_dir_index_release(vol);
        pmm_free_run(vol, (sizeof(struct fat32_volume) + 4095u) / 4096u);

        vol = fat32_init(&fx.dev);
        TEST_ASSERT(vol != (struct fat32_volume *)0, "the next mount repairs it");
        if (vol) {
            root = fat32_get_root(vol);
            vol->needs_repair = 0;
            (void)fat32_dir_ops.finddir(root, "ROOTDIR");
            TEST_ASSERT_EQ(vol->needs_repair, 0, "and the entry names the root no more");
            fat32_dir_index_release(vol);
            pmm_free_run(vol, (sizeof(struct fat32_volume) + 4095u) / 4096u);
        }
        s_seal_fat_root = (struct vfs_node *)0;
        fx_close(&fx);
    }
}

static void test_fat32_shutdown_seals_every_mounted_volume(void)
{
    static struct vfs_ops other_ops;
    struct vfs_node other;
    struct fx_volume fx;
    struct fat32_file root, lookalike;
    const uint32_t *disk_fat;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    disk_fat = (const uint32_t *)(fx.disk + FX_RESERVED * 512u);
    fx_root_dir(&fx, &root);
    memset(&other, 0, sizeof(other));
    other.type = VFS_DIRECTORY;
    other.ops = &other_ops;
    lookalike = root;                     /* its private data reads like a FAT32 root */
    other.fs_data = &lookalike;
    TEST_ASSERT(fat32_volume_from_root(&other) == (struct fat32_volume *)0,
                "another filesystem's root is not FAT32 whatever its data");
    TEST_ASSERT_EQ(disk_fat[1] & 0x08000000u, 0u, "the written volume is marked in use");
    s_seal_fat_root = &root.node;
    s_seal_other_root = &other;
    TEST_ASSERT_EQ(fat32_seal_mounted(fx_seal_root_of), 0, "every flush succeeds");
    s_seal_fat_root = s_seal_other_root = (struct vfs_node *)0;
    TEST_ASSERT((disk_fat[1] & 0x08000000u) != 0u, "a volume mounted as D: is marked clean on the device");
    fx_close(&fx);
}

/* A device that cannot take the in-use marker is asked for it once per
 * flush, not once per dirty sector: a failing USB drive answers each try
 * slowly, and a shutdown would wait on every one. */
static void test_fat32_failed_marker_tried_once_per_flush(void)
{
    struct fx_volume fx;
    struct fat32_volume *mounted;
    struct fat32_file root;
    uint8_t sector[512];
    uint32_t k, fat0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_write_boot_sector(&fx);
    fx_disk_clean(&fx);
    mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the clean volume mounts");
    if (!mounted) { fx_close(&fx); return; }
    fat0 = mounted->bpb.first_fat_sector;
    for (k = 1; k <= 4u; k++) {
        TEST_ASSERT_EQ(fat32_read_sector(mounted, fat0 + k, sector), 0, "a FAT sector is read");
        sector[0] = (uint8_t)(0xF0u + k);
        TEST_ASSERT_EQ(fat32_write_sector(mounted, fat0 + k, sector), 0, "and changed in cache");
    }
    fx.fail_write_lba = fat0;       /* the in-use marker cannot be written */
    fx.watch_lo = fat0;
    fx.watch_hi = fat0 + 1u;
    fx.watch_writes = 0;
    TEST_ASSERT(scache_flush(mounted) != 0, "the flush fails");
    TEST_ASSERT_EQ(fx.watch_writes, 1u, "the marker is tried once, not once per dirty sector");
    memset(&root, 0, sizeof(root));
    root.volume = mounted;
    root.first_cluster = FX_ROOT_CLUSTER;
    root.node.fs_data = &root;
    root.node.type = VFS_DIRECTORY;
    root.node.ops = &fat32_dir_ops;
    s_seal_fat_root = &root.node;
    fx.watch_writes = 0;
    TEST_ASSERT_EQ(fat32_seal_mounted(fx_seal_root_of), 1, "the volume is reported left dirty");
    s_seal_fat_root = (struct vfs_node *)0;
    TEST_ASSERT_EQ(fx.watch_writes, 1u, "and its shutdown tries the marker once");
    fx.fail_write_lba = FX_NO_FAULT;
    fx.watch_lo = fx.watch_hi = 0;
    fat32_dir_index_release(mounted);
    pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    fx_close(&fx);
}

/* A shutdown whose FSInfo sector cannot be read still writes back the
 * volume's cached FAT and directory sectors, and leaves the volume dirty. */
static void test_fat32_shutdown_flushes_cache_past_fsinfo_failure(void)
{
    struct fx_volume fx;
    const uint32_t *disk_fat;
    uint8_t sector[512];
    uint32_t fat1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    disk_fat = (const uint32_t *)(fx.disk + FX_RESERVED * 512u);
    fat1 = fx.vol->bpb.first_fat_sector + 1u;
    TEST_ASSERT_EQ(fat32_read_sector(fx.vol, fat1, sector), 0, "a FAT sector is read");
    sector[0] = 0xA5;
    TEST_ASSERT_EQ(fat32_write_sector(fx.vol, fat1, sector), 0, "and changed in cache");
    fx.vol->fsinfo_valid = 0;          /* the mount could not read FSInfo */
    fx.vol->fsinfo_unread = 1;
    fx.vol->bpb.fs_info_sector = 1u;
    fx.fail_read_lba = 1;              /* and it still cannot */
    TEST_ASSERT(fat32_mark_clean(fx.vol) != 0, "the volume is left dirty");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(fx.disk[(uint64_t)fat1 * 512u], 0xA5, "the cached FAT sector reached the device");
    TEST_ASSERT_EQ(disk_fat[1] & 0x08000000u, 0u, "and the volume is still marked in use");
    fx_close(&fx);
}

/* The clean marker sets bit 27 of FAT[1] in every FAT copy and leaves its
 * other bits as the volume has them, high four included. */
static void test_fat32_clean_marker_keeps_fat1_high_bits(void)
{
    struct fx_volume fx;
    struct fat32_volume *mounted;
    uint32_t *disk_fat;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_write_boot_sector(&fx);
    disk_fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    disk_fat[1] = 0xF7FFFFFFu;                   /* in use, every other bit set */
    disk_fat[FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR + 1u] = 0xF7FFFFFFu;
    mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the volume mounts");
    if (!mounted) { fx_close(&fx); return; }
    mounted->needs_repair = 0;                   /* the mount's repair is not under test */
    mounted->reclaims_pending = 0;
    TEST_ASSERT_EQ(fat32_mark_clean(mounted), 0, "the clean marker is staged");
    TEST_ASSERT_EQ(scache_flush(mounted), 0, "and written back");
    TEST_ASSERT_EQ(disk_fat[1], 0xFFFFFFFFu, "FAT[1] keeps its high bits");
    TEST_ASSERT_EQ(disk_fat[FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR + 1u], 0xFFFFFFFFu,
                   "in the mirror too");
    fat32_dir_index_release(mounted);
    pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    fx_close(&fx);
}

/* A volume mounted read-only is sealed at shutdown with nothing to write and
 * no failure reported. */
static void test_fat32_read_only_mount_seals_without_failure(void)
{
    struct fx_volume fx;
    struct fat32_file root;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.vol->read_only = 1;
    fx.vol->mounted_read_only = 1;
    fx_root_dir(&fx, &root);
    s_seal_fat_root = &root.node;
    TEST_ASSERT_EQ(fat32_seal_mounted(fx_seal_root_of), 0, "no failure is reported");
    s_seal_fat_root = (struct vfs_node *)0;
    TEST_ASSERT_EQ(fx.vol->sealed, 1, "and the volume is sealed");
    fx.vol->read_only = 0;
    fx.vol->mounted_read_only = 0;
    fx_close(&fx);
}

/* A shutdown whose flush failed is sealed with no clean marker staged: a
 * retry still puts the in-use marker on the device before the metadata. */
static void test_fat32_shutdown_retry_marks_in_use_first(void)
{
    struct fx_volume fx;
    struct fat32_volume *mounted;
    const uint32_t *disk_fat;
    uint8_t sector[512];

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_write_boot_sector(&fx);
    fx_disk_clean(&fx);
    disk_fat = (const uint32_t *)(fx.disk + FX_RESERVED * 512u);
    mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the clean volume mounts");
    if (!mounted) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_read_sector(mounted, mounted->bpb.first_fat_sector + 1u, sector), 0, "a FAT sector is read");
    sector[0] = 0xF7;
    TEST_ASSERT_EQ(fat32_write_sector(mounted, mounted->bpb.first_fat_sector + 1u, sector), 0, "and changed in cache");
    fx.fail_write_lba = mounted->bpb.first_fat_sector;  /* the marker cannot be written: the flush fails */
    fat32_mark_clean(mounted);
    TEST_ASSERT_EQ(mounted->sealed, 1, "the failed shutdown sealed the volume");
    TEST_ASSERT((disk_fat[1] & 0x08000000u) != 0u, "nothing reached the device");
    fx.fail_write_lba = FX_NO_FAULT;
    fx.crash_after = fx.writes + 1u;                   /* the retry is cut after its first write */
    fat32_mark_clean(mounted);
    TEST_ASSERT_EQ(disk_fat[1] & 0x08000000u, 0u, "the retry's first write is the in-use marker");
    fx.crash_after = FX_NO_CRASH;
    fat32_dir_index_release(mounted);
    pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    fx_close(&fx);
}

/* A copy of a FAT's first sector taken before the session's marker (an
 * evicted cache slot, a caller's buffer) never puts the clean bit back: the
 * device keeps saying in use until the volume is sealed. */
static void test_fat32_stale_marker_sector_keeps_in_use(void)
{
    struct fx_volume fx;
    struct fat32_volume *mounted;
    uint32_t *fat1, *fat2;
    uint8_t stale[3u * 512u];
    uint32_t first;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_write_boot_sector(&fx);
    fx_disk_clean(&fx);
    fat1 = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    fat2 = fat1 + FX_FAT_SECTORS * 128u;
    mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the clean volume mounts");
    if (!mounted) { fx_close(&fx); return; }
    first = mounted->bpb.first_fat_sector;
    memcpy(stale, fx.disk + (uint64_t)first * 512u, 512u);     /* read while still clean */
    TEST_ASSERT_EQ(fat32_dev_write(mounted, first, 1, stale), 0, "the stale sector is written");
    TEST_ASSERT_EQ(fat1[1] & 0x08000000u, 0u, "the primary keeps the in-use bit");
    TEST_ASSERT_EQ(fat2[1] & 0x08000000u, 0u, "and so does the mirror");
    /* A run starting before the mirror's first sector and covering it. */
    memcpy(stale, fx.disk + (uint64_t)(first + FX_FAT_SECTORS - 1u) * 512u, 512u);
    memcpy(stale + 512u, fx.disk + (uint64_t)first * 512u, 512u);
    ((uint32_t *)(stale + 512u))[1] |= 0x08000000u;
    memcpy(stale + 1024u, fx.disk + (uint64_t)(first + FX_FAT_SECTORS + 1u) * 512u, 512u);
    TEST_ASSERT_EQ(fat32_dev_write(mounted, first + FX_FAT_SECTORS - 1u, 3, stale), 0, "the run is written");
    TEST_ASSERT_EQ(fat2[1] & 0x08000000u, 0u, "a run over the mirror's first sector keeps the bit");
    TEST_ASSERT_EQ(fat2[0], 0x0FFFFFF8u, "and the rest of that sector as given");
    fat32_dir_index_release(mounted);
    pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    fx_close(&fx);
}

/* A mount that repairs the first FAT sector's mirror leaves both copies
 * saying the same thing about the volume: the repair write marked it in use. */
static void test_fat32_mirror_repair_keeps_marker(void)
{
    struct fx_volume fx;
    struct fat32_volume *mounted;
    uint32_t *fat1, *fat2;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_write_boot_sector(&fx);
    fx_disk_clean(&fx);
    fat1 = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    fat2 = fat1 + FX_FAT_SECTORS * 128u;
    fat2[20] = 0x0FFFFFFFu;                          /* the mirror disagrees in its first sector */
    mounted = fat32_init(&fx.dev);
    TEST_ASSERT(mounted != (struct fat32_volume *)0, "the volume mounts");
    TEST_ASSERT_EQ(fat2[20], fat1[20], "the mirror is repaired");
    TEST_ASSERT_EQ(fat2[1], fat1[1], "both copies carry the same marker");
    TEST_ASSERT_EQ(fat1[1] & 0x08000000u, 0u, "and it says in use: the repair wrote to the volume");
    if (mounted) {
        fat32_dir_index_release(mounted);
        pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
    }
    fx_close(&fx);
}

/* A fresh cluster built in the caller's scratch zeros only what the data
 * leaves uncovered, and lands whole. */
static void test_fat32_fill_fresh_cluster_in_scratch(void)
{
    struct fx_volume fx;
    static uint8_t scratch[4096];
    const uint8_t *disk;
    uint32_t k, bad = 0;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx.vol->bpb.sectors_per_cluster = 8u;
    memset(scratch, 0xEE, sizeof(scratch));
    TEST_ASSERT_EQ(fat32_fill_fresh_cluster(fx.vol, FX_ROOT_CLUSTER + 1u, 100u, (const uint8_t *)"data", 4u,
                                            scratch, sizeof(scratch)), 0, "the cluster is filled");
    disk = fx.disk + (uint64_t)cluster_to_sector(fx.vol, FX_ROOT_CLUSTER + 1u) * 512u;
    for (k = 0; k < sizeof(scratch); k++) {
        uint8_t want = (k >= 100u && k < 104u) ? (uint8_t)"data"[k - 100u] : 0u;

        if (disk[k] != want || scratch[k] != want)
            bad++;
    }
    TEST_ASSERT_EQ(bad, 0u, "the scratch was the buffer: data at its place, zeros around it");
    fx_close(&fx);
}

/* A directory listing that cannot follow its chain is an error, not a shorter
 * directory: the partial listing used to be cached as the whole one. */
static void test_fat32_listing_unreadable_fat_is_error(void)
{
    struct fx_volume fx;
    struct fat32_file dir;
    struct vfs_dirent ent;
    char name[12] = "f00.txt";
    uint32_t n;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    for (n = 0; n < FX_DIR_ENTRIES + 4u; n++) {
        name[1] = (char)('0' + n / 10u);
        name[2] = (char)('0' + n % 10u);
        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, name), 0, "file created");
    }
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, FX_ROOT_CLUSTER) < FAT32_EOC, "the root spans two clusters");
    fx_root_dir(&fx, &dir);
    fx_cold(&fx);
    fx.fail_read_lba = FX_RESERVED;
    TEST_ASSERT_EQ(vfs_readdir_entry(&dir.node, 0, &ent), VFS_DIR_ERROR,
                   "a listing that cannot follow its chain is an error");
    TEST_ASSERT_EQ(fx.vol->dir_cached_cluster, FAT32_DIR_CACHE_NONE, "and is not cached");
    fx.fail_read_lba = FX_NO_FAULT;
    TEST_ASSERT_EQ(vfs_readdir_entry(&dir.node, FX_DIR_ENTRIES + 3u, &ent), VFS_DIR_ENTRY,
                   "the retry reaches the last file");
    TEST_ASSERT_EQ(vfs_readdir_entry(&dir.node, FX_DIR_ENTRIES + 4u, &ent), VFS_DIR_END, "then the end");
    fx_close(&fx);
}

/* A node finddir handed out stays that file's while it is held: nodes used to
 * point into the listing of one directory, so listing another directory turned
 * an open handle's node into a different file. */
static void test_fat32_open_node_survives_other_listing(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *a, *sub, *x, *again;
    uint32_t a_cluster, sub_cluster;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "a.txt"), 0, "file created");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "SUB"), 0, "directory created");
    sub_cluster = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "SUB");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, sub_cluster, "x.txt"), 0, "file in it created");
    fx_root_dir(&fx, &root);

    a = fat32_dir_ops.finddir(&root.node, "a.txt");
    TEST_ASSERT(a != NULL, "a.txt found");
    if (!a) { fx_close(&fx); return; }
    a->ref_count = 1;                                  /* as an open handle holds it */
    a_cluster = ((struct fat32_file *)a->fs_data)->first_cluster;

    sub = fat32_dir_ops.finddir(&root.node, "SUB");
    TEST_ASSERT(sub != NULL && sub != a, "SUB found, in a node of its own");
    x = sub ? fat32_dir_ops.finddir(sub, "x.txt") : NULL;
    TEST_ASSERT(x != NULL && x != a && x != sub, "x.txt found after listing SUB");
    TEST_ASSERT_EQ(strcmp(a->name, "a.txt"), 0, "the held node is still a.txt");
    TEST_ASSERT_EQ(((struct fat32_file *)a->fs_data)->first_cluster, a_cluster, "with its own chain");
    TEST_ASSERT_EQ(((struct fat32_file *)a->fs_data)->dir_cluster, FX_ROOT_CLUSTER, "in its own directory");
    again = fat32_dir_ops.finddir(&root.node, "a.txt");
    TEST_ASSERT(again == a, "finding a.txt again gives the node already held");
    a->ref_count = 0;
    fx_close(&fx);
}

/* Delete-on-close of a directory removes it at the last close when it is
 * empty, through rmdir (unlink refuses a directory), and keeps a nonempty one. */
static void test_fat32_directory_delete_on_close(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *e, *f;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "EMPTY"), 0, "empty directory created");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "FULL"), 0, "second directory created");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "FULL"), "a.txt"), 0,
                   "with a file in it");
    fx_root_dir(&fx, &root);
    e = fat32_dir_ops.finddir(&root.node, "EMPTY");
    TEST_ASSERT(e != NULL && (e->type & VFS_DIRECTORY), "the empty directory is found");
    if (e) {
        e->ref_count = 1;
        e->delete_on_close = 1;
        TEST_ASSERT_EQ(vfs_close(e), 0, "its last close deletes it");
        fat32_dir_cache_invalidate(fx.vol);
        TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "EMPTY") == NULL, "and it is gone");
    }
    f = fat32_dir_ops.finddir(&root.node, "FULL");
    TEST_ASSERT(f != NULL, "the nonempty directory is found");
    if (f) {
        f->ref_count = 1;
        f->delete_on_close = 1;
        TEST_ASSERT(vfs_close(f) != 0, "its delete fails at the last close");
        fat32_dir_cache_invalidate(fx.vol);
        TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "FULL") != NULL, "and it stays");
    }
    fx_close(&fx);
}

/* The on-disk attribute byte of `name` in the root, or 0xFF when absent. */
static uint8_t fx_attr_of(struct fx_volume *fx, const char *name)
{
    struct fat32_dirent_loc loc;

    fat32_dir_cache_invalidate(fx->vol);
    return fat32_dir_lookup(fx->vol, FX_ROOT_CLUSTER, name, &loc) == 1 ? loc.de.attr : 0xFF;
}

/* `name` in the root holding five bytes "hello", with `attr` stored. */
static struct vfs_node *fx_populated(struct fx_volume *fx, struct fat32_file *root, const char *name,
                                     uint8_t attr)
{
    struct vfs_node *n;

    if (fat32_create_file_vol(fx->vol, FX_ROOT_CLUSTER, name) != 0)
        return (struct vfs_node *)0;
    n = fat32_dir_ops.finddir(&root->node, name);
    if (!n || fat32_file_ops.write(n, 0, 5, (const uint8_t *)"hello") != 5 ||
        fx_set_attr(fx, name, attr) != 0)
        return (struct vfs_node *)0;
    return n;
}

static int fx_holds_hello(struct vfs_node *n)
{
    uint8_t buf[8] = { 0 };

    return fat32_file_ops.read(n, 0, 5, buf) == 5 && memcmp(buf, "hello", 5) == 0;
}

/* A file is renamed while a handle holds it, and a new file takes the old name: each
 * handle reads, writes and truncates its own file, and the new name opens the held node.
 * To a free name, over a file, over a file with the last write reported failed, and to
 * the file's own 8.3 name. A file in use is not replaced. */
static void test_fat32_rename_of_an_open_file(void)
{
    enum { FREE, OVER, OVER_UNSURE, OWN_ALIAS, KINDS };
    uint32_t kind;

    for (kind = FREE; kind < KINDS; kind++) {
        const char *from = kind == OWN_ALIAS ? "example.txt" : "A.TXT";
        const char *to = kind == OWN_ALIAS ? "EXAMPL~1.TXT" : "B.TXT";
        const char *shown = kind == OWN_ALIAS ? "exampl~1.txt" : "b.txt";   /* a short name alone */
        struct fx_volume fx;
        struct fat32_file root;
        struct vfs_node *held, *fresh, *over;
        uint8_t got[5];

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_root_dir(&fx, &root);
        held = fx_populated(&fx, &root, from, 0);
        TEST_ASSERT(held != NULL, "the file is made");
        if (!held) { fx_close(&fx); return; }
        held->ref_count = 1;
        if (kind == OVER || kind == OVER_UNSURE) {
            over = fx_populated(&fx, &root, to, 0);
            TEST_ASSERT(over != NULL && over != held, "and the file in the way");
            if (!over) { fx_close(&fx); return; }
            over->ref_count = 1;
            TEST_ASSERT(fat32_dir_ops.rename(&root.node, from, to, VFS_RENAME_REPLACE_EXISTING) != 0,
                        "a file in use is not replaced");
            over->ref_count = 0;
        }
        scache_flush(fx.vol);
        if (kind == OVER_UNSURE) {
            fx.fault_seen = 0u;
            fx.fault_from = 1u;                     /* the source's removal, then the switch */
            fx.fault_to = 2u;
            fx.fault_landed = 0u;
            fx.fault_reads = FX_READ_ONCE;
            fx.fault_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
        }
        TEST_ASSERT_EQ(fat32_dir_ops.rename(&root.node, from, to, VFS_RENAME_REPLACE_EXISTING) != 0,
                       kind == OVER_UNSURE, "renamed while open");
        fx.fault_lba = FX_NO_FAULT;
        fx.fail_read_lba = FX_NO_FAULT;
        TEST_ASSERT(fat32_dir_ops.finddir(&root.node, to) == held, "the new name is the open file");
        TEST_ASSERT_EQ(strcmp(held->name, shown), 0, "which goes by the name");
        TEST_ASSERT_EQ(fx_listed(&root.node, shown), 1u, "its directory lists");

        fresh = fx_populated(&fx, &root, from, 0);
        TEST_ASSERT(fresh != NULL && fresh != held, "the old name is another file");
        if (fresh && fresh != held) {
            fresh->ref_count = 1;
            TEST_ASSERT_EQ(fat32_file_ops.write(fresh, 0, 5, (const uint8_t *)"fresh"), 5, "written");
            TEST_ASSERT_EQ(fat32_file_ops.write(held, 0, 5, (const uint8_t *)"held!"), 5, "and the first");
            TEST_ASSERT_EQ(fat32_file_ops.truncate(held, 4u), 0, "which is cut short");
            fresh->ref_count = 0;
        }
        held->ref_count = 0;
        fx_cold(&fx);
        memset(fx.vol->open_files, 0, sizeof(fx.vol->open_files));
        held = fat32_dir_ops.finddir(&root.node, to);
        TEST_ASSERT(held && fat32_file_ops.read(held, 0, 5, got) == 4 && memcmp(got, "held", 4) == 0,
                    "the renamed file holds its own data on the device");
        fresh = fat32_dir_ops.finddir(&root.node, from);
        TEST_ASSERT(fresh && fat32_file_ops.read(fresh, 0, 5, got) == 5 && memcmp(got, "fresh", 5) == 0,
                    "and the new file its own");
        fx_close(&fx);
    }
}

/* An open file or directory is not deleted through its 8.3 name, which no listing shows,
 * so the VFS does not see that it is open, not even when its last close is about to delete
 * it. That close deletes its own file once, and never a new one that took the name. */
static void test_fat32_delete_of_an_open_file(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *held, *dir, *fresh;
    uint8_t got[5];

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    held = fx_populated(&fx, &root, "example.txt", 0);
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "directory one"), 0, "a directory is made");
    dir = fat32_dir_ops.finddir(&root.node, "directory one");
    TEST_ASSERT(held && dir, "both are found");
    if (!held || !dir) { fx_close(&fx); return; }
    held->ref_count = 1;
    dir->ref_count = 1;

    TEST_ASSERT(fat32_dir_ops.unlink(&root.node, "EXAMPL~1.TXT") != 0, "an open file is not deleted");
    TEST_ASSERT(fat32_dir_ops.rmdir(&root.node, "DIRECT~1") != 0, "nor an open directory");
    TEST_ASSERT(fat32_file_ops.read(held, 0, 5, got) == 5 && memcmp(got, "hello", 5) == 0, "it keeps its data");
    TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "example.txt") == held, "and its name");
    dir->ref_count = 0;
    TEST_ASSERT_EQ(fat32_dir_ops.rmdir(&root.node, "DIRECT~1"), 0, "a closed directory goes");

    held->delete_on_close = 1;
    TEST_ASSERT(fat32_dir_ops.unlink(&root.node, "EXAMPL~1.TXT") != 0, "nor a file about to go");
    TEST_ASSERT_EQ(fat32_file_ops.delete_open(held), 0, "the last close deletes it");
    fresh = fx_populated(&fx, &root, "example.txt", 0);
    TEST_ASSERT(fresh && fresh != held, "a new file of the name is not the closing one");
    if (fresh && fresh != held) {
        TEST_ASSERT(fat32_file_ops.delete_open(held) != 0, "and that one cannot delete it");
        TEST_ASSERT(fx_holds_hello(fresh), "so it keeps its data");
        fresh->ref_count = 1;
        fresh->delete_on_close = 1;
        TEST_ASSERT_EQ(vfs_close(fresh), 0, "a close with the delete pending");
        TEST_ASSERT_EQ(fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "example.txt"), 0u, "deletes the file");
    }
    held->ref_count = 0;
    fx_close(&fx);
}

/* A native overwrite or supersede (VFS_O_NTATTRS) of a hidden or system file
 * is refused unless it asks for those bits, at the open and again at the
 * replace, which also catches a bit set between the two; a matching replace
 * empties the file and stores the attributes asked for plus archive. */
static void test_fat32_replace_keeps_hidden_and_system(void)
{
    static const uint8_t kinds[] = { FAT32_ATTR_HIDDEN, FAT32_ATTR_SYSTEM,
                                     FAT32_ATTR_HIDDEN | FAT32_ATTR_SYSTEM };
    static const char *const names[] = { "h.txt", "s.txt", "b.txt" };
    struct fx_volume fx;
    struct fat32_file root;
    uint32_t i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    for (i = 0; i < sizeof(kinds); i++) {
        const char *name = names[i];
        struct vfs_node *n = fx_populated(&fx, &root, name, kinds[i]);
        uint32_t ask = (uint32_t)kinds[i] << VFS_O_ATTR_SHIFT;

        TEST_ASSERT(n != NULL, "a populated file with the attribute");
        if (!n)
            continue;
        TEST_ASSERT_EQ(n->ops->open(n, VFS_O_TRUNC | VFS_O_NTATTRS), -VFS_OPEN_EACCES,
                       "an overwrite that does not ask for the bit is refused at the open");
        TEST_ASSERT_EQ(n->ops->replace(n, 0), -VFS_OPEN_EACCES, "and at the replace");
        if (kinds[i] == (FAT32_ATTR_HIDDEN | FAT32_ATTR_SYSTEM)) {
            TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), -VFS_OPEN_EACCES,
                           "a hidden system file is refused when only hidden is asked for");
            TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_SYSTEM), -VFS_OPEN_EACCES,
                           "and when only system is asked for");
        }
        TEST_ASSERT(fx_holds_hello(n), "which leaves the contents");
        TEST_ASSERT_EQ(fx_attr_of(&fx, name), kinds[i], "and the attributes");
        TEST_ASSERT_EQ(n->ops->open(n, VFS_O_TRUNC | VFS_O_NTATTRS | ask), 0,
                       "an overwrite that asks for it opens");
        TEST_ASSERT_EQ(n->ops->replace(n, kinds[i] | FAT32_ATTR_READ_ONLY), 0, "and replaces the file");
        TEST_ASSERT_EQ(fx_attr_of(&fx, name),
                       (uint8_t)(kinds[i] | FAT32_ATTR_READ_ONLY | FAT32_ATTR_ARCHIVE),
                       "which stores the attributes asked for plus archive");
        TEST_ASSERT(((struct fat32_file *)n->fs_data)->file_size == 0 && n->size == 0, "and is empty");
    }
    {
        struct vfs_node *p = fx_populated(&fx, &root, "p.txt", 0);

        TEST_ASSERT(p != NULL, "a plain populated file");
        if (p) {
            TEST_ASSERT_EQ(p->ops->open(p, VFS_O_TRUNC | VFS_O_NTATTRS), 0, "passes the open's check");
            TEST_ASSERT_EQ(fx_set_attr(&fx, "p.txt", FAT32_ATTR_SYSTEM), 0,
                           "then becomes a system file");
            TEST_ASSERT_EQ(p->ops->replace(p, 0), -VFS_OPEN_EACCES, "so the replace is refused");
            TEST_ASSERT(fx_holds_hello(p), "and the contents stay");
        }
    }
    fx_close(&fx);
}

/* A native overwrite reads its directory once, in whole runs: the open's
 * early attribute check reads only the recorded entry, and the replace walks
 * a cluster in one request of up to eight sectors, not one per sector. */
static void test_fat32_replace_reads_directory_in_runs(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;
    uint32_t i;

    TEST_ASSERT_EQ(fx_open_sized(&fx, FX_SECTORS, 8u), 0, "fixture volume of 8-sector clusters");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    for (i = 0; i < 40u; i++) {
        char nm[8] = { 'f', (char)('0' + i / 10u), (char)('0' + i % 10u), '.', 't', 'x', 't', 0 };

        TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, nm), 0, "a file filling the directory");
    }
    n = fx_populated(&fx, &root, "h.txt", FAT32_ATTR_HIDDEN);
    TEST_ASSERT(n != NULL, "a populated hidden file past three sectors of entries");
    if (n) {
        uint64_t lo = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
        uint32_t ask = (uint32_t)FAT32_ATTR_HIDDEN << VFS_O_ATTR_SHIFT;

        scache_flush(fx.vol);
        fx.watch_lo = lo;
        fx.watch_hi = lo + 8u;
        fx.watch_calls = 0;
        TEST_ASSERT_EQ(n->ops->open(n, VFS_O_TRUNC | VFS_O_NTATTRS | ask), 0, "the overwrite opens");
        TEST_ASSERT(fx.watch_calls <= 1u, "reading only the recorded entry");
        fx.watch_calls = 0;
        TEST_ASSERT_EQ(n->ops->open(n, VFS_O_TRUNC | VFS_O_NTATTRS), -VFS_OPEN_EACCES,
                       "an overwrite without the bit is still refused at the open");
        TEST_ASSERT(fx.watch_calls <= 1u, "from the same one read");
        fx.watch_calls = 0;
        TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), 0, "and the replace empties the file");
        TEST_ASSERT(fx.watch_calls <= 1u, "walking the directory's cluster in one request");
        fx.watch_hi = 0;
        fx_cold(&fx);
        TEST_ASSERT_EQ(fx_attr_of(&fx, "h.txt"), (uint8_t)(FAT32_ATTR_HIDDEN | FAT32_ATTR_ARCHIVE),
                       "with its attributes on the disk");
    }
    fx_close(&fx);
}

/* On a volume of one-sector clusters the ownership walk reads consecutive
 * clusters of the directory in one request, not one request a cluster. */
static void test_fat32_replace_reads_small_clusters_in_runs(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;
    uint32_t *fat;
    uint32_t c, e, made = 0;

    TEST_ASSERT_EQ(fx_open_sized(&fx, FX_SECTORS, 1u), 0, "fixture volume of one-sector clusters");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    /* The root directory: 130 empty files over nine consecutive clusters. */
    fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    for (c = 0; c < 9u; c++) {
        uint32_t cl = FX_ROOT_CLUSTER + c;
        struct fat32_dir_entry *de = (struct fat32_dir_entry *)
            (fx.disk + (uint64_t)cluster_to_sector(fx.vol, cl) * 512u);

        memset(de, 0, 512u);
        for (e = 0; e < 512u / sizeof(*de) && made < 130u; e++, made++) {
            memcpy(de[e].name, "F000    TXT", 11);
            de[e].name[1] = (uint8_t)('0' + made / 100u);
            de[e].name[2] = (uint8_t)('0' + made / 10u % 10u);
            de[e].name[3] = (uint8_t)('0' + made % 10u);
            de[e].attr = FAT32_ATTR_ARCHIVE;
        }
        fat[cl] = (c + 1u < 9u) ? cl + 1u : 0x0FFFFFFFu;
    }
    fx_cold(&fx);
    fx_root_dir(&fx, &root);
    n = fx_populated(&fx, &root, "h.txt", FAT32_ATTR_HIDDEN);
    TEST_ASSERT(n != NULL, "a populated hidden file in the directory's ninth cluster");
    if (n) {
        uint64_t lo = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);

        TEST_ASSERT_EQ(((struct fat32_file *)n->fs_data)->dirent_cluster, FX_ROOT_CLUSTER + 8u,
                       "after 130 entries");
        scache_flush(fx.vol);
        fx.watch_lo = lo;
        fx.watch_hi = lo + 9u;
        fx.watch_calls = 0;
        TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), 0, "the replace empties the file");
        TEST_ASSERT(fx.watch_calls <= 2u, "reading nine one-sector clusters in two requests");
        fx.watch_hi = 0;
        fx_cold(&fx);
        TEST_ASSERT_EQ(fx_attr_of(&fx, "h.txt"), (uint8_t)(FAT32_ATTR_HIDDEN | FAT32_ATTR_ARCHIVE),
                       "with its attributes on the disk");
    }
    fx_close(&fx);
}

/* With every cache slot dirty a FAT read goes to the device: the ownership
 * walk still reads the directory chain's FAT sector once, not once a cluster. */
static void test_fat32_replace_walk_reads_fat_once_dirty_cache(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;
    uint32_t *fat;
    uint32_t c, e, made = 0;

    TEST_ASSERT_EQ(fx_open_sized(&fx, FX_SECTORS, 1u), 0, "fixture volume of one-sector clusters");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    for (c = 0; c < 9u; c++) {
        uint32_t cl = FX_ROOT_CLUSTER + c;
        struct fat32_dir_entry *de = (struct fat32_dir_entry *)
            (fx.disk + (uint64_t)cluster_to_sector(fx.vol, cl) * 512u);

        memset(de, 0, 512u);
        for (e = 0; e < 512u / sizeof(*de) && made < 130u; e++, made++) {
            memcpy(de[e].name, "F000    TXT", 11);
            de[e].name[1] = (uint8_t)('0' + made / 100u);
            de[e].name[2] = (uint8_t)('0' + made / 10u % 10u);
            de[e].name[3] = (uint8_t)('0' + made % 10u);
            de[e].attr = FAT32_ATTR_ARCHIVE;
        }
        fat[cl] = (c + 1u < 9u) ? cl + 1u : 0x0FFFFFFFu;
    }
    fx_cold(&fx);
    fx_root_dir(&fx, &root);
    n = fx_populated(&fx, &root, "h.txt", FAT32_ATTR_HIDDEN);
    TEST_ASSERT(n != NULL, "a populated hidden file after nine directory clusters");
    if (n) {
        static uint8_t junk[512];
        uint32_t i;

        scache_flush(fx.vol);
        scache_invalidate(fx.vol);
        for (i = 0; i < SCACHE_SLOTS; i++)
            TEST_ASSERT_EQ(fat32_write_sector(fx.vol, cluster_to_sector(fx.vol, 1000u + i), junk), 0,
                           "a cache slot waits dirty");
        fx.watch_lo = fx.vol->bpb.first_fat_sector;
        fx.watch_hi = fx.watch_lo + 1u;
        fx.watch_calls = 0;
        TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), 0, "the replace empties the file");
        TEST_ASSERT(fx.watch_calls <= 3u, "reading the directory chain's FAT sector once in the walk");
        fx.watch_hi = 0;
        fx_cold(&fx);
        TEST_ASSERT_EQ(fx_attr_of(&fx, "h.txt"), (uint8_t)(FAT32_ATTR_HIDDEN | FAT32_ATTR_ARCHIVE),
                       "with its attributes on the disk");
    }
    fx_close(&fx);
}

/* A fragmented directory whose chain cycles three times through `nsec` FAT
 * sectors: with every cache slot dirty the ownership walk still reads each
 * FAT sector once, however many it cycles through. With physical memory too
 * fragmented for any run of two frames (`fragmented` 1), the store still
 * grows a frame at a time, so the walk asks for no run and reads each sector
 * once. With every frame from the thirteenth on refused (`fragmented` 2), the
 * store's metadata grows with what it keeps, so the twelve frames there are
 * keep every sector (performance pass 3 P2: the index used to need thirteen
 * frames before it could keep a ninth sector, and fell back to one scratch
 * sector with the twelve it got still pinned). */
static void fx_alternating_fat_walk(uint32_t nsec, int fragmented)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;
    uint32_t *fat;
    uint32_t c, e, made = 0, chain[72], nclus = 3u * nsec, names = nclus * 16u - 1u;

    TEST_ASSERT(nclus <= 72u && (nsec - 1u) * 128u + 2u + 3u < 3000u, "the chain stays below the junk clusters");
    TEST_ASSERT_EQ(fx_open_sized(&fx, FX_SECTORS, 1u), 0, "fixture volume of one-sector clusters");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    for (c = 0; c < nclus; c++)                   /* FAT sector c % nsec, in turn */
        chain[c] = 2u + (c % nsec) * 128u + c / nsec;
    fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
    for (c = 0; c < nclus; c++) {
        uint32_t cl = chain[c];
        struct fat32_dir_entry *de = (struct fat32_dir_entry *)
            (fx.disk + (uint64_t)cluster_to_sector(fx.vol, cl) * 512u);

        memset(de, 0, 512u);
        for (e = 0; e < 512u / sizeof(*de) && made < names; e++, made++) {
            memcpy(de[e].name, "F0000   TXT", 11);
            de[e].name[1] = (uint8_t)('0' + made / 1000u);
            de[e].name[2] = (uint8_t)('0' + made / 100u % 10u);
            de[e].name[3] = (uint8_t)('0' + made / 10u % 10u);
            de[e].name[4] = (uint8_t)('0' + made % 10u);
            de[e].attr = FAT32_ATTR_ARCHIVE;
        }
        fat[cl] = (c + 1u < nclus) ? chain[c + 1u] : 0x0FFFFFFFu;
    }
    fx_cold(&fx);
    fx_root_dir(&fx, &root);
    n = fx_populated(&fx, &root, "h.txt", FAT32_ATTR_HIDDEN);
    TEST_ASSERT(n != NULL, "a populated hidden file after the fragmented directory clusters");
    if (n) {
        static uint8_t junk[512];
        uint32_t i;

        scache_flush(fx.vol);
        scache_invalidate(fx.vol);
        for (i = 0; i < SCACHE_SLOTS; i++)
            TEST_ASSERT_EQ(fat32_write_sector(fx.vol, cluster_to_sector(fx.vol, 3000u + i), junk), 0,
                           "a cache slot waits dirty");
        fx.watch_lo = fx.vol->bpb.first_fat_sector;
        fx.watch_hi = fx.watch_lo + nsec;
        fx.watch_calls = 0;
        if (fragmented == 2) {
            pmm_alloc_fail_task_filter_set(task_current()->pid);
            pmm_alloc_fail_max_injections_set(0xFFFFFFFFu);
            pmm_alloc_fail_countdown_set(13u);
            TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), 0, "the replace empties the file");
            pmm_alloc_fail_countdown_clear();
            pmm_alloc_fail_max_injections_clear();
            pmm_alloc_fail_task_filter_clear();
        } else if (fragmented) {
            uint64_t inj = pmm_alloc_fail_injections_triggered();

            pmm_alloc_fail_runs_set(task_current(), 2u);
            TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), 0, "the replace empties the file");
            pmm_alloc_fail_runs_clear();
            TEST_ASSERT_EQ(pmm_alloc_fail_injections_triggered() - inj, 0ull,
                           "the walk's store needs no run of frames");
        } else {
            TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), 0, "the replace empties the file");
        }
        TEST_ASSERT(fx.watch_calls <= nsec + 2u, "reading each of the FAT sectors once in the walk");
        fx.watch_hi = 0;
        fx_cold(&fx);
        TEST_ASSERT_EQ(fx_attr_of(&fx, "h.txt"), (uint8_t)(FAT32_ATTR_HIDDEN | FAT32_ATTR_ARCHIVE),
                       "with its attributes on the disk");
    }
    fx_close(&fx);
}

/* A damaged root directory: the file's name first, then a chain of deleted
 * entries running past the 2 MiB a FAT directory may hold, with no end entry.
 * The replace's ownership walk stops at that size and refuses, so it never
 * scans a volume-sized chain under the volume lock, and the file is kept
 * (performance pass 8 P2). */
static void test_fat32_replace_walk_stops_at_directory_limit(void)
{
    const uint32_t tail = 100u, tail_len = 520u;     /* with the root's cluster, 521 > 512 */
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;
    uint32_t *fat;
    uint32_t c, i, bpc;
    uint8_t *base;

    TEST_ASSERT_EQ(fx_open_sized(&fx, 16384u, 8u), 0, "fixture volume of 4 KiB clusters");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    n = fx_populated(&fx, &root, "h.txt", FAT32_ATTR_HIDDEN);
    TEST_ASSERT(n != NULL, "a populated hidden file first in the root");
    if (n) {
        fx_cold(&fx);
        bpc = fx.vol->bpb.sectors_per_cluster * 512u;
        fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
        base = fx.disk + (uint64_t)cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u;
        for (i = 0; i < bpc; i += 32u)
            if (base[i] == 0x00)
                base[i] = 0xE5;
        fat[FX_ROOT_CLUSTER] = tail;
        fat[FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR + FX_ROOT_CLUSTER] = tail;
        for (c = 0; c < tail_len; c++) {
            base = fx.disk + (uint64_t)cluster_to_sector(fx.vol, tail + c) * 512u;
            memset(base, 0, bpc);
            for (i = 0; i < bpc; i += 32u)
                base[i] = 0xE5;
            fat[tail + c] = (c + 1u < tail_len) ? tail + c + 1u : 0x0FFFFFFFu;
            fat[FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR + tail + c] = fat[tail + c];
        }
        fx_cold(&fx);
        /* Directory cluster 512 is tail + 510: nothing after it is read. */
        fx.watch_lo = cluster_to_sector(fx.vol, tail + 511u);
        fx.watch_hi = cluster_to_sector(fx.vol, tail + tail_len);
        fx.watch_calls = 0;
        TEST_ASSERT(n->ops->replace(n, FAT32_ATTR_HIDDEN) != 0,
                    "a replace in a directory past its size limit is refused");
        TEST_ASSERT_EQ((uint64_t)fx.watch_calls, 0ull, "reading nothing past 2 MiB of directory");
        fx.watch_hi = 0;
        TEST_ASSERT(fx_holds_hello(n), "and the file keeps its data");
    }
    fx_close(&fx);
}

static void test_fat32_replace_walk_alternating_fat_sectors(void)
{
    fx_alternating_fat_walk(9u, 0);
}

static void test_fat32_replace_walk_fragmented_memory(void)
{
    fx_alternating_fat_walk(24u, 1);
}

static void test_fat32_replace_walk_scarce_frames(void)
{
    fx_alternating_fat_walk(24u, 2);
}

/* The ownership walk's store meets a doubling it cannot make at 256 kept
 * sectors (growth from one hash frame to two fails): it keeps storing into the
 * table it has, so a walk cycling through 24 more sectors reads each once. */
static void test_fat32_own_store_failed_growth_keeps_storing(void)
{
    enum { KEPT = 256, MORE = 24, CYCLES = 5, N = KEPT + MORE * CYCLES + KEPT };
    static uint32_t clusters[N], out[N];
    struct fx_volume fx;
    uint32_t i, j, n = 0;
    int ok = 1;

    TEST_ASSERT_EQ(fx_open_sized(&fx, FX_SECTORS, 1u), 0, "fixture volume of one-sector clusters");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    for (j = 0; j < KEPT + MORE; j++)              /* cluster j * 128 lives in sector FX_RESERVED + j */
        *(uint32_t *)(fx.disk + (uint64_t)(FX_RESERVED + j) * 512u) = 0x100u + j;
    for (j = 0; j < KEPT; j++)
        clusters[n++] = j * 128u;
    for (i = 0; i < CYCLES; i++)
        for (j = KEPT; j < KEPT + MORE; j++)
            clusters[n++] = j * 128u;
    for (j = 0; j < KEPT; j++)
        clusters[n++] = j * 128u;
    scache_flush(fx.vol);
    scache_invalidate(fx.vol);
    {
        static uint8_t junk[512];

        for (i = 0; i < SCACHE_SLOTS; i++)
            TEST_ASSERT_EQ(fat32_write_sector(fx.vol, cluster_to_sector(fx.vol, 3000u + i), junk), 0,
                           "a cache slot waits dirty");
    }
    fx.watch_lo = FX_RESERVED;
    fx.watch_hi = FX_RESERVED + KEPT + MORE;
    fx.watch_calls = 0;
    g_fat32_own_test_grow_fail_np = 2u;
    TEST_ASSERT_EQ(fat32_own_fat_test_walk(fx.vol, clusters, n, out), 0, "the walk reads every entry");
    g_fat32_own_test_grow_fail_np = 0;
    for (i = 0; i < n; i++)
        if (out[i] != 0x100u + clusters[i] / 128u)
            ok = 0;
    TEST_ASSERT(ok, "every entry read is the one on the disk");
    TEST_ASSERT_EQ((uint64_t)fx.watch_calls, (uint64_t)(KEPT + MORE),
                   "each FAT sector is read once after the doubling failed");
    fx.watch_hi = 0;
    fx_close(&fx);
}

/* A replace's entry write that fails tells three disks apart by reading the
 * sector back: the old entry keeps the volume writable, and a sector that is
 * neither old nor new (a torn write) stops writes until a repair. */
static void test_fat32_replace_torn_entry_write(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    n = fx_populated(&fx, &root, "h.txt", FAT32_ATTR_HIDDEN);
    TEST_ASSERT(n != NULL, "a populated hidden file");
    if (n) {
        uint32_t sector = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);

        scache_flush(fx.vol);
        fx.fail_write_lba = sector;
        TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), -1, "a write that never landed fails the replace");
        fx.fail_write_lba = FX_NO_FAULT;
        TEST_ASSERT(!fx.vol->read_only && !fx.vol->needs_repair, "and leaves the volume writable");
        /* Torn inside the entry: the new attributes land, the old first
         * cluster and size stay, so the sector is neither old nor new. */
        fx.torn_bytes = ((struct fat32_file *)n->fs_data)->dirent_offset % 512u + 12u;
        fx.torn_fail_lba = sector;
        TEST_KLOG_EXPECT("fat32", "unverifiable, volume read-only until repair");
        TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), -1, "a torn write fails the replace");
        fx.torn_fail_lba = FX_NO_FAULT;
        TEST_ASSERT(fx.vol->read_only && fx.vol->needs_repair, "and stops writes until a repair");
        /* The first failure put the entry back as the device has it, so nothing was owed. */
        TEST_ASSERT_EQ(n->ops->close(n), 0, "and no close fails over the sector");
    }
    fx_close(&fx);
}

/* A replace whose directory-entry write fails changes nothing: the entry, its
 * attributes and its chain are as they were. */
static void test_fat32_failed_replace_keeps_file(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    n = fx_populated(&fx, &root, "h.txt", FAT32_ATTR_HIDDEN);
    TEST_ASSERT(n != NULL, "a populated hidden file");
    if (n) {
        uint32_t fc = ((struct fat32_file *)n->fs_data)->first_cluster, next = 0;

        scache_flush(fx.vol);
        fx.fail_write_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
        TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), -1, "a replace whose entry write fails fails");
        fx.fail_write_lba = FX_NO_FAULT;
        fx_cold(&fx);
        TEST_ASSERT(fx_holds_hello(n), "and the file keeps its contents");
        TEST_ASSERT_EQ(fx_attr_of(&fx, "h.txt"), FAT32_ATTR_HIDDEN, "and its attributes");
        TEST_ASSERT(fc >= 2 && fat32_read_fat_entry(fx.vol, fc, &next) == 0 && next != 0,
                    "and its cluster is still allocated");
        /* A device that applies the write and then reports an error: the
         * replace reads it back and counts it as done, so the node and the
         * disk agree on an empty file. */
        fx.landed_fail_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
        TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), 0, "a write that landed despite its error is a replace");
        fx.landed_fail_lba = FX_NO_FAULT;
        fx_cold(&fx);
        TEST_ASSERT(((struct fat32_file *)n->fs_data)->first_cluster == 0 && n->size == 0,
                    "and the file is empty on this side");
        TEST_ASSERT_EQ(fx_attr_of(&fx, "h.txt"), (uint8_t)(FAT32_ATTR_HIDDEN | FAT32_ATTR_ARCHIVE),
                       "as on the disk");
        TEST_ASSERT(fat32_read_fat_entry(fx.vol, fc, &next) == 0 && next == 0, "and its old cluster is free");
    }
    fx_close(&fx);
}

/* The old chain becomes free space only after the device has made the empty
 * entry durable: when the device cannot sync, the replace still stands and the
 * chain stays allocated (lost space for fsck, never clusters the old entry may
 * still name after a power loss). */
static void test_fat32_replace_frees_after_sync(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    n = fx_populated(&fx, &root, "h.txt", FAT32_ATTR_HIDDEN);
    TEST_ASSERT(n != NULL, "a populated hidden file");
    if (n) {
        uint32_t fc = ((struct fat32_file *)n->fs_data)->first_cluster, next = 0;

        scache_flush(fx.vol);
        fx.syncs = 0;
        fx.fail_sync = 1;
        TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), 0, "a replace whose device sync fails stands");
        fx.fail_sync = 0;
        TEST_ASSERT(fx.syncs >= 1, "after asking the device to sync");
        fx_cold(&fx);
        TEST_ASSERT_EQ(fx_attr_of(&fx, "h.txt"), (uint8_t)(FAT32_ATTR_HIDDEN | FAT32_ATTR_ARCHIVE),
                       "the entry is the empty file");
        TEST_ASSERT(fc >= 2 && fat32_read_fat_entry(fx.vol, fc, &next) == 0 && next != 0,
                    "and the old cluster is still allocated");
        TEST_ASSERT(fx.vol->needs_repair, "and the volume is marked for repair");
        fat32_mark_dirty(fx.vol);
        fat32_mark_clean(fx.vol);
        scache_flush(fx.vol);
        TEST_ASSERT((*(uint32_t *)(fx.disk + (uint64_t)fx.vol->bpb.first_fat_sector * 512u + 4u) &
                     0x08000000u) == 0, "so an unmount leaves no clean marker and the next mount repairs it");
    }
    fx_close(&fx);
}

/* Lock-free readers: a read never writes a dirty sector back, and a FAT walk
 * reads into a buffer of its own, so neither can disturb a writer that holds
 * vol->lock (a stale write-back, or a successor read from another sector). */
static void test_fat32_reads_leave_writers_alone(void)
{
    struct fx_volume fx;
    static uint8_t buf[512];
    uint32_t base, s, w, next, d, i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    base = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER + 7u);
    buf[0] = 0x5A;
    TEST_ASSERT_EQ(fat32_write_sector(fx.vol, base, buf), 0, "a sector waits dirty in the cache");
    w = fx.writes;
    for (s = 1; s <= SCACHE_SLOTS + 4u; s++)
        (void)fat32_read_sector(fx.vol, base + s, buf);
    TEST_ASSERT_EQ(fx.writes, w, "reads past every slot write nothing back");
    for (i = 0, d = 0; i < SCACHE_SLOTS; i++)
        d += fx.vol->cache[i].valid && fx.vol->cache[i].dirty && fx.vol->cache[i].sector == base;
    TEST_ASSERT_EQ(d, 1u, "and the dirty sector stays cached, dirty");
    for (i = 0; i < 512u; i++)
        fx.vol->sector_buf[i] = (uint8_t)(i * 7u + 3u);
    (void)fat32_next_cluster_checked(fx.vol, FX_ROOT_CLUSTER, &next);
    (void)fat32_read_fat_entry(fx.vol, FX_ROOT_CLUSTER, &next);
    for (i = 0; i < 512u && fx.vol->sector_buf[i] == (uint8_t)(i * 7u + 3u); i++)
        ;
    TEST_ASSERT_EQ(i, 512u, "a FAT walk leaves the volume's shared sector buffer alone");
    fx_close(&fx);
}

/* A volume whose clean marker is staged admits no replace until it is marked
 * in use again. */
static void test_fat32_replace_refused_when_sealed(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    n = fx_populated(&fx, &root, "h.txt", FAT32_ATTR_HIDDEN);
    TEST_ASSERT(n != NULL, "a populated hidden file");
    if (n) {
        uint32_t fc = ((struct fat32_file *)n->fs_data)->first_cluster;

        fat32_mark_clean(fx.vol);
        TEST_ASSERT(n->ops->replace(n, FAT32_ATTR_HIDDEN) != 0, "a replace after the clean marker is refused");
        TEST_ASSERT_EQ(((struct fat32_file *)n->fs_data)->first_cluster, fc, "and keeps the file's chain");
        fat32_mark_dirty(fx.vol);
        TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), 0, "and admitted once the volume is in use again");
    }
    fx_close(&fx);
}

/* The window between publishing the empty entry and settling its old chain:
 * an unmount that marks the volume clean while the replace waits on its sync
 * leaves no clean marker, and neither does one while a free the device refused
 * is owed; once it is stored the volume is clean. */
static void test_fat32_replace_reclaim_window(void)
{
    uint32_t leg;

    for (leg = 0; leg < 2u; leg++) {
        struct fx_volume fx;
        struct fat32_file root;
        struct vfs_node *n;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_root_dir(&fx, &root);
        n = fx_populated(&fx, &root, "h.txt", FAT32_ATTR_HIDDEN);
        TEST_ASSERT(n != NULL, "a populated hidden file");
        if (n) {
            uint32_t fc = ((struct fat32_file *)n->fs_data)->first_cluster;
            const uint32_t *fat1 = (const uint32_t *)(fx.disk + (uint64_t)fx.vol->bpb.first_fat_sector * 512u);

            fat32_mark_dirty(fx.vol);
            scache_flush(fx.vol);
            if (leg == 0u) {
                fx.clean_during_sync = 1;
                TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), 0, "a replace with an unmount during its sync");
                scache_flush(fx.vol);
                TEST_ASSERT((fat1[1] & 0x08000000u) == 0, "leaves no clean marker while its chain is unsettled");
            } else {
                fx.fail_write_lba = fx.vol->bpb.first_fat_sector + fc * 4u / 512u;
                TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), 0, "a replace whose free fails to write back");
                TEST_ASSERT(fat32_mark_clean(fx.vol) != 0, "leaves no clean marker while the free is owed");
                TEST_ASSERT((fat1[1] & 0x08000000u) == 0, "nor one on the disk");
                fx.fail_write_lba = FX_NO_FAULT;
                fat32_mark_dirty(fx.vol);
                TEST_ASSERT_EQ(fat32_mark_clean(fx.vol), 0, "a device that is well takes both");
                TEST_ASSERT_EQ(fat1[fc] & 0x0FFFFFFFu, 0u, "the free first");
            }
            TEST_ASSERT_EQ(fx.vol->reclaims_pending, 0u, "and settles its count");
        }
        fx_close(&fx);
    }
}

/* An entry write that reports an error and cannot be read back may or may not
 * have landed: the replace fails, the chain stays allocated, and the volume
 * takes no more writes and keeps no clean marker until a repair settles it. */
static void test_fat32_replace_unverifiable_write(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    n = fx_populated(&fx, &root, "h.txt", FAT32_ATTR_HIDDEN);
    TEST_ASSERT(n != NULL, "a populated hidden file");
    if (n) {
        uint32_t fc = ((struct fat32_file *)n->fs_data)->first_cluster, next = 0;
        uint32_t sector = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
        uint32_t reads;

        scache_flush(fx.vol);
        fx_cold(&fx);
        /* Count the reads of the entry's sector a replace makes before its
         * read-back, then fail exactly the read-back. */
        fx.landed_fail_lba = sector;
        fx.fail_read_lba = sector;
        fx.fail_read_skip = 1000u;
        TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), 0, "a probe replace whose write lands");
        reads = 1000u - fx.fail_read_skip;
        fx.landed_fail_lba = FX_NO_FAULT;
        fx.fail_read_lba = FX_NO_FAULT;
        fx_close(&fx);

        TEST_ASSERT_EQ(fx_open(&fx), 0, "a second fixture volume");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_root_dir(&fx, &root);
        n = fx_populated(&fx, &root, "h.txt", FAT32_ATTR_HIDDEN);
        TEST_ASSERT(n != NULL && reads >= 2u, "the same file, and the read-back is a read of its own");
        if (!n || reads < 2u) { fx_close(&fx); return; }
        fc = ((struct fat32_file *)n->fs_data)->first_cluster;
        scache_flush(fx.vol);
        fx_cold(&fx);
        fx.landed_fail_lba = sector;
        fx.fail_read_lba = sector;
        fx.fail_read_skip = reads - 1u;
        TEST_KLOG_EXPECT("fat32", "unverifiable, volume read-only until repair");
        TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), -1, "a write that cannot be verified fails the replace");
        fx.landed_fail_lba = FX_NO_FAULT;
        fx.fail_read_lba = FX_NO_FAULT;
        TEST_ASSERT(fx.vol->read_only && fx.vol->needs_repair, "and stops writes until a repair");
        {
            static uint8_t junk[512];
            uint32_t w = fx.writes;

            TEST_ASSERT(scache_flush(fx.vol) == 0 && fx.writes == w, "with nothing owed: the repair settles the entry");
            fx.vol->read_only = 0;      /* a sector the cache holds from before the volume stopped */
            TEST_ASSERT_EQ(fat32_write_sector(fx.vol, cluster_to_sector(fx.vol, FX_ROOT_CLUSTER + 7u), junk), 0,
                           "a sector waits dirty in the cache");
            fx.vol->read_only = 1;
            TEST_ASSERT(scache_flush(fx.vol) != 0 && fx.writes == w, "and stays there: the cache is stopped too");
        }
        TEST_ASSERT(fc >= 2 && fat32_read_fat_entry(fx.vol, fc, &next) == 0 && next != 0,
                    "with the old chain still allocated");
    }
    fx_close(&fx);
}

/* A damaged directory does not say which entry the open meant, or who else
 * owns the file's clusters: the replace is refused, even with the file's
 * recorded place on its own entry, and no entry changes. Three shapes: an
 * exact copy of the entry, a copy with the short name and another cluster
 * (open matches nodes by short name), and another name on the same cluster (a
 * cross-link whose chain a replace would free under the other file). */
static void test_fat32_replace_refuses_ambiguous_entry(void)
{
    static const char *const what[] = { "an exact copy", "the short name on another cluster",
                                         "another name on the file's cluster" };
    uint32_t shape;

    for (shape = 0; shape < 3u; shape++) {
        struct fx_volume fx;
        struct fat32_file root;
        struct vfs_node *n;

        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_root_dir(&fx, &root);
        n = fx_populated(&fx, &root, "A.TXT", FAT32_ATTR_HIDDEN);
        TEST_ASSERT(n != NULL, "a populated hidden file");
        if (n) {
            struct fat32_file *f = (struct fat32_file *)n->fs_data;
            uint8_t *dir;
            uint32_t k, at = 512u;

            scache_flush(fx.vol);
            dir = fx.disk + (uint64_t)cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u;
            for (k = 0; k < 512u; k += 32u)
                if (dir[k] != 0 && dir[k] != 0xE5 && dir[k + 11] != FAT32_ATTR_LFN &&
                    memcmp(dir + k, f->sfn, 11) == 0)
                    at = k;
            TEST_ASSERT(at < 480u && dir[at + 32u] == 0, "the short entry has a free slot after it");
            if (at < 480u) {
                memcpy(dir + at + 32u, dir + at, 32u);
                dir[at + 32u + 11] = 0;   /* the copy is plain */
                if (shape == 1u) {
                    dir[at + 32u + 20] = dir[at + 32u + 21] = 0;   /* first cluster 0 */
                    dir[at + 32u + 26] = dir[at + 32u + 27] = 0;
                } else if (shape == 2u) {
                    dir[at + 32u] = 'B';
                }
                fx_cold(&fx);
                TEST_ASSERT(f->dirent_cluster >= 2, "the file's recorded place is still set");
                TEST_ASSERT_EQ(n->ops->replace(n, FAT32_ATTR_HIDDEN), -1, what[shape]);
                fx_cold(&fx);
                TEST_ASSERT(fx_holds_hello(n), "and the file keeps its contents");
                TEST_ASSERT_EQ(dir[at + 11], FAT32_ATTR_HIDDEN, "and both entries keep their attributes");
                TEST_ASSERT_EQ(dir[at + 32u + 11], 0, "the copy too");
            }
        }
        fx_close(&fx);
    }
}

/* NtCreateFile through a FAT32 volume mounted at a free letter. */
static NTSTATUS fx_nt_create(char *path, uint32_t len, uint32_t access, uint32_t attrs, uint32_t share,
                             uint32_t disposition, uint32_t options, HANDLE *h, IO_STATUS_BLOCK *iosb)
{
    /* The native call takes the name as UTF-16, as a caller passes it. */
    uint16_t wide[VFS_MAX_NAME];
    int units = nt_utf8_to_wname(path, len, wide, VFS_MAX_NAME);
    UNICODE_STRING us = { .Length = (uint16_t)(units > 0 ? units * 2 : 0),
                          .MaximumLength = (uint16_t)(units > 0 ? units * 2 : 0), .Buffer = wide };
    OBJECT_ATTRIBUTES oa;
    const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)h, access, (uint64_t)&oa, (uint64_t)iosb, 0, attrs, share,
                                        disposition, options, 0, 0 };

    memset(&oa, 0, sizeof(oa));
    oa.Length = sizeof(oa);
    oa.ObjectName = &us;
    return ssdt_dispatch_words(SSDT_NtCreateFile, w);
}

/* End to end through NtCreateFile on a mounted FAT32 volume: an overwrite or
 * supersede of a hidden file without FILE_ATTRIBUTE_HIDDEN is refused with
 * its handle slot untouched, the contents kept and no share reservation left;
 * with it, the file is overwritten and the handle's granted access holds no
 * attribute bits. Then directory delete-on-close removes only an empty one. */
static void test_fat32_native_replace_and_dir_delete(void)
{
    static struct vfs_fs_driver drv;
    static char fpath[] = "?:\\h.txt";
    static char epath[] = "?:\\EMPTY";
    static char upath[] = "?:\\FULL";
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;
    IO_STATUS_BLOCK iosb;
    HANDLE h;
    char letter = 0, c;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    n = fx_populated(&fx, &root, "h.txt", FAT32_ATTR_HIDDEN);
    TEST_ASSERT(n != NULL, "a populated hidden file");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "EMPTY"), 0, "an empty directory");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "FULL"), 0, "and a second one");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "FULL"), "a.txt"), 0,
                   "with a file in it");
    if (!n) {
        fx_close(&fx);
        return;
    }
    drv.name = "test-fat32-s44";
    drv.ops = &fat32_dir_ops;
    drv.priv_data = (void *)0;
    for (c = 'Z'; c > 'C' && !letter; c--)
        if (vfs_mount(c, &drv, &root.node) == 0)
            letter = c;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        fx_close(&fx);
        return;
    }
    fpath[0] = epath[0] = upath[0] = letter;
    {
        static const uint32_t disp[] = { FILE_OVERWRITE, FILE_OVERWRITE_IF, FILE_SUPERSEDE };
        uint32_t i;

        for (i = 0; i < 3; i++) {
            h = 0;
            TEST_ASSERT_EQ((uint64_t)fx_nt_create(fpath, 8, GENERIC_WRITE, 0, 0, disp[i], 0, &h, &iosb),
                           (uint64_t)STATUS_ACCESS_DENIED,
                           "a replacing open that does not ask for hidden is refused");
            TEST_ASSERT(h == 0, "and makes no handle");
        }
        TEST_ASSERT(fx_holds_hello(n), "the file keeps its contents");
        h = 0;
        TEST_ASSERT_EQ((uint64_t)fx_nt_create(fpath, 8, GENERIC_READ, 0, 0, FILE_OPEN, 0, &h, &iosb),
                       (uint64_t)STATUS_SUCCESS, "and a share-nothing open finds no reservation left");
        if (h)
            NtClose(&task_current()->handle_table, h);
        h = 0;
        TEST_ASSERT_EQ((uint64_t)fx_nt_create(fpath, 8, GENERIC_WRITE, FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE,
                                              0, FILE_OVERWRITE, 0, &h, &iosb),
                       (uint64_t)STATUS_SUCCESS, "an overwrite that asks for hidden succeeds");
        TEST_ASSERT_EQ(iosb.Information, (uint64_t)FILE_OVERWRITTEN, "and says so");
        if (h) {
            HANDLE_TABLE_ENTRY *e = ObpLookupHandle(&task_current()->handle_table, h);

            TEST_ASSERT(e && !(e->granted_access & (VFS_O_NTATTRS | VFS_O_ATTR_MASK)),
                        "with no attribute bits in the handle's granted access");
            NtClose(&task_current()->handle_table, h);
        }
        TEST_ASSERT(n->size == 0, "the file is empty");
        TEST_ASSERT_EQ(fx_attr_of(&fx, "h.txt"), (uint8_t)(FAT32_ATTR_HIDDEN | FAT32_ATTR_ARCHIVE),
                       "and still hidden");
    }
    h = 0;
    TEST_ASSERT_EQ((uint64_t)fx_nt_create(epath, 8, DELETE, 0, 7, FILE_OPEN,
                                          FILE_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE, &h, &iosb),
                   (uint64_t)STATUS_SUCCESS, "the empty directory opens with delete-on-close");
    if (h)
        TEST_ASSERT_EQ(NtClose(&task_current()->handle_table, h), 0, "and its close succeeds");
    TEST_ASSERT_EQ(fx_attr_of(&fx, "EMPTY"), 0xFF, "and removes it");
    h = 0;
    TEST_ASSERT_EQ((uint64_t)fx_nt_create(upath, 7, DELETE, 0, 7, FILE_OPEN,
                                          FILE_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE, &h, &iosb),
                   (uint64_t)STATUS_SUCCESS, "the nonempty directory opens with delete-on-close");
    if (h)
        (void)NtClose(&task_current()->handle_table, h);
    TEST_ASSERT(fx_attr_of(&fx, "FULL") != 0xFF, "and stays after its close");
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* ---- Names in every script through the native calls (native API section 48) ---- */

/* UTF-8 spellings, kept as escapes so the source stays ASCII. */
#define U48_PRIVET     "\xd0\x9f\xd1\x80\xd0\xb8\xd0\xb2\xd0\xb5\xd1\x82"   /* Privet, mixed case */
#define U48_PRIVET_UP  "\xd0\x9f\xd0\xa0\xd0\x98\xd0\x92\xd0\x95\xd0\xa2"   /* PRIVET, upper case */
#define U48_ZW         "\xe4\xb8\xad\xe6\x96\x87"                           /* two Chinese characters */
#define U48_ZW10       U48_ZW U48_ZW U48_ZW U48_ZW U48_ZW
#define U48_ZW30       U48_ZW10 U48_ZW10 U48_ZW10                           /* 30 characters, 90 bytes */
#define U48_EMOJI      "\xf0\x9f\x98\x80"                                   /* U+1F600, a surrogate pair */

/* "X:" followed by rest, into out[VFS_MAX_PATH]; returns the length in bytes. */
static uint32_t fx_upath(char *out, char letter, const char *rest)
{
    uint32_t n = 2;

    out[0] = letter;
    out[1] = ':';
    while (*rest && n + 1 < VFS_MAX_PATH)
        out[n++] = *rest++;
    out[n] = '\0';
    return n;
}

/* An OBJECT_ATTRIBUTES naming path as UTF-16, as a caller passes it. */
static void fx_uoa(OBJECT_ATTRIBUTES *oa, UNICODE_STRING *us, uint16_t *w, const char *path)
{
    uint32_t len;
    int units;

    for (len = 0; path[len]; len++)
        ;
    units = nt_utf8_to_wname(path, len, w, VFS_MAX_NAME);
    us->Length = us->MaximumLength = (uint16_t)(units > 0 ? units * 2 : 0);
    us->_pad = 0;
    us->Buffer = w;
    memset(oa, 0, sizeof(*oa));
    oa->Length = sizeof(*oa);
    oa->ObjectName = us;
}

/* A directory of the fixture opened for listing, or 0. */
static HANDLE fx_udir(char letter, const char *rest)
{
    char path[VFS_MAX_PATH];
    IO_STATUS_BLOCK iosb;
    HANDLE h = 0;
    uint32_t n = fx_upath(path, letter, rest);

    if (fx_nt_create(path, n, GENERIC_READ, 0, 7, FILE_OPEN, FILE_DIRECTORY_FILE, &h, &iosb) != STATUS_SUCCESS)
        return 0;
    return h;
}

/* One FileBothDirectoryInformation entry of dh under the expression expr
 * (units, units_n long); the record goes to buf. */
static NTSTATUS fx_uquery(HANDLE dh, const uint16_t *expr, uint32_t units_n, int restart, uint8_t *buf, uint32_t cap)
{
    UNICODE_STRING us = { .Length = (uint16_t)(units_n * 2), .MaximumLength = (uint16_t)(units_n * 2),
                          .Buffer = (uint16_t *)(uintptr_t)expr };
    IO_STATUS_BLOCK iosb;
    const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)dh, 0, 0, 0, (uint64_t)&iosb, (uint64_t)buf, cap,
                                        FileBothDirectoryInformation, 1, expr ? (uint64_t)&us : 0,
                                        (uint64_t)restart };

    return ssdt_dispatch_words(SSDT_NtQueryDirectoryFile, w);
}

/* Whether the record's FileName is the UTF-8 name s. */
static int fx_uname_is(const uint16_t *units, uint32_t bytes, const char *s)
{
    uint16_t want[VFS_MAX_NAME];
    uint32_t len, i;
    int n;

    for (len = 0; s[len]; len++)
        ;
    n = nt_utf8_to_wname(s, len, want, VFS_MAX_NAME);
    if (n < 0 || (uint32_t)n * 2 != bytes)
        return 0;
    for (i = 0; i < (uint32_t)n; i++)
        if (units[i] != want[i])
            return 0;
    return 1;
}

/* An 8.3 name and a label are decoded field by field in the OEM code page:
 * under UTF-8 a two-byte character stays one character, under 437 each byte
 * is its own, and a byte UTF-8 cannot read is one U+FFFD. */
static void test_fat32_oem_fields_decode_whole(void)
{
    static const uint8_t raw[11] = { 'C', 'A', 'F', 0xC3, 0xA9, ' ', ' ', ' ', 'T', 'X', 'T' };
    static const uint8_t bad[11] = { 'A', 0xFF, ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' };
    static char out[FAT32_SFN_STR];

    fat32_short_name_to_str_cp(raw, NLS_CP_UTF8, 0, out);
    TEST_ASSERT(memcmp(out, "CAF\xc3\xa9.TXT", 10) == 0, "a UTF-8 alias keeps its two-byte character, as stored");
    fat32_short_name_to_str_cp(raw, NLS_CP_UTF8, 1, out);
    TEST_ASSERT(memcmp(out, "caf\xc3\xa9.txt", 10) == 0, "and the listing spelling lowers only ASCII");
    fat32_short_name_to_str_cp(raw, NLS_CP_437, 0, out);
    TEST_ASSERT(memcmp(out, "CAF\xe2\x94\x9c\xe2\x8c\x90.TXT", 14) == 0,
                "under 437 each byte is its own character");
    fat32_short_name_to_str_cp(bad, NLS_CP_UTF8, 0, out);
    TEST_ASSERT(memcmp(out, "A\xef\xbf\xbd", 5) == 0, "a byte UTF-8 cannot read is one U+FFFD");
    fat32_label_to_str_cp("CAF\xc3\xa9", NLS_CP_UTF8, out);
    TEST_ASSERT(memcmp(out, "CAF\xc3\xa9", 6) == 0, "a UTF-8 label keeps its character");
}

/* A rename names an open file by its new name at once, the new name is found
 * and the old one is not. Everything is in a folder this test's exclusive
 * create made. (A hash-indexed folder needs 65 entries, more than C:'s 128
 * inodes leave; the IXFS core roadmap owns both.) */
static void test_ixfs_rename_names_open_file(void)
{
    static char dir[] = "C:\\Impossible\\S48Ren";
    static char p_old[] = "C:\\Impossible\\S48Ren\\f01";
    static char p_new[] = "C:\\Impossible\\S48Ren\\g01";
    static char path[48];
    static FILE_NAME_INFORMATION ni;
    IO_STATUS_BLOCK iosb;
    HANDLE dh = 0, h = 0;
    struct vfs_node *n;
    uint32_t k, made = 0;
    NTSTATUS cst = fx_nt_create(dir, sizeof(dir) - 1, GENERIC_READ | DELETE, 0, 7, FILE_CREATE,
                                FILE_DIRECTORY_FILE, &dh, &iosb);

    if (cst == STATUS_OBJECT_NAME_COLLISION) {
        TEST_SKIP("a folder of the fixture's name exists on C:");
        return;
    }
    TEST_ASSERT_EQ((uint64_t)cst, (uint64_t)STATUS_SUCCESS, "a folder is created on C:");
    if (cst != STATUS_SUCCESS || !dh)
        return;
    NtClose(&task_current()->handle_table, dh);
    for (k = 0; k < 3; k++) {
        memcpy(path, dir, sizeof(dir) - 1);
        path[sizeof(dir) - 1] = '\\';
        path[sizeof(dir)] = 'f';
        path[sizeof(dir) + 1] = (char)('0' + k / 10);
        path[sizeof(dir) + 2] = (char)('0' + k % 10);
        path[sizeof(dir) + 3] = '\0';
        if (vfs_create(path, VFS_FILE) == 0)
            made++;
    }
    TEST_ASSERT_EQ((uint64_t)made, 3ull, "and holds three files");
    TEST_ASSERT_EQ((uint64_t)fx_nt_create(p_old, sizeof(p_old) - 1, GENERIC_READ | DELETE, 0, 7, FILE_OPEN, 0, &h,
                                          &iosb),
                   (uint64_t)STATUS_SUCCESS, "one is opened");
    if (h) {
        /* A rename target is one entry: a separator or ".." is refused by
         * the native call, a reserved character by IXFS itself, and the
         * file keeps its name. */
        static FILE_RENAME_INFORMATION ri;
        static const char *const bad[5] = { "x\\y", "..", "a?b", "a:b", "a\037b" };
        uint32_t b, q;

        for (b = 0; b < 10; b++) {
            memset(&ri, 0, sizeof(ri));
            ri.ReplaceIfExists = (uint8_t)(b & 1u);
            for (q = 0; bad[b / 2u][q]; q++)
                ri.FileName[q] = (uint16_t)(uint8_t)bad[b / 2u][q];
            ri.FileNameLength = q * 2u;
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtSetInformationFile, (uint64_t)h, (uint64_t)&iosb,
                                                   (uint64_t)&ri, sizeof(ri), FileRenameInformation, 0),
                           (uint64_t)STATUS_OBJECT_NAME_INVALID,
                           "a rename to a path, a dot name or a reserved character is an invalid name");
        }
        memset(&ni, 0, sizeof(ni));
        (void)ssdt_dispatch(SSDT_NtQueryInformationFile, (uint64_t)h, (uint64_t)&iosb, (uint64_t)&ni, sizeof(ni),
                            FileNameInformation, 0);
        TEST_ASSERT(fx_uname_is(ni.FileName, ni.FileNameLength, "f01"), "and the file keeps its name");
    }
    TEST_ASSERT_EQ((uint64_t)vfs_rename(p_old, p_new), 0ull, "and renamed while open");
    memset(&ni, 0, sizeof(ni));
    if (h)
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryInformationFile, (uint64_t)h, (uint64_t)&iosb,
                                               (uint64_t)&ni, sizeof(ni), FileNameInformation, 0),
                       (uint64_t)STATUS_SUCCESS, "its handle's name is read");
    TEST_ASSERT(fx_uname_is(ni.FileName, ni.FileNameLength, "g01"), "and is the new name");
    n = vfs_open(p_new, VFS_O_READ);
    TEST_ASSERT(n != (struct vfs_node *)0, "the new name is found");
    if (n)
        vfs_close(n);
    n = vfs_open(p_old, VFS_O_READ);
    TEST_ASSERT(n == (struct vfs_node *)0, "the old one is not");
    if (n)
        vfs_close(n);
    if (h)
        NtClose(&task_current()->handle_table, h);
    h = 0;
    TEST_ASSERT_EQ((uint64_t)fx_nt_create(p_new, sizeof(p_new) - 1, DELETE, 0, 7, FILE_OPEN, FILE_DELETE_ON_CLOSE,
                                          &h, &iosb),
                   (uint64_t)STATUS_SUCCESS, "the renamed file is opened to be deleted");
    if (h)
        NtClose(&task_current()->handle_table, h);
    n = vfs_open(p_new, VFS_O_READ);
    TEST_ASSERT(n == (struct vfs_node *)0, "and is gone once closed");
    if (n)
        vfs_close(n);
    for (k = 0; k < 3; k++) {
        memcpy(path, dir, sizeof(dir) - 1);
        path[sizeof(dir) - 1] = '\\';
        path[sizeof(dir)] = 'f';
        path[sizeof(dir) + 1] = (char)('0' + k / 10);
        path[sizeof(dir) + 2] = (char)('0' + k % 10);
        path[sizeof(dir) + 3] = '\0';
        (void)vfs_unlink(path);
    }
    dh = 0;
    TEST_ASSERT_EQ((uint64_t)fx_nt_create(dir, sizeof(dir) - 1, DELETE, 0, 7, FILE_OPEN,
                                          FILE_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE, &dh, &iosb),
                   (uint64_t)STATUS_SUCCESS, "the emptied folder is opened to be deleted");
    if (dh)
        NtClose(&task_current()->handle_table, dh);
    n = vfs_open(dir, VFS_O_READ);
    TEST_ASSERT(n == (struct vfs_node *)0, "and the folder is gone");
    if (n)
        vfs_close(n);
}

/* A case-insensitive lookup on C: (IXFS) leaves the file's own spelling: a
 * second open in another case does not rename what the first handle reads. */
static void test_ixfs_lookup_keeps_spelling(void)
{
    static char p1[] = "C:\\Impossible\\S48Mixed.txt";
    static char p2[] = "C:\\Impossible\\s48mixed.TXT";
    static FILE_NAME_INFORMATION ni;
    IO_STATUS_BLOCK iosb;
    HANDLE h1 = 0, h2 = 0;

    NTSTATUS cst = fx_nt_create(p1, sizeof(p1) - 1, GENERIC_READ | GENERIC_WRITE | DELETE, 0, 7, FILE_CREATE, 0,
                                &h1, &iosb);

    /* C: is the system volume: nothing is touched unless this create made it,
     * and the create is exclusive, so a file of this name stays someone's. */
    if (cst == STATUS_OBJECT_NAME_COLLISION) {
        TEST_SKIP("a file of the fixture's name exists on C:");
        return;
    }
    TEST_ASSERT_EQ((uint64_t)cst, (uint64_t)STATUS_SUCCESS, "a mixed-case file is created on C:");
    if (cst != STATUS_SUCCESS || !h1)
        return;
    TEST_ASSERT_EQ((uint64_t)fx_nt_create(p2, sizeof(p2) - 1, GENERIC_READ, 0, 7, FILE_OPEN, 0, &h2, &iosb),
                   (uint64_t)STATUS_SUCCESS, "and opens in another case");
    memset(&ni, 0, sizeof(ni));
    if (h1)
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryInformationFile, (uint64_t)h1, (uint64_t)&iosb,
                                               (uint64_t)&ni, sizeof(ni), FileNameInformation, 0),
                       (uint64_t)STATUS_SUCCESS, "the first handle's name is read");
    TEST_ASSERT(fx_uname_is(ni.FileName, ni.FileNameLength, "S48Mixed.txt"),
                "and is still the file's own spelling");
    if (h2)
        NtClose(&task_current()->handle_table, h2);
    NtClose(&task_current()->handle_table, h1);
    (void)vfs_unlink(p1);
}

/* Names in Cyrillic, Chinese and an emoji through the native calls on a FAT32
 * volume: a create opened again in the other case, the stored 8.3 alias in the
 * listing and matched as a name, a path past 259 bytes, a rename whose new
 * path would pass the native limit refused, a rename to an emoji, the volume
 * label decoded from the OEM page, and the current directory set and read
 * back in Cyrillic. */
static void test_fat32_native_unicode_names(void)
{
    static struct vfs_fs_driver drv;
    static uint8_t qb[1024];
    static char path[VFS_MAX_PATH];
    static uint16_t w[VFS_MAX_NAME];
    struct fx_volume fx;
    struct fat32_file root;
    IO_STATUS_BLOCK iosb;
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING us;
    FILE_BOTH_DIR_INFORMATION *bi = (FILE_BOTH_DIR_INFORMATION *)qb;
    HANDLE h, dh;
    uint32_t n;
    char letter = 0, c;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_root_dir(&fx, &root);
    drv.name = "test-fat32-s48";
    drv.ops = &fat32_dir_ops;
    drv.priv_data = (void *)0;
    for (c = 'Z'; c > 'C' && !letter; c--)
        if (vfs_mount(c, &drv, &root.node) == 0)
            letter = c;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        fx_close(&fx);
        return;
    }

    /* A Cyrillic name is created, and opens again in upper case. */
    n = fx_upath(path, letter, "\\" U48_PRIVET ".txt");
    h = 0;
    TEST_ASSERT_EQ((uint64_t)fx_nt_create(path, n, GENERIC_WRITE, 0, 0, FILE_CREATE, 0, &h, &iosb),
                   (uint64_t)STATUS_SUCCESS, "a Cyrillic name is created");
    if (h)
        NtClose(&task_current()->handle_table, h);
    n = fx_upath(path, letter, "\\" U48_PRIVET_UP ".TXT");
    h = 0;
    TEST_ASSERT_EQ((uint64_t)fx_nt_create(path, n, GENERIC_READ, 0, 7, FILE_OPEN, 0, &h, &iosb),
                   (uint64_t)STATUS_SUCCESS, "and opens in upper case");
    if (h)
        NtClose(&task_current()->handle_table, h);

    /* The listing gives the long name and the stored alias; the alias alone
     * finds the same entry, once. */
    {
        static const uint16_t pe[] = { 0x041F, '*' };
        uint16_t alias[12];
        uint32_t alias_n = 0, i;

        dh = fx_udir(letter, "\\");
        TEST_ASSERT(dh != 0, "the root opens as a directory");
        TEST_ASSERT_EQ((uint64_t)fx_uquery(dh, pe, 2, 1, qb, sizeof(qb)), (uint64_t)STATUS_SUCCESS,
                       "a Cyrillic expression lists the file");
        TEST_ASSERT(fx_uname_is(bi->FileName, bi->FileNameLength, U48_PRIVET ".txt"),
                    "with its long name in UTF-16");
        TEST_ASSERT(bi->ShortNameLength >= 2 && bi->ShortNameLength <= 24 && !(bi->ShortNameLength & 1),
                    "and an 8.3 alias");
        alias_n = bi->ShortNameLength / 2u;
        for (i = 0; i < alias_n && i < 12; i++)
            alias[i] = bi->ShortName[i];
        for (i = 0; i < alias_n; i++)
            TEST_ASSERT(alias[i] < 0x80, "the alias of a name no OEM page spells is ASCII");
        if (dh)
            NtClose(&task_current()->handle_table, dh);

        dh = fx_udir(letter, "\\");
        TEST_ASSERT_EQ((uint64_t)fx_uquery(dh, alias, alias_n, 1, qb, sizeof(qb)), (uint64_t)STATUS_SUCCESS,
                       "the alias as an exact expression finds the entry");
        TEST_ASSERT(fx_uname_is(bi->FileName, bi->FileNameLength, U48_PRIVET ".txt"),
                    "and reports its long name");
        TEST_ASSERT_EQ((uint64_t)fx_uquery(dh, alias, alias_n, 0, qb, sizeof(qb)), (uint64_t)STATUS_NO_MORE_FILES,
                       "once");
        if (dh)
            NtClose(&task_current()->handle_table, dh);

        /* An expression both names match lists the entry once. */
        {
            static const uint16_t star_txt[] = { '*', '.', 'T', 'X', 'T' };
            uint32_t seen = 0;
            NTSTATUS st;

            dh = fx_udir(letter, "\\");
            for (st = fx_uquery(dh, star_txt, 5, 1, qb, sizeof(qb)); st == STATUS_SUCCESS;
                 st = fx_uquery(dh, star_txt, 5, 0, qb, sizeof(qb)))
                seen++;
            TEST_ASSERT_EQ(seen, 1u, "*.TXT matches the long name and the alias, and lists the entry once");
            TEST_ASSERT_EQ((uint64_t)st, (uint64_t)STATUS_NO_MORE_FILES, "then ends");
            if (dh)
                NtClose(&task_current()->handle_table, dh);
        }
    }

    /* The legacy class 0: a buffer too small for the UTF-8 name and its
     * terminator is an overflow, and the retry lists the same entry. */
    {
        static const uint16_t pe[] = { 0x041F, '*' };
        UNICODE_STRING es = { .Length = 4, .MaximumLength = 4, .Buffer = (uint16_t *)(uintptr_t)pe };
        static const char want[] = U48_PRIVET ".txt";
        uint64_t w0[SSDT_ARGC_MAX] = { 0, 0, 0, 0, (uint64_t)&iosb, (uint64_t)qb, 8, 0, 1, (uint64_t)&es, 1 };

        dh = fx_udir(letter, "\\");
        w0[0] = (uint64_t)dh;
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtQueryDirectoryFile, w0), (uint64_t)STATUS_BUFFER_OVERFLOW,
                       "class 0 into 8 bytes is an overflow, not a cut name");
        w0[6] = sizeof(want);
        w0[10] = 0;
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtQueryDirectoryFile, w0), (uint64_t)STATUS_SUCCESS,
                       "and the retry with room");
        TEST_ASSERT(memcmp(qb, want, sizeof(want)) == 0, "lists the same entry, whole and terminated");
        if (dh)
            NtClose(&task_current()->handle_table, dh);
    }

    /* A path past 259 bytes: three Chinese directories and a file. */
    {
        static const char *dirs[] = { "\\" U48_ZW30, "\\" U48_ZW30 "\\" U48_ZW30,
                                      "\\" U48_ZW30 "\\" U48_ZW30 "\\" U48_ZW30 };
        static const char deep[] = "\\" U48_ZW30 "\\" U48_ZW30 "\\" U48_ZW30 "\\a.txt";
        uint8_t fbi[64];
        uint32_t i;

        for (i = 0; i < 3; i++) {
            n = fx_upath(path, letter, dirs[i]);
            h = 0;
            TEST_ASSERT_EQ((uint64_t)fx_nt_create(path, n, GENERIC_READ, 0, 7, FILE_CREATE, FILE_DIRECTORY_FILE,
                                                  &h, &iosb),
                           (uint64_t)STATUS_SUCCESS, "a Chinese directory is created");
            if (h)
                NtClose(&task_current()->handle_table, h);
        }
        n = fx_upath(path, letter, deep);
        TEST_ASSERT(n > 259u, "the file's path is past 259 bytes");
        h = 0;
        TEST_ASSERT_EQ((uint64_t)fx_nt_create(path, n, GENERIC_WRITE, 0, 0, FILE_CREATE, 0, &h, &iosb),
                       (uint64_t)STATUS_SUCCESS, "a file is created at that path");
        if (h)
            NtClose(&task_current()->handle_table, h);
        fx_uoa(&oa, &us, w, path);
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryAttributesFile, (uint64_t)&oa, (uint64_t)fbi, 0, 0, 0, 0),
                       (uint64_t)STATUS_SUCCESS, "its attributes are read by name");

        /* Write access alone renames nothing: the DELETE right does. */
        h = 0;
        TEST_ASSERT_EQ((uint64_t)fx_nt_create(path, n, GENERIC_WRITE, 0, 7, FILE_OPEN, 0, &h, &iosb),
                       (uint64_t)STATUS_SUCCESS, "the file opens for writing");
        if (h) {
            static FILE_RENAME_INFORMATION wri;
            memset(&wri, 0, sizeof(wri));
            wri.FileName[0] = 'b';
            wri.FileNameLength = 2;
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtSetInformationFile, (uint64_t)h, (uint64_t)&iosb,
                                                   (uint64_t)&wri, sizeof(wri), FileRenameInformation, 0),
                           (uint64_t)STATUS_ACCESS_DENIED, "a write handle cannot rename it");
            NtClose(&task_current()->handle_table, h);
        }

        /* A rename whose new path would pass the native limit is refused, and
         * the file keeps its name. The handle holds DELETE alone, as a rename
         * on Windows needs. */
        h = 0;
        TEST_ASSERT_EQ((uint64_t)fx_nt_create(path, n, DELETE, 0, 7, FILE_OPEN, 0, &h, &iosb),
                       (uint64_t)STATUS_SUCCESS, "the file opens with DELETE for a rename");
        if (h) {
            static FILE_RENAME_INFORMATION ri;
            static const char longname[] = U48_ZW30 U48_ZW30 U48_ZW10 U48_ZW10;
            FILE_NAME_INFORMATION ni;
            int units;

            memset(&ri, 0, sizeof(ri));
            units = nt_utf8_to_wname(longname, sizeof(longname) - 1, ri.FileName, 260);
            ri.FileNameLength = (uint32_t)(units > 0 ? units * 2 : 0);
            TEST_ASSERT(units == 80, "an 80-character name, 240 bytes: a valid component");
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtSetInformationFile, (uint64_t)h, (uint64_t)&iosb,
                                                   (uint64_t)&ri, sizeof(ri), FileRenameInformation, 0),
                           (uint64_t)STATUS_NAME_TOO_LONG, "is refused where the new path would pass 511 bytes");
            fx_uoa(&oa, &us, w, path);
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryAttributesFile, (uint64_t)&oa, (uint64_t)fbi,
                                                   0, 0, 0, 0),
                           (uint64_t)STATUS_SUCCESS, "and the old name still opens");

            memset(&ri, 0, sizeof(ri));
            units = nt_utf8_to_wname(U48_EMOJI ".txt", 8, ri.FileName, 260);
            ri.FileNameLength = (uint32_t)(units > 0 ? units * 2 : 0);
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtSetInformationFile, (uint64_t)h, (uint64_t)&iosb,
                                                   (uint64_t)&ri, sizeof(ri), FileRenameInformation, 0),
                           (uint64_t)STATUS_SUCCESS, "a rename to an emoji name succeeds");
            memset(&ni, 0, sizeof(ni));
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryInformationFile, (uint64_t)h, (uint64_t)&iosb,
                                                   (uint64_t)&ni, sizeof(ni), FileNameInformation, 0),
                           (uint64_t)STATUS_SUCCESS, "the handle's name is read");
            TEST_ASSERT(fx_uname_is(ni.FileName, ni.FileNameLength, U48_EMOJI ".txt"),
                        "and is the new name, the emoji as a surrogate pair");
            {
                /* Room for one unit: no half of the emoji's pair is returned,
                 * and the overflow still names the whole length. */
                static uint8_t nb[6];
                memset(nb, 0xEE, sizeof(nb));
                TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryInformationFile, (uint64_t)h,
                                                       (uint64_t)&iosb, (uint64_t)nb, sizeof(nb),
                                                       FileNameInformation, 0),
                               (uint64_t)STATUS_BUFFER_OVERFLOW, "a name query with room for one unit overflows");
                TEST_ASSERT(iosb.Information == 4u && *(uint32_t *)nb == ni.FileNameLength &&
                                nb[4] == 0xEE && nb[5] == 0xEE,
                            "and returns no unpaired high surrogate");
            }
            NtClose(&task_current()->handle_table, h);
        }
        {
            /* A record one unit short of the emoji name is an overflow that
             * keeps the entry; the retry, with no restart, returns it whole. */
            static uint8_t rb[FILE_BOTH_DIR_INFO_FIXED_SIZE + 64];
            static uint16_t ex[16];
            FILE_BOTH_DIR_INFORMATION *bi = (FILE_BOTH_DIR_INFORMATION *)rb;
            int eu = nt_utf8_to_wname(U48_EMOJI ".txt", 8, ex, 16);
            HANDLE zd = fx_udir(letter, "\\" U48_ZW30 "\\" U48_ZW30 "\\" U48_ZW30);

            TEST_ASSERT(zd != 0 && eu == 6, "the emoji's directory opens for a listing");
            if (zd) {
                TEST_ASSERT_EQ((uint64_t)fx_uquery(zd, ex, (uint32_t)eu, 1, rb,
                                                   FILE_BOTH_DIR_INFO_FIXED_SIZE + 2u * (uint32_t)eu - 2u),
                               (uint64_t)STATUS_BUFFER_OVERFLOW, "a record one unit short overflows");
                TEST_ASSERT_EQ((uint64_t)fx_uquery(zd, ex, (uint32_t)eu, 0, rb, sizeof(rb)),
                               (uint64_t)STATUS_SUCCESS, "the retry without a restart finds the entry");
                TEST_ASSERT(fx_uname_is(bi->FileName, bi->FileNameLength, U48_EMOJI ".txt"),
                            "whole, the pair together");
                NtClose(&task_current()->handle_table, zd);
            }
        }
        n = fx_upath(path, letter, "\\" U48_ZW30 "\\" U48_ZW30 "\\" U48_ZW30 "\\" U48_EMOJI ".txt");
        fx_uoa(&oa, &us, w, path);
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtDeleteFile, (uint64_t)&oa, 0, 0, 0, 0, 0),
                       (uint64_t)STATUS_SUCCESS, "the renamed file is deleted by its new name");
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryAttributesFile, (uint64_t)&oa, (uint64_t)fbi, 0, 0, 0, 0),
                       (uint64_t)STATUS_OBJECT_NAME_NOT_FOUND, "and is gone");
    }

    /* The volume label: an OEM byte past ASCII is decoded, and a buffer too
     * small for the whole label is an overflow that says how much it needs. */
    {
        static uint8_t vb[sizeof(FILE_FS_VOLUME_INFORMATION)];
        FILE_FS_VOLUME_INFORMATION *vi = (FILE_FS_VOLUME_INFORMATION *)vb;
        const uint32_t hdr = (uint32_t)__builtin_offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel);
        uint8_t oem = 0x82;
        uint16_t accent = 0;
        char saved[12];
        int saved_read = fx.vol->label_read;

        memcpy(saved, fx.vol->label, sizeof(saved));
        memcpy(fx.vol->label, "CAF\x82", 5);
        fx.vol->label_read = 1;   /* the label as read: no root entry replaces it */
        (void)nls_cp_to_utf16(NLS_CP_OEMCP, &oem, 1, &accent, 1, NLS_CP_REPLACE);
        dh = fx_udir(letter, "\\");
        memset(vb, 0, sizeof(vb));
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryVolumeInformationFile, (uint64_t)dh, (uint64_t)&iosb,
                                               (uint64_t)vb, sizeof(vb), FileFsVolumeInformation, 0),
                       (uint64_t)STATUS_SUCCESS, "the volume label is read");
        TEST_ASSERT_EQ(vi->VolumeLabelLength, 8u, "four characters, eight bytes");
        TEST_ASSERT(vi->VolumeLabel[0] == 'C' && vi->VolumeLabel[2] == 'F' && vi->VolumeLabel[3] == accent &&
                    accent > 0x7F, "the OEM byte decoded to its character");
        TEST_ASSERT_EQ(iosb.Information, (uint64_t)(hdr + 8u), "the reply is the header and the label");
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryVolumeInformationFile, (uint64_t)dh, (uint64_t)&iosb,
                                               (uint64_t)vb, hdr + 6u, FileFsVolumeInformation, 0),
                       (uint64_t)STATUS_BUFFER_OVERFLOW, "a buffer one character short is an overflow");
        TEST_ASSERT_EQ(iosb.Information, (uint64_t)(hdr + 6u), "that wrote what fit, as FAT on Windows does");
        TEST_ASSERT_EQ(vi->VolumeLabelLength, 8u, "and names the whole label's length");
        {
            /* The volume's root is named "\\", not the driver's "A:\\". */
            static FILE_NAME_INFORMATION rn;
            memset(&rn, 0, sizeof(rn));
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryInformationFile, (uint64_t)dh, (uint64_t)&iosb,
                                                   (uint64_t)&rn, sizeof(rn), FileNameInformation, 0),
                           (uint64_t)STATUS_SUCCESS, "the root's name is read");
            TEST_ASSERT(rn.FileNameLength == 2u && rn.FileName[0] == '\\', "and is the volume root, \\");
        }
        {
            /* A root is a directory to every metadata query, by handle and by path. */
            static FILE_BASIC_INFORMATION rb;
            uint8_t rq[64];
            char rp[4] = { letter, ':', '\\', '\0' };

            memset(&rb, 0, sizeof(rb));
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryInformationFile, (uint64_t)dh, (uint64_t)&iosb,
                                                   (uint64_t)&rb, sizeof(rb), FileBasicInformation, 0),
                           (uint64_t)STATUS_SUCCESS, "the root's basic facts are read");
            TEST_ASSERT(rb.FileAttributes & FILE_ATTRIBUTE_DIRECTORY, "and name a directory");
            fx_uoa(&oa, &us, w, rp);
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryAttributesFile, (uint64_t)&oa, (uint64_t)rq,
                                                   0, 0, 0, 0),
                           (uint64_t)STATUS_SUCCESS, "the root is found by its path");
            TEST_ASSERT(((FILE_BASIC_INFORMATION *)rq)->FileAttributes & FILE_ATTRIBUTE_DIRECTORY,
                        "as a directory");
        }
        if (dh)
            NtClose(&task_current()->handle_table, dh);
        memcpy(fx.vol->label, saved, sizeof(saved));
        fx.vol->label_read = saved_read;
    }

    /* The current directory in Cyrillic: set by the native call, read back as
     * the same UTF-16 (the drive letter and separator ahead of it). */
    {
        struct task *t = task_current();
        static char saved[TASK_CWD_MAX];
        static uint16_t got[TASK_CWD_MAX];
        char drv_var[4] = { '=', letter, ':', '\0' };

        n = fx_upath(path, letter, "\\" U48_PRIVET);
        h = 0;
        TEST_ASSERT_EQ((uint64_t)fx_nt_create(path, n, GENERIC_READ, 0, 7, FILE_CREATE, FILE_DIRECTORY_FILE, &h,
                                              &iosb),
                       (uint64_t)STATUS_SUCCESS, "a Cyrillic directory is created");
        if (h)
            NtClose(&task_current()->handle_table, h);
        task_get_cwd(t, saved, sizeof(saved));
        fx_uoa(&oa, &us, w, path);
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtSetCurrentDirectory, (uint64_t)&us, 0, 0, 0, 0, 0),
                       (uint64_t)STATUS_SUCCESS, "it becomes the current directory");
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryCurrentDirectory, (uint64_t)got, sizeof(got), 0, 0, 0, 0),
                       (uint64_t)STATUS_SUCCESS, "which is read back");
        {
            uint32_t k = 0;
            while (got[k])
                k++;
            TEST_ASSERT(fx_uname_is(got, k * 2u, path), "as the same Cyrillic path");
        }
        {
            /* The setter reads the device prefix as open does: from C: as the
             * current drive, \\??\\X:\\..\\..\\<folder> is X:'s folder, not C:'s. */
            static char dp[VFS_MAX_PATH];
            static char want[VFS_MAX_PATH];
            uint32_t k, wn;

            (void)task_set_cwd(t, "C:\\");
            wn = fx_upath(want, letter, "\\" U48_PRIVET);
            dp[0] = '\\'; dp[1] = '?'; dp[2] = '?'; dp[3] = '\\';
            dp[4] = letter; dp[5] = ':';
            memcpy(dp + 6, "\\..\\..\\" U48_PRIVET, sizeof("\\..\\..\\" U48_PRIVET));
            fx_uoa(&oa, &us, w, dp);
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtSetCurrentDirectory, (uint64_t)&us, 0, 0, 0, 0, 0),
                           (uint64_t)STATUS_SUCCESS, "a device-prefixed folder on the fixture becomes current");
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryCurrentDirectory, (uint64_t)got, sizeof(got),
                                                   0, 0, 0, 0),
                           (uint64_t)STATUS_SUCCESS, "which is read back");
            for (k = 0; got[k]; k++)
                ;
            TEST_ASSERT(fx_uname_is(got, k * 2u, want), "as the fixture's folder, not one on C:");
            (void)wn;
            fx_uoa(&oa, &us, w, path);
            (void)ssdt_dispatch(SSDT_NtSetCurrentDirectory, (uint64_t)&us, 0, 0, 0, 0, 0);
        }
        {
            /* From a Unicode folder back to its parent and to the drive root:
             * a root is a directory too. */
            static char up[8];
            up[0] = '.';
            up[1] = '.';
            up[2] = '\0';
            fx_uoa(&oa, &us, w, up);
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtSetCurrentDirectory, (uint64_t)&us, 0, 0, 0, 0, 0),
                           (uint64_t)STATUS_SUCCESS, "the parent, the drive root, becomes the current directory");
            n = fx_upath(path, letter, "\\");
            fx_uoa(&oa, &us, w, path);
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtSetCurrentDirectory, (uint64_t)&us, 0, 0, 0, 0, 0),
                           (uint64_t)STATUS_SUCCESS, "and so does the drive root by name");
        }
        (void)task_set_cwd(t, saved);
        (void)env_unset(t, drv_var);
    }

    /* An expression only the 8.3 aliases match, longer than the long names it
     * lists: a batch room for two such records holds both, because the long
     * name, not the expression, sets a record's size. */
    {
        static const uint16_t ex[] = { '?', '~', '*', '.', 'T' };
        static uint8_t bb[2u * 112u];
        IO_STATUS_BLOCK bio;
        FILE_BOTH_DIR_INFORMATION *b1 = (FILE_BOTH_DIR_INFORMATION *)bb, *b2;
        UNICODE_STRING eus2 = { .Length = sizeof(ex), .MaximumLength = sizeof(ex), .Buffer = (uint16_t *)ex };
        uint32_t rec = (uint32_t)FILE_BOTH_DIR_INFO_FIXED_SIZE + 6u, cap = ((rec + 7u) & ~7u) + rec;
        uint8_t fbi0[64];
        HANDLE ad;

        n = fx_upath(path, letter, "\\s48al");
        h = 0;
        TEST_ASSERT_EQ((uint64_t)fx_nt_create(path, n, GENERIC_READ, 0, 7, FILE_CREATE, FILE_DIRECTORY_FILE, &h,
                                              &iosb),
                       (uint64_t)STATUS_SUCCESS, "a folder for the alias batch is created");
        if (h)
            NtClose(&task_current()->handle_table, h);
        n = fx_upath(path, letter, "\\s48al\\\xe4\xb8\xad.t");
        h = 0;
        (void)fx_nt_create(path, n, GENERIC_WRITE, 0, 7, FILE_CREATE, 0, &h, &iosb);
        if (h)
            NtClose(&task_current()->handle_table, h);
        n = fx_upath(path, letter, "\\s48al\\\xe6\x96\x87.t");
        h = 0;
        (void)fx_nt_create(path, n, GENERIC_WRITE, 0, 7, FILE_CREATE, 0, &h, &iosb);
        if (h)
            NtClose(&task_current()->handle_table, h);
        ad = fx_udir(letter, "\\s48al");
        TEST_ASSERT(ad != 0 && cap <= sizeof(bb), "the folder opens for a listing");
        if (ad) {
            const uint64_t qw[SSDT_ARGC_MAX] = { (uint64_t)ad, 0, 0, 0, (uint64_t)&bio, (uint64_t)bb, cap,
                                                 FileBothDirectoryInformation, 0, (uint64_t)&eus2, 1 };
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtQueryDirectoryFile, qw), (uint64_t)STATUS_SUCCESS,
                           "an expression only the aliases match lists them");
            TEST_ASSERT(b1->FileNameLength == 6u && b1->ShortNameLength > b1->FileNameLength,
                        "a three-unit long name whose alias is longer");
            TEST_ASSERT(b1->ShortNameLength == 10u && b1->ShortName[0] == '_' && b1->ShortName[1] == '~' &&
                            b1->ShortName[2] == '1' && b1->ShortName[3] == '.' && b1->ShortName[4] == 'T',
                        "the alias stored for it, _~1.T");
            TEST_ASSERT(b1->NextEntryOffset != 0, "and the batch holds the second entry too");
            b2 = (FILE_BOTH_DIR_INFORMATION *)(bb + b1->NextEntryOffset);
            TEST_ASSERT(b1->NextEntryOffset == 0 || (b2->FileNameLength == 6u && b2->NextEntryOffset == 0),
                        "the other three-unit name");
            NtClose(&task_current()->handle_table, ad);
        }
        n = fx_upath(path, letter, "\\s48al\\\xe4\xb8\xad.t");
        fx_uoa(&oa, &us, w, path);
        (void)ssdt_dispatch(SSDT_NtDeleteFile, (uint64_t)&oa, 0, 0, 0, 0, 0);
        n = fx_upath(path, letter, "\\s48al\\\xe6\x96\x87.t");
        fx_uoa(&oa, &us, w, path);
        (void)ssdt_dispatch(SSDT_NtDeleteFile, (uint64_t)&oa, 0, 0, 0, 0, 0);
        n = fx_upath(path, letter, "\\s48al");
        h = 0;
        TEST_ASSERT_EQ((uint64_t)fx_nt_create(path, n, DELETE, 0, 7, FILE_OPEN,
                                              FILE_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE, &h, &iosb),
                       (uint64_t)STATUS_SUCCESS, "the emptied folder opens to be deleted on close");
        if (h)
            NtClose(&task_current()->handle_table, h);
        fx_uoa(&oa, &us, w, path);
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryAttributesFile, (uint64_t)&oa, (uint64_t)fbi0,
                                               0, 0, 0, 0),
                       (uint64_t)STATUS_OBJECT_NAME_NOT_FOUND, "and is gone");
    }

    /* One name names one file in every call: a \\??\\ drive path deletes
     * and queries the file create made, not one under the current
     * directory, and an empty name names nothing. */
    {
        static UNICODE_STRING eus;
        static OBJECT_ATTRIBUTES eoa;
        static char dev[VFS_MAX_PATH];
        uint8_t fbi[64];
        uint32_t k;

        n = fx_upath(path, letter, "\\s48dev.txt");
        h = 0;
        TEST_ASSERT_EQ((uint64_t)fx_nt_create(path, n, GENERIC_WRITE, 0, 7, FILE_CREATE, 0, &h, &iosb),
                       (uint64_t)STATUS_SUCCESS, "a file is created by its drive path");
        if (h)
            NtClose(&task_current()->handle_table, h);
        dev[0] = '\\';
        dev[1] = '?';
        dev[2] = '?';
        dev[3] = '\\';
        for (k = 0; k <= n; k++)
            dev[4 + k] = path[k];
        fx_uoa(&oa, &us, w, dev);
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryAttributesFile, (uint64_t)&oa, (uint64_t)fbi, 0, 0, 0, 0),
                       (uint64_t)STATUS_SUCCESS, "its \\??\\ name is found by the attribute query");
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtDeleteFile, (uint64_t)&oa, 0, 0, 0, 0, 0),
                       (uint64_t)STATUS_SUCCESS, "and deletes the same file");
        fx_uoa(&oa, &us, w, path);
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryAttributesFile, (uint64_t)&oa, (uint64_t)fbi, 0, 0, 0, 0),
                       (uint64_t)STATUS_OBJECT_NAME_NOT_FOUND, "which is gone by its drive path");
        eus.Length = eus.MaximumLength = 0;
        eus.Buffer = w;
        memset(&eoa, 0, sizeof(eoa));
        eoa.Length = sizeof(eoa);
        eoa.ObjectName = &eus;
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtDeleteFile, (uint64_t)&eoa, 0, 0, 0, 0, 0),
                       (uint64_t)STATUS_OBJECT_NAME_NOT_FOUND, "an empty name deletes nothing");
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryAttributesFile, (uint64_t)&eoa, (uint64_t)fbi,
                                               0, 0, 0, 0),
                       (uint64_t)STATUS_OBJECT_NAME_NOT_FOUND, "and names nothing to a query");
        fx_uoa(&eoa, &eus, w, "s48dev.txt");
        eoa.RootDirectory = (HANDLE)(uintptr_t)4;
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryAttributesFile, (uint64_t)&eoa, (uint64_t)fbi,
                                               0, 0, 0, 0),
                       (uint64_t)STATUS_NOT_SUPPORTED, "a name relative to a directory handle is refused, not read "
                                                       "against the current directory");
    }

    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* One volume class of the handle into a buffer of cap bytes. */
static NTSTATUS fx_volq(HANDLE h, void *buf, uint32_t cap, uint32_t cls, IO_STATUS_BLOCK *iosb)
{
    return (NTSTATUS)ssdt_dispatch(SSDT_NtQueryVolumeInformationFile, (uint64_t)h, (uint64_t)iosb, (uint64_t)buf,
                                   cap, cls, 0);
}

/* What a FAT32 volume says of itself through the native call: its serial from
 * BS_VolID, the label in its root (over BS_VolLab, an LFN entry before it not
 * read as one), its data clusters and the free ones counted from the FAT,
 * "FAT32" with the flags FAT has, and no creation time or object IDs. A short
 * buffer is a length mismatch with nothing written; a cut label or name is an
 * overflow with what fit written, as the FAT driver of Windows replies. */
static void test_fat32_native_volume_facts(void)
{
    static struct vfs_fs_driver drv;
    static uint8_t vb[128];
    struct fx_volume fx;
    struct fat32_file root;
    IO_STATUS_BLOCK iosb;
    FILE_FS_VOLUME_INFORMATION *vi = (FILE_FS_VOLUME_INFORMATION *)vb;
    FILE_FS_SIZE_INFORMATION *si = (FILE_FS_SIZE_INFORMATION *)vb;
    FILE_FS_FULL_SIZE_INFORMATION *fi = (FILE_FS_FULL_SIZE_INFORMATION *)vb;
    FILE_FS_ATTRIBUTE_INFORMATION *ai = (FILE_FS_ATTRIBUTE_INFORMATION *)vb;
    const uint32_t vhdr = (uint32_t)__builtin_offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel);
    const uint32_t ahdr = (uint32_t)__builtin_offsetof(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName);
    const uint64_t clusters = FX_SECTORS - (FX_RESERVED + 2u * FX_FAT_SECTORS);
    uint8_t *ent;
    char letter = 0, c;
    HANDLE dh = 0, fh = 0;
    uint32_t k;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    /* The root: an LFN slot (its attribute carries the volume bit), then the label. */
    ent = fx.disk + (uint64_t)cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u;
    ent[0] = 0x41; ent[11] = FAT32_ATTR_LFN;
    memcpy(ent + 32, "ROOT LBL   ", 11);
    ent[32 + 11] = FAT32_ATTR_VOLUME_ID | FAT32_ATTR_ARCHIVE;
    memcpy(fx.vol->label, "BOOTSECT", 9);
    fx.vol->bpb.volume_id = 0xCAFEF00Du;
    fx_root_dir(&fx, &root);
    drv.name = "test-fat32-s49";
    drv.ops = &fat32_dir_ops;
    for (c = 'Z'; c > 'C' && !letter; c--)
        if (vfs_mount(c, &drv, &root.node) == 0)
            letter = c;
    if (!letter) {
        TEST_SKIP("no free drive letter");
        fx_close(&fx);
        return;
    }
    dh = fx_udir(letter, "\\");
    TEST_ASSERT(dh != 0, "the root opens");
    if (!dh)
        goto out;

    /* The root cannot be read: an I/O error, and the next query reads it. */
    fx.fail_read_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    fx.fail_read_once = 1;
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, sizeof(vb), FileFsVolumeInformation, &iosb),
                   (uint64_t)STATUS_IO_DEVICE_ERROR, "a root that cannot be read is an I/O error");
    fx.fail_read_once = 0;
    fx.fail_read_lba = FX_NO_FAULT;

    memset(vb, 0xAB, sizeof(vb));
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, sizeof(vb), FileFsVolumeInformation, &iosb),
                   (uint64_t)STATUS_SUCCESS, "the volume is read");
    TEST_ASSERT_EQ(vi->VolumeSerialNumber, 0xCAFEF00Du, "its serial is BS_VolID");
    TEST_ASSERT_EQ(vi->VolumeCreationTime, 0ull, "FAT records no creation time");
    TEST_ASSERT_EQ(vi->SupportsObjects, 0u, "nor object IDs");
    TEST_ASSERT_EQ(vi->VolumeLabelLength, 16u, "the root's label, eight characters");
    TEST_ASSERT(vi->VolumeLabel[0] == 'R' && vi->VolumeLabel[4] == ' ' && vi->VolumeLabel[7] == 'L',
                "read from the root, not the boot sector");
    TEST_ASSERT_EQ(iosb.Information, (uint64_t)(vhdr + 16u), "the reply is the header and the label");

    memset(vb, 0xAB, sizeof(vb));
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, vhdr + 5u, FileFsVolumeInformation, &iosb),
                   (uint64_t)STATUS_INFO_LENGTH_MISMATCH, "a buffer below the fixed part is a length mismatch");
    TEST_ASSERT(vb[0] == 0xAB && vb[vhdr] == 0xAB, "with nothing written");
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, vhdr + 7u, FileFsVolumeInformation, &iosb),
                   (uint64_t)STATUS_BUFFER_OVERFLOW, "a buffer short of the label is an overflow");
    TEST_ASSERT_EQ(iosb.Information, (uint64_t)(vhdr + 7u), "that wrote what fit, an odd byte too");
    TEST_ASSERT_EQ(vi->VolumeLabelLength, 16u, "and names the whole label's length");
    TEST_ASSERT(vb[vhdr + 6u] == 'T' && vb[vhdr + 7u] == 0xAB, "nothing past the buffer");

    memset(vb, 0xAB, sizeof(vb));
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, 23u, FileFsSizeInformation, &iosb),
                   (uint64_t)STATUS_INFO_LENGTH_MISMATCH, "a short size buffer is a length mismatch");
    TEST_ASSERT_EQ(vb[0], 0xABu, "with nothing written");
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, sizeof(vb), FileFsSizeInformation, &iosb),
                   (uint64_t)STATUS_SUCCESS, "the sizes are read");
    TEST_ASSERT_EQ(si->TotalAllocationUnits, clusters, "every data cluster, none of the FATs");
    TEST_ASSERT_EQ(si->AvailableAllocationUnits, clusters - 1u, "all free but the root's");
    TEST_ASSERT(si->SectorsPerAllocationUnit == 1u && si->BytesPerSector == 512u, "one 512-byte sector a cluster");
    TEST_ASSERT_EQ(iosb.Information, (uint64_t)sizeof(FILE_FS_SIZE_INFORMATION), "the whole record");

    {
        char path[VFS_MAX_PATH];
        static uint8_t data[1024];
        uint32_t n = fx_upath(path, letter, "\\s49.bin");
        uint64_t off = 0;

        TEST_ASSERT_EQ((uint64_t)fx_nt_create(path, n, GENERIC_WRITE, 0, 0, FILE_CREATE, 0, &fh, &iosb),
                       (uint64_t)STATUS_SUCCESS, "a file is created");
        if (fh) {
            const uint64_t w[SSDT_ARGC_MAX] = { (uint64_t)fh, 0, 0, 0, (uint64_t)&iosb, (uint64_t)data,
                                                sizeof(data), (uint64_t)&off, 0 };
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtWriteFile, w), (uint64_t)STATUS_SUCCESS,
                           "and two clusters written to it");
        }
    }
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, sizeof(vb), FileFsFullSizeInformation, &iosb),
                   (uint64_t)STATUS_SUCCESS, "the full sizes are read");
    TEST_ASSERT_EQ(fi->TotalAllocationUnits, clusters, "the same total");
    TEST_ASSERT_EQ(fi->ActualAvailableAllocationUnits, clusters - 3u, "two fewer free, counted from the FAT");
    TEST_ASSERT_EQ(fi->CallerAvailableAllocationUnits, fi->ActualAvailableAllocationUnits,
                   "no quota: the caller may use what is free");
    TEST_ASSERT_EQ(iosb.Information, (uint64_t)sizeof(FILE_FS_FULL_SIZE_INFORMATION), "the whole record");

    memset(vb, 0xAB, sizeof(vb));
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, sizeof(vb), FileFsAttributeInformation, &iosb),
                   (uint64_t)STATUS_SUCCESS, "the file system is read");
    TEST_ASSERT_EQ(ai->FileSystemAttributes, (uint32_t)(FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK),
                   "case kept, matched without it, Unicode names");
    TEST_ASSERT_EQ(ai->MaximumComponentNameLength, 255u, "a long name is 255 characters");
    TEST_ASSERT_EQ(ai->FileSystemNameLength, 10u, "FAT32, five characters");
    for (k = 0; k < 5u; k++)
        TEST_ASSERT_EQ(ai->FileSystemName[k], (uint16_t)"FAT32"[k], "named FAT32");
    TEST_ASSERT_EQ(iosb.Information, (uint64_t)(ahdr + 10u), "the reply is the header and the name");
    memset(vb, 0xAB, sizeof(vb));
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, ahdr + 3u, FileFsAttributeInformation, &iosb),
                   (uint64_t)STATUS_INFO_LENGTH_MISMATCH, "a buffer below the fixed part is a length mismatch");
    TEST_ASSERT_EQ(vb[0], 0xABu, "with nothing written");
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, ahdr + 4u, FileFsAttributeInformation, &iosb),
                   (uint64_t)STATUS_BUFFER_OVERFLOW, "a buffer short of the name is an overflow");
    TEST_ASSERT_EQ(ai->FileSystemNameLength, 4u, "that names the bytes it wrote");
    TEST_ASSERT_EQ(iosb.Information, (uint64_t)(ahdr + 4u), "and replies with them");
    TEST_ASSERT_EQ(vb[ahdr + 4u], 0xABu, "nothing past the buffer");

    fx.vol->read_only = 1;
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, sizeof(vb), FileFsAttributeInformation, &iosb),
                   (uint64_t)STATUS_SUCCESS, "a volume sealed read-only is read");
    TEST_ASSERT(ai->FileSystemAttributes & FILE_READ_ONLY_VOLUME, "and says it is read-only");
    fx.vol->read_only = 0;

    /* Quiesced for shutdown it takes no change, and says so, until marked in use. */
    TEST_ASSERT_EQ(fat32_mark_clean(fx.vol), 0, "the volume is marked clean");
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, sizeof(vb), FileFsAttributeInformation, &iosb),
                   (uint64_t)STATUS_SUCCESS, "a sealed volume is read");
    TEST_ASSERT(ai->FileSystemAttributes & FILE_READ_ONLY_VOLUME, "and says it takes no change");
    /* A stale FSInfo hint counted while sealed is corrected in memory only:
     * no write is scheduled behind the clean marker. */
    fx.vol->fsinfo_valid = 1;
    fx.vol->fsinfo_count_exact = 0;
    fx.vol->fsinfo_free_count = 7u;
    fx.vol->fsinfo_dirty = 0;
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, sizeof(vb), FileFsSizeInformation, &iosb),
                   (uint64_t)STATUS_SUCCESS, "a sealed volume's sizes are read");
    TEST_ASSERT(fx.vol->fsinfo_count_exact && fx.vol->fsinfo_free_count != 7u, "from a count of the FAT");
    TEST_ASSERT_EQ(fx.vol->fsinfo_dirty, 0u, "and no FSInfo write is scheduled while sealed");
    fat32_mark_dirty(fx.vol);
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, sizeof(vb), FileFsAttributeInformation, &iosb),
                   (uint64_t)STATUS_SUCCESS, "marked in use again it is read");
    TEST_ASSERT(!(ai->FileSystemAttributes & FILE_READ_ONLY_VOLUME), "and takes changes again");

    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, sizeof(vb), 99u, &iosb), (uint64_t)STATUS_INVALID_INFO_CLASS,
                   "a class no volume has is refused");

    /* A damaged root label entry is a device error, never part of a label;
     * with no root label, a boot label the mount found damaged (none kept)
     * is an empty label, successfully. */
    memcpy(ent + 32, "RO\0T LBL  ", 11);
    fx.vol->label_read = FAT32_LABEL_UNREAD;
    fx_cold(&fx);
    memset(vb, 0xAB, sizeof(vb));
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, sizeof(vb), FileFsVolumeInformation, &iosb),
                   (uint64_t)STATUS_IO_DEVICE_ERROR, "a damaged root label is an I/O error");
    TEST_ASSERT_EQ(vb[vhdr], 0xABu, "with no label written");
    memset(ent + 32, 0, 32);
    {
        /* The boot sector's label damaged, as the mount reads it. */
        struct fat32_bpb b;

        fx_write_boot_sector(&fx);
        fx.disk[66] = 0x29;
        memcpy(fx.disk + 71, "BO\0TSECT   ", 11);
        TEST_ASSERT_EQ(fat32_parse_boot_sector(fx.disk, FX_SECTORS, &b, fx.vol->label), 0,
                       "the boot sector parses");
    }
    fx.vol->label_read = FAT32_LABEL_UNREAD;
    fx_cold(&fx);
    memset(vb, 0xAB, sizeof(vb));
    TEST_ASSERT_EQ((uint64_t)fx_volq(dh, vb, sizeof(vb), FileFsVolumeInformation, &iosb),
                   (uint64_t)STATUS_SUCCESS, "no root label and a damaged boot label is read");
    TEST_ASSERT_EQ(vi->VolumeLabelLength, 0u, "as an empty label, not \"BO\"");
out:
    if (fh)
        NtClose(&task_current()->handle_table, fh);
    if (dh)
        NtClose(&task_current()->handle_table, dh);
    (void)vfs_unmount(letter);
    fx_close(&fx);
}

/* A root whose full first cluster has no end entry and links to a free or
 * reserved cluster is broken: its label is not found, nor cached as absent,
 * and the broken chain is not walked again on the next query. A failed read
 * is tried again. Ending the chain properly, the boot sector's label stands. */
static void test_fat32_root_label_broken_chain(void)
{
    /* link: the root cluster's FAT entry, link3 cluster 3's; first: 0 every
     * slot full, 1 a label first, 2 the end entry first. A root that links to
     * itself, or round through cluster 3, is a cycle however early it ends. */
    static const struct { uint32_t link, link3; uint8_t first; int rc; } cases[] = {
        { 0u, 0u, 0, -1 }, { 1u, 0u, 0, -1 }, { 0u, 0u, 1, -1 }, { 0u, 0u, 2, -1 },
        { FX_ROOT_CLUSTER, 0u, 1, -1 }, { FX_ROOT_CLUSTER, 0u, 2, -1 }, { 3u, FX_ROOT_CLUSTER, 2, -1 },
        { 0x0FFFFFFFu, 0u, 0, 0 },
    };
    struct fx_volume fx;
    struct fat32_file root;
    char label[16];
    uint32_t *fat;
    uint8_t *ent;
    uint32_t k, e;

    for (k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_cold(&fx);   /* nothing cached: the edits below are what is read */
        ent = fx.disk + (uint64_t)cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u;
        for (e = 0; e < fx.vol->bpb.sectors_per_cluster * 16u; e++) {
            memcpy(ent + e * 32u, "FILLER  TXT", 11);
            ent[e * 32u] = (uint8_t)('A' + e % 26u);
            ent[e * 32u + 11u] = FAT32_ATTR_ARCHIVE;
        }
        if (cases[k].first == 1u) {
            memcpy(ent, "STALE      ", 11);
            ent[11] = FAT32_ATTR_VOLUME_ID;
        } else if (cases[k].first == 2u) {
            memset(ent, 0, 32);
        }
        fat = (uint32_t *)(fx.disk + FX_RESERVED * 512u);
        fat[FX_ROOT_CLUSTER] = cases[k].link;
        fat[FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR + FX_ROOT_CLUSTER] = cases[k].link;
        fat[3] = cases[k].link3;
        fat[FX_FAT_SECTORS * FAT32_ENTRIES_PER_SECTOR + 3u] = cases[k].link3;
        memcpy(fx.vol->label, "BOOTSECT", 9);
        fx.vol->label_read = 0;
        fx_root_dir(&fx, &root);
        TEST_ASSERT_EQ(vfs_volume_label(&root.node, label, sizeof(label)), cases[k].rc,
                       "a root chain broken or cyclic is an error, whatever its first cluster holds");
        if (cases[k].rc < 0) {
            uint32_t reads;

            TEST_ASSERT_EQ(fx.vol->label_read, FAT32_LABEL_BROKEN, "and is known broken");
            fx_cold(&fx);   /* a walk now would read the disk */
            reads = fx.reads;
            TEST_ASSERT_EQ(vfs_volume_label(&root.node, label, sizeof(label)), -1, "the next query fails too");
            TEST_ASSERT_EQ(fx.reads, reads, "without walking the chain again");
        } else {
            TEST_ASSERT(__builtin_strcmp(label, "BOOTSECT") == 0, "an ended root keeps the boot sector's label");
        }
        fx_close(&fx);
    }

    /* A root sector that cannot be read is no broken chain: the next query
     * reads it again and finds the label. */
    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    fx_cold(&fx);
    memcpy(fx.vol->label, "BOOTSECT", 9);
    fx.vol->label_read = FAT32_LABEL_UNREAD;
    fx.fail_read_lba = cluster_to_sector(fx.vol, FX_ROOT_CLUSTER);
    fx.fail_read_once = 1;
    fx_root_dir(&fx, &root);
    TEST_ASSERT_EQ(vfs_volume_label(&root.node, label, sizeof(label)), -1, "an unreadable root sector fails");
    TEST_ASSERT_EQ(fx.vol->label_read, FAT32_LABEL_UNREAD, "and leaves the label unread");
    TEST_ASSERT_EQ(vfs_volume_label(&root.node, label, sizeof(label)), 0, "the next query reads it");
    TEST_ASSERT_EQ(fx.vol->label_read, FAT32_LABEL_READ, "and the label is read");
    fx_close(&fx);

    /* A label entry padded with NULs is whole; one with bytes after its NUL is
     * damaged, and is no label rather than the part before the NUL. */
    for (k = 0; k < 2u; k++) {
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_cold(&fx);
        ent = fx.disk + (uint64_t)cluster_to_sector(fx.vol, FX_ROOT_CLUSTER) * 512u;
        memset(ent, 0, 64);
        memcpy(ent, k ? "AB\0DEF    " : "AB\0\0\0\0\0\0\0\0\0", 11);
        ent[11] = FAT32_ATTR_VOLUME_ID;
        memcpy(fx.vol->label, "BOOTSECT", 9);
        fx.vol->label_read = FAT32_LABEL_UNREAD;
        fx_root_dir(&fx, &root);
        TEST_ASSERT_EQ(vfs_volume_label(&root.node, label, sizeof(label)), k ? -1 : 0,
                       k ? "a label with bytes after its NUL is refused" : "a NUL-padded label is read");
        if (k)
            TEST_ASSERT_EQ(fx.vol->label_read, FAT32_LABEL_BROKEN, "and is known damaged");
        else
            TEST_ASSERT(__builtin_strcmp(label, "AB") == 0, "whole");
        fx_close(&fx);
    }
}

/* The serial is BS_VolID, read at mount, only where the extended boot
 * signature (0x29) says the field is there; without it the volume has none. */
static void test_fat32_volume_id_at_mount(void)
{
    struct fx_volume fx;
    struct fat32_volume *mounted;
    int sig;

    /* 0: no signature; 1: signature and a label; 2: signature and "NO NAME";
     * 3: a damaged label, bytes after a NUL, which is no label at all;
     * 4: "NO NAME" padded with NULs, still no label. */
    for (sig = 0; sig < 5; sig++) {
        TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
        if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
        fx_write_boot_sector(&fx);
        {
            const uint32_t id = 0x0BADF00Du;

            __builtin_memcpy(fx.disk + 67, &id, sizeof(id));
        }
        __builtin_memcpy(fx.disk + 71, sig == 2 ? "NO NAME    " : sig == 3 ? "DA\0TA     " :
                         sig == 4 ? "NO NAME\0\0\0\0" : "DATA       ", 11);
        if (!sig)
            fx.disk[66] = 0x28;
        fx_disk_clean(&fx);
        fx_cold(&fx);
        mounted = fat32_init(&fx.dev);
        TEST_ASSERT(mounted != NULL, "the volume mounts");
        if (mounted) {
            TEST_ASSERT_EQ(mounted->bpb.volume_id, sig ? 0x0BADF00Du : 0u,
                           sig ? "its serial is BS_VolID" : "without the signature it has no serial");
            TEST_ASSERT(__builtin_strcmp(mounted->label, sig == 1 ? "DATA" : "") == 0,
                        sig == 1 ? "its boot label is BS_VolLab" :
                        sig == 2 || sig == 4 ? "NO NAME is no label" :
                        sig == 3 ? "a damaged one is none" : "nor a boot label");
            fat32_dir_index_release(mounted);
            pmm_free_run(mounted, (sizeof(struct fat32_volume) + 4095u) / 4096u);
        }
        fx_close(&fx);
    }
}

/* The boot sector a format writes, caught as it goes to the device. */
static int fx_fmt_write(uint64_t lba, uint32_t count, const void *buf, void *data)
{
    if (lba == 0 && count >= 1)
        memcpy(data, buf, 512u);
    return 0;
}

/* Every volume FORMAT makes has a serial of its own, never one fixed number. */
static void test_fat32_format_serial_own(void)
{
    static uint8_t boot[512];
    struct blkdev d;
    uint32_t first;

    memset(&d, 0, sizeof(d));
    d.sector_size = 512u;
    d.sector_count = 65536u;
    d.write = fx_fmt_write;
    d.driver_data = boot;
    d.active = 1;
    TEST_ASSERT_EQ(fat32_format(&d, "ONE"), 0, "a volume is formatted");
    first = le32_at(boot + 67);
    TEST_ASSERT(boot[66] == 0x29 && first != 0u, "with the signature and a serial");
    TEST_ASSERT_EQ(fat32_format(&d, "TWO"), 0, "a second volume is formatted");
    TEST_ASSERT(le32_at(boot + 67) != first, "with a serial of its own");
}

/* The VFS answers for a volume whose driver gives no facts: unsupported,
 * distinct from a failed read, and the reply zeroed. */
static void test_vfs_volume_info_unsupported(void)
{
    static struct vfs_ops none;
    struct vfs_node n;
    struct vfs_volume_info vi;

    memset(&n, 0, sizeof(n));
    n.ops = &none;
    vi.serial = 7u;
    TEST_ASSERT_EQ(vfs_volume_info(&n, &vi, VFS_VOLINFO_SIZE), VFS_VOLINFO_UNSUPPORTED,
                   "a driver with no facts is unsupported");
    TEST_ASSERT_EQ(vi.serial, 0u, "and the reply is zeroed");
    TEST_ASSERT_EQ(vfs_volume_info((struct vfs_node *)0, &vi, 0), -1, "no node is a failure");
}

/* A read-only FAT32 volume refuses, as read-only (-VFS_OPEN_EROFS), every
 * open that would change a file and every create; a read open still opens. */
static void test_fat32_read_only_refuses_changing_opens(void)
{
    static const uint32_t refused[] = { VFS_O_WRITE, VFS_O_APPEND, VFS_O_TRUNC, VFS_O_SUPERSEDE,
                                        VFS_O_DELETE, VFS_O_DELETE_ON_CLOSE };
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *a;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "a.txt"), 0, "file created");
    fx_root_dir(&fx, &root);
    a = fat32_dir_ops.finddir(&root.node, "a.txt");
    TEST_ASSERT(a != NULL && a->ops && a->ops->open, "the file has a node with an open policy");
    if (!a || !a->ops || !a->ops->open) { fx_close(&fx); return; }
    fx.vol->read_only = 1;
    TEST_ASSERT_EQ(a->ops->open(a, VFS_O_READ), 0, "a read open of a read-only volume opens");
    for (uint32_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++)
        TEST_ASSERT_EQ(a->ops->open(a, VFS_O_READ | refused[i]), -VFS_OPEN_EROFS,
                       "a changing open of a read-only volume is refused as read-only");
    TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "b.txt", VFS_FILE), -VFS_OPEN_EROFS,
                   "and so is a create");
    fx.vol->read_only = 0;
    fx_close(&fx);
}

/* A link the FAT mirror did not take leaves no cluster free that a copy still
 * links to: the new cluster used to go back to the free pool even when the
 * primary FAT already named it, so the next allocation cross-linked files. */
static void test_fat32_half_linked_cluster_stays_allocated(void)
{
    struct fx_volume fx;
    uint32_t c, n, link;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    c = FX_FAR_CLUSTER;                              /* its FAT entry sits apart from the free ones */
    TEST_ASSERT_EQ(fat32_set_fat_entry(fx.vol, c, 0x0FFFFFFFu), 0, "a cluster ends a one-cluster chain");
    n = fat32_alloc_cluster(fx.vol);
    TEST_ASSERT(n >= 2u && n != c, "a cluster to link is allocated");
    fx_cold(&fx);
    fx.fail_read_lba = fx.vol->bpb.first_fat_sector + fx.vol->bpb.fat_size_sectors + (c * 4u) / 512u;
    TEST_ASSERT(fat32_link_fresh(fx.vol, c, n) != 0, "a link the mirror cannot take fails the extension");
    fx.fail_read_lba = FX_NO_FAULT;
    fx_cold(&fx);
    link = fat32_get_fat_entry(fx.vol, c);
    TEST_ASSERT(link >= 0x0FFFFFF8u || fat32_get_fat_entry(fx.vol, link) != 0u,
                "a cluster the primary FAT links to is never free");
    TEST_ASSERT(fat32_get_fat_entry(fx.vol, n) != 0u, "the new cluster is kept allocated");
    TEST_ASSERT_EQ(fx.vol->needs_repair, 1, "a cluster kept by a half-written link marks the volume for repair");
    fx_close(&fx);
}

/* A node finddir hands out names the directory it was found in, so a file
 * marked delete-on-close is deleted when its last handle closes; and that
 * directory's node keeps its slot while the file is held. */
static void test_fat32_open_node_keeps_its_directory(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *a, *sub, *x, *b;
    uint8_t pinned[FAT32_MAX_OPEN_FILES];
    uint32_t sub_cluster, i;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (!fx.vol || !fx.disk) { fx_close(&fx); return; }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "a.txt"), 0, "file created");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "b.txt"), 0, "second file created");
    TEST_ASSERT_EQ(fat32_create_dir_vol(fx.vol, FX_ROOT_CLUSTER, "SUB"), 0, "directory created");
    sub_cluster = fx_cluster_of(fx.vol, FX_ROOT_CLUSTER, "SUB");
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, sub_cluster, "x.txt"), 0, "file in it created");
    fx_root_dir(&fx, &root);

    a = fat32_dir_ops.finddir(&root.node, "a.txt");
    TEST_ASSERT(a != NULL && a->parent == &root.node, "a file in the root names the root");
    sub = fat32_dir_ops.finddir(&root.node, "SUB");
    x = sub ? fat32_dir_ops.finddir(sub, "x.txt") : NULL;
    TEST_ASSERT(x != NULL && x->parent == sub, "a file in SUB names SUB");
    if (!x || !sub) { fx_close(&fx); return; }
    x->ref_count = 1;                                  /* as an open handle holds it */

    /* Every other slot held: a new lookup must not take SUB's. */
    for (i = 0; i < FAT32_MAX_OPEN_FILES; i++) {
        struct fat32_file *o = &fx.vol->open_files[i];
        pinned[i] = (uint8_t)(&o->node != sub && &o->node != x && o->node.ref_count == 0);
        if (pinned[i]) { o->in_use = 1; o->node.ref_count = 1; }
    }
    b = fat32_dir_ops.finddir(&root.node, "b.txt");
    TEST_ASSERT(b != sub, "a lookup never takes the directory of a held file");
    TEST_ASSERT_EQ(((struct fat32_file *)sub->fs_data)->first_cluster, sub_cluster, "which is still SUB");
    for (i = 0; i < FAT32_MAX_OPEN_FILES; i++)
        if (pinned[i]) fx.vol->open_files[i].node.ref_count = 0;

    x->delete_on_close = 1;
    TEST_ASSERT_EQ(vfs_close(x), 0, "the last handle closes");
    fat32_dir_cache_invalidate(fx.vol);
    TEST_ASSERT(fat32_dir_ops.finddir(sub, "x.txt") == NULL, "and the file marked delete-on-close is gone");
    fx_close(&fx);
}

static void test_fat32_replace_crash_sweep(void)   { fx_rename_crash_sweep(1); }
static void test_fat32_rename_crash_sweep(void)    { fx_rename_crash_sweep(0); }

/* Every operation holds the volume lock across its device I/O, with interrupts
 * on: a device that completes by interrupt can finish, and the reads (file,
 * lookup, listing) take it too, so none races a writer on the sector cache or
 * the directory listing. */
static void test_fat32_io_under_lock_with_irqs_on(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_dirent de;
    struct vfs_node *n;
    uint8_t buf[8] = { 0 };

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (fx.vol && fx.disk) {
        fx_root_dir(&fx, &root);
        fx.lock_watch = 1;
        TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "a.txt", VFS_FILE), 0, "create");
        fx_cold(&fx);
        n = fat32_dir_ops.finddir(&root.node, "a.txt");
        TEST_ASSERT(n != (struct vfs_node *)0, "lookup");
        if (n) {
            TEST_ASSERT_EQ(fat32_file_ops.write(n, 0, 5, (const uint8_t *)"hello"), 5, "write");
            fx_cold(&fx);
            TEST_ASSERT_EQ(fat32_file_ops.read(n, 0, 5, buf), 5, "read");
        }
        fx_cold(&fx);
        TEST_ASSERT_EQ(fat32_dir_ops.readdir_entry(&root.node, 0, &de), VFS_DIR_ENTRY, "listing");
        TEST_ASSERT_EQ(fat32_dir_ops.rename(&root.node, "a.txt", "b.txt", 0), 0, "rename");
        TEST_ASSERT_EQ(fat32_dir_ops.unlink(&root.node, "b.txt"), 0, "delete");
        {
            /* A large directory: three clusters of entries, deleted file by file and then itself. */
            struct vfs_node *big;
            char name[9] = "F00.TXT";
            uint32_t i, reads = fx.reads, writes = fx.writes;

            TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "BIG", VFS_DIRECTORY), 0, "a directory");
            big = fat32_dir_ops.finddir(&root.node, "BIG");
            TEST_ASSERT(big != (struct vfs_node *)0, "found");
            for (i = 0; big && i < 40u; i++) {
                name[1] = (char)('0' + i / 10u);
                name[2] = (char)('0' + i % 10u);
                TEST_ASSERT_EQ(fat32_dir_ops.create(big, name, VFS_FILE), 0, "filled");
            }
            fx_cold(&fx);
            for (i = 0; big && i < 40u; i++) {
                name[1] = (char)('0' + i / 10u);
                name[2] = (char)('0' + i % 10u);
                TEST_ASSERT_EQ(fat32_dir_ops.unlink(big, name), 0, "emptied");
            }
            fx.tick_wait = 1;
            TEST_ASSERT_EQ(fat32_dir_ops.rmdir(&root.node, "BIG"), 0, "and removed");
            TEST_ASSERT(fx.ticked, "timer ticks kept counting while the deletion held the lock");
            TEST_ASSERT(fx.reads > reads && fx.writes > writes, "the deletion reached the device");
        }
        fx.lock_watch = 0;
        TEST_ASSERT(fx.reads > 0 && fx.writes > 0, "the operations reached the device");
        TEST_ASSERT_EQ(fx.io_irqs_off, 0u, "no device I/O ran with interrupts off");
        TEST_ASSERT_EQ(fx.io_unlocked, 0u, "no device I/O ran without the volume lock");
    }
    fx_close(&fx);
}

/* A caller that cannot wait for the volume lock is refused before any device
 * I/O: the holder itself (a log line under the lock whose disk sink writes
 * back into the volume), a caller with interrupts off while another thread
 * holds it, and a caller above APC level. Then the volume works as before. */
static void test_fat32_lock_refuses_with_no_io(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;
    uint8_t buf[8] = { 0 };
    uint32_t reads, writes;
    uint64_t flags;
    KIRQL old;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (fx.vol && fx.disk) {
        fx_root_dir(&fx, &root);
        n = fx_populated(&fx, &root, "a.txt", 0);
        TEST_ASSERT(n != (struct vfs_node *)0, "a file to work on");
        fx_cold(&fx);
        reads = fx.reads;
        writes = fx.writes;

        TEST_ASSERT_EQ(fat32_lock(fx.vol), 0, "the volume lock is taken");
        TEST_ASSERT_EQ(fat32_dir_ops.unlink(&root.node, "a.txt"), -1, "the holder's delete is refused");
        TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "a.txt") == (struct vfs_node *)0,
                    "and its lookup");
        if (n)
            TEST_ASSERT_EQ(fat32_file_ops.read(n, 0, 5, buf), -1, "and its read");
        TEST_ASSERT_EQ(fx.vol->lock_reentries, n ? 3u : 2u, "each reentry is counted");
        TEST_ASSERT(fat32_lock_held(fx.vol), "the holder still holds it");
        fat32_unlock(fx.vol);

        /* Another thread holds it; this caller has interrupts off. */
        atomic_set(&fx.vol->lock.locked, 1);
        fx.vol->lock.owner_task = 0xFFFFu;
        flags = local_irq_save();
        TEST_ASSERT_EQ(fat32_dir_ops.unlink(&root.node, "a.txt"), -1,
                       "a caller that cannot wait is refused while another holds it");
        local_irq_restore(flags);
        fx.vol->lock.owner_task = 0;
        atomic_set(&fx.vol->lock.locked, 0);

        KeRaiseIrql(DISPATCH_LEVEL, &old);
        TEST_ASSERT_EQ(fat32_dir_ops.unlink(&root.node, "a.txt"), -1, "a caller above APC level is refused");
        KeLowerIrql(old);

        TEST_ASSERT_EQ(fx.reads, reads, "no refused caller read the device");
        TEST_ASSERT_EQ(fx.writes, writes, "no refused caller wrote it");
        TEST_ASSERT(!mutex_is_locked(&fx.vol->lock), "the lock is free");

        /* The lock is free; this caller has interrupts off: it takes it at once. */
        flags = local_irq_save();
        TEST_ASSERT(fat32_dir_ops.finddir(&root.node, "a.txt") != (struct vfs_node *)0,
                    "a caller with interrupts off takes a free lock");
        TEST_ASSERT(!irqs_enabled(), "and its interrupts stay off");
        local_irq_restore(flags);
        TEST_ASSERT(!mutex_is_locked(&fx.vol->lock), "it gave the lock back");
        TEST_ASSERT_EQ(fat32_dir_ops.unlink(&root.node, "a.txt"), 0, "a caller that can wait deletes the file");
    }
    fx_close(&fx);
}

/* Once the clean marker is staged (shutdown), nothing changes the volume's
 * metadata: a write, create, delete or truncate after it would reach the next
 * mount behind a marker that vouches for the volume as it was. */
static void test_fat32_sealed_volume_takes_no_change(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;
    uint32_t writes;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (fx.vol && fx.disk) {
        fx_root_dir(&fx, &root);
        n = fx_populated(&fx, &root, "a.txt", 0);
        TEST_ASSERT(n != (struct vfs_node *)0, "a file to work on");
        fat32_mark_clean(fx.vol);
        TEST_ASSERT(fx.vol->sealed, "the clean marker seals the volume");
        writes = fx.writes;
        if (n) {
            TEST_ASSERT_EQ(fat32_file_ops.write(n, 0, 3, (const uint8_t *)"abc"), -1, "a write is refused");
            TEST_ASSERT_EQ(fat32_file_ops.truncate(n, 0), -1, "a truncate is refused");
        }
        TEST_ASSERT_EQ(fat32_dir_ops.create(&root.node, "b.txt", VFS_FILE), -1, "a create is refused");
        TEST_ASSERT_EQ(fat32_dir_ops.unlink(&root.node, "a.txt"), -1, "a delete is refused");
        TEST_ASSERT_EQ(fx.writes, writes, "and nothing reached the device");
        if (n)
            TEST_ASSERT(fx_holds_hello(n), "reads still work");
        fat32_mark_dirty(fx.vol);
        TEST_ASSERT_EQ(fat32_dir_ops.unlink(&root.node, "a.txt"), 0, "marked in use again, the delete goes through");
    }
    fx_close(&fx);
}

/* A chain free that stops before the end (here a free entry inside the
 * chain) leaves clusters no file reaches: the volume is marked for repair,
 * so no clean marker goes down and the next mount reclaims them. A chain
 * freed to its end leaves the volume as it was. */
static void test_fat32_partial_chain_free_needs_repair(void)
{
    struct fx_volume fx;
    uint32_t next = 1;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (fx.vol && fx.disk) {
        TEST_ASSERT_EQ(fat32_set_fat_entry(fx.vol, 60u, FAT32_EOC), 0, "a one-cluster chain");
        fat32_free_chain(fx.vol, 60u);
        TEST_ASSERT(!fx.vol->needs_repair, "a whole chain freed asks for no repair");
        TEST_ASSERT(fat32_read_fat_entry(fx.vol, 60u, &next) == 0 && next == FAT32_FREE, "and is free");
        TEST_ASSERT_EQ(fat32_set_fat_entry(fx.vol, 50u, 51u), 0, "a chain whose second link");
        TEST_ASSERT_EQ(fat32_set_fat_entry(fx.vol, 51u, FAT32_FREE), 0, "is a free entry");
        fat32_free_chain(fx.vol, 50u);
        TEST_ASSERT(fx.vol->needs_repair, "a free that stops early marks the volume for repair");
    }
    fx_close(&fx);
}

/* Close, stat and repair refuse rather than act unsafely: a close by the
 * lock's holder reports that nothing was written back, a stat by it is
 * refused rather than read unlocked, and a repair waits while a replace
 * still owns a detached chain. */
static void test_fat32_close_stat_fsck_refusals(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;
    struct vfs_stat st;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (fx.vol && fx.disk) {
        fx_root_dir(&fx, &root);
        n = fx_populated(&fx, &root, "a.txt", 0);
        TEST_ASSERT(n != (struct vfs_node *)0, "a file to work on");
        if (n) {
            TEST_ASSERT_EQ(fat32_file_ops.close(n), 0, "a close writes back and succeeds");
            TEST_ASSERT_EQ(fat32_file_ops.stat(n, &st), 0, "a stat succeeds");
            TEST_ASSERT_EQ(st.size, (uint64_t)5u, "with the file's size");
            TEST_ASSERT_EQ(fat32_lock(fx.vol), 0, "the volume lock is taken");
            TEST_ASSERT_EQ(fat32_file_ops.close(n), -1, "the holder's close is refused, not reported done");
            TEST_ASSERT_EQ(fat32_file_ops.stat(n, &st), -1, "and its stat");
            fat32_unlock(fx.vol);
        }
        fx.vol->reclaims_pending = 1;
        TEST_ASSERT_EQ(fat32_run_fsck(fx.vol, 1), -1, "a repair waits while a replace owns a detached chain");
        fx.vol->reclaims_pending = 0;
        TEST_ASSERT(fat32_run_fsck(fx.vol, 1) >= 0, "and runs once it has settled");
    }
    fx_close(&fx);
}

/* Round 2 of the volume lock review. A close writes FSInfo before the cache
 * (FSInfo is staged in the cache, so the other order leaves it unwritten); a
 * read-only volume keeps a recounted hint in memory and its flush succeeds; a
 * cluster that cannot be released marks the volume for repair; a sealed
 * volume takes no repair. */
static void test_fat32_round2_writeback_and_repair(void)
{
    struct fx_volume fx;
    struct fat32_file root;
    struct vfs_node *n;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (fx.vol && fx.disk) {
        fx_fsinfo_sector(&fx, 0u);
        fx.vol->fsinfo_valid = 1;
        fx_root_dir(&fx, &root);
        n = fx_populated(&fx, &root, "a.txt", 0);
        TEST_ASSERT(n != (struct vfs_node *)0, "a file to close");
        if (n) {
            fx.vol->fsinfo_free_count = 1234u;
            fx.vol->fsinfo_dirty = 1;
            TEST_ASSERT_EQ(fat32_file_ops.close(n), 0, "a close succeeds");
            TEST_ASSERT_EQ(*(uint32_t *)(fx.disk + 512u + 488u), 1234u, "and its FSInfo count is on the disk");
        }
        fx.vol->read_only = 1;
        fx.vol->fsinfo_free_count = 99u;
        fx.vol->fsinfo_dirty = 1;
        TEST_ASSERT_EQ(fat32_fsinfo_flush(fx.vol), -1, "a volume forced read-only still fails a pending FSInfo write");
        fx.vol->mounted_read_only = 1;
        TEST_ASSERT_EQ(fat32_fsinfo_flush(fx.vol), 0, "a volume mounted read-only keeps the hint in memory");
        TEST_ASSERT_EQ(*(uint32_t *)(fx.disk + 512u + 488u), 1234u, "and writes nothing");
        fx.vol->mounted_read_only = 0;
        fx.vol->read_only = 0;
        fx.vol->fsinfo_dirty = 0;

        fx.vol->sealed = 1;
        TEST_ASSERT_EQ(fat32_run_fsck(fx.vol, 1), -1, "a sealed volume takes no repair");
        TEST_ASSERT(fat32_run_fsck(fx.vol, 0) >= 0, "but can still be checked");
        fx.vol->sealed = 0;

        TEST_ASSERT_EQ(scache_flush(fx.vol), 0, "the cache is written back");
        scache_invalidate(fx.vol);
        fx.vol->needs_repair = 0;
        fx.fail_read_lba = FX_RESERVED;           /* the FAT sector cluster 5 lives in */
        TEST_ASSERT_EQ(fat32_release_cluster(fx.vol, 5u), -1, "a release whose FAT cannot be read fails");
        fx.fail_read_lba = FX_NO_FAULT;
        TEST_ASSERT_EQ(fx.vol->needs_repair, 1, "and marks the volume for repair");
    }
    fx_close(&fx);
}

/* An allocation that changes FAT1 and not FAT2 leaves a cluster no file
 * reaches: the volume needs repair, on a fresh volume with nothing else
 * wrong. */
static void test_fat32_partial_alloc_needs_repair(void)
{
    struct fx_volume fx;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (fx.vol && fx.disk) {
        fx.fail_read_lba = FX_RESERVED + FX_FAT_SECTORS;     /* FAT2's first sector */
        TEST_ASSERT_EQ(fat32_alloc_cluster(fx.vol), 0u, "an allocation whose FAT2 cannot be read fails");
        fx.fail_read_lba = FX_NO_FAULT;
        TEST_ASSERT_EQ(fx.vol->needs_repair, 1, "and marks the volume for repair");
    }
    fx_close(&fx);
}

/* The mutex's owner check is read under its guard: a thread holding the
 * mutex is told so, and a thread that does not hold it is not, even with
 * thread id 0 (the id an unlocking owner's clear leaves behind). */
static void test_fat32_lock_owner_check_is_guarded(void)
{
    struct fx_volume fx;

    TEST_ASSERT_EQ(fx_open(&fx), 0, "fixture volume allocated");
    if (fx.vol && fx.disk) {
        TEST_ASSERT(!fat32_lock_held(fx.vol), "a free lock is not held");
        TEST_ASSERT_EQ(fat32_lock(fx.vol), 0, "the volume lock is taken");
        TEST_ASSERT(fat32_lock_held(fx.vol), "its holder sees it held");
        fat32_unlock(fx.vol);
        atomic_set(&fx.vol->lock.locked, 1);   /* held by another task whose thread id is 0 */
        fx.vol->lock.owner_task = 0xFFFFu;
        fx.vol->lock.owner_thread = 0;
        TEST_ASSERT(!fat32_lock_held(fx.vol), "another task's hold is not ours");
        atomic_set(&fx.vol->lock.locked, 0);
        fx.vol->lock.owner_task = 0;
    }
    fx_close(&fx);
}

/* ---- The three copies of a hive ---- */

/* Where the one value's first byte is in the file hx_save writes: after the
 * header, the key's name and two counts, and the value's name, type and size. */
#define HX_VALUE_AT (HIVE_HEADER_SIZE + 21u)
#define HX_FILE     (HX_VALUE_AT + 4u)
#define HX_LOAD_KEY "SYSTEM\\HxLoad"

struct hx_fixture {
    struct fx_volume  fx;
    struct fat32_file root;
    char              hive[16], log[2][24], bak[24];
    uint32_t          kept;             /* by the last load */
    uint8_t           older;            /* and whether it took a state older than one saved */
};

static int hx_open_sized(struct hx_fixture *h, uint32_t spc)
{
    char letter;

    if (fx_open_sized(&h->fx, FX_SECTORS, spc) != 0) {
        TEST_ASSERT(0, "fixture volume allocated");
        fx_close(&h->fx);
        return -1;
    }
    fx_root_dir(&h->fx, &h->root);
    letter = fx_mount(&h->root);
    if (!letter) {
        TEST_SKIP("no free drive letter");
        fx_close(&h->fx);
        return -1;
    }
    memcpy(h->hive, "Z:\\A.HIV", 9);
    memcpy(h->log[0], "Z:\\A.HIV.log1", 14);
    memcpy(h->log[1], "Z:\\A.HIV.log2", 14);
    memcpy(h->bak, "Z:\\A.HIV.bak", 13);
    h->hive[0] = h->log[0][0] = h->log[1][0] = h->bak[0] = letter;
    return 0;
}

static int hx_open(struct hx_fixture *h)
{
    return hx_open_sized(h, 1u);
}

static void hx_close(struct hx_fixture *h)
{
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, HX_LOAD_KEY);
    (void)vfs_unmount(h->hive[0]);
    fx_close(&h->fx);
}

/* Save a hive of one value, four bytes of `fill`. */
static int hx_save(struct hx_fixture *h, char fill)
{
    static reg_key_t key;
    static reg_value_t val;

    memset(&key, 0, sizeof(key));
    memset(&val, 0, sizeof(val));
    memcpy(key.name, "TEST", 5);
    val.name[0] = 'V';
    val.type = REG_BINARY;
    val.data_size = 4u;
    memset(val.data, fill, 4u);
    key.values = &val;
    key.value_count = 1u;
    return hive_save(&key, h->hive);
}

static int hx_read(const char *path, uint32_t off, uint32_t len, void *buf)
{
    struct vfs_node *n = vfs_open(path, VFS_O_READ);
    int got;

    if (!n)
        return -1;
    got = vfs_read(n, off, len, (uint8_t *)buf);
    vfs_close(n);
    return got;
}

static int hx_write(const char *path, uint32_t off, uint32_t len, const void *buf)
{
    struct vfs_node *n = vfs_open(path, VFS_O_WRITE | VFS_O_CREATE);
    int put;

    if (!n)
        return -1;
    put = vfs_write(n, off, len, (const uint8_t *)buf);
    vfs_close(n);
    return put;
}

/* The letter the file at `path` holds, whether it is whole or not; 0 for none. */
static char hx_at(const char *path)
{
    char c = 0;

    return hx_read(path, HX_VALUE_AT, 1u, &c) == 1 ? c : 0;
}

/* The letter a load takes, 0 when no copy is whole. One key for every load of a
 * fixture, so the value pool gives one value. */
static char hx_load(struct hx_fixture *h, uint8_t *held, uint8_t *stale)
{
    reg_key_t *key = (reg_key_t *)0;
    HKEY k = (HKEY)0;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, HX_LOAD_KEY, 0, NULL, REG_OPTION_VOLATILE, KEY_READ, NULL, &k, NULL) ==
        ERROR_SUCCESS) {
        key = k->key;
        (void)RegCloseKey(k);
    }
    TEST_ASSERT(key != NULL, "a key to load into");
    if (!key || hive_load_best(h->hive, key, held, stale, &h->kept, &h->older) != 1 || !key->values)
        return 0;
    return (char)key->values->data[0];
}

/* Every read of the file at `path` fails from now on; NULL ends it. */
static uint64_t hx_sector_at(struct hx_fixture *h, const char *path, uint32_t off);

/* Reads of the sector that holds byte OFF of PATH fail; none do when it is NULL. */
static void hx_unreadable_at(struct hx_fixture *h, const char *path, uint32_t off)
{
    const uint64_t lba = path ? hx_sector_at(h, path, off) : FX_NO_FAULT;

    TEST_ASSERT(!path || lba != FX_NO_FAULT, "the file opens before its reads fail");
    h->fx.fail_read_lba = FX_NO_FAULT;
    fx_cold(&h->fx);
    h->fx.fail_read_lba = lba;
    h->fx.fail_read_once = 0;
}

static void hx_unreadable(struct hx_fixture *h, const char *path)
{
    hx_unreadable_at(h, path, 0);
}

/* The sector that holds byte OFF of the file at `path`, wherever its cluster is; FX_NO_FAULT when
 * it does not open or is shorter. */
static uint64_t hx_sector_at(struct hx_fixture *h, const char *path, uint32_t off)
{
    const uint32_t bytes = h->fx.vol->bpb.sectors_per_cluster * 512u;
    struct vfs_node *n = vfs_open(path, VFS_O_READ);
    uint64_t lba = FX_NO_FAULT;

    if (n) {
        uint32_t cluster = ((struct fat32_file *)n->fs_data)->first_cluster, left = off / bytes;
        int rc = off < n->size ? 0 : -1;

        for (; left != 0 && rc == 0; left--)
            rc = fat32_next_cluster_checked(h->fx.vol, cluster, &cluster);
        if (rc == 0)
            lba = cluster_to_sector(h->fx.vol, cluster) + off % bytes / 512u;
        vfs_close(n);
    }
    return lba;
}

static uint64_t hx_sector(struct hx_fixture *h, const char *path)
{
    return hx_sector_at(h, path, 0);
}

/* The letter journal `i` holds, its pages being all of the hive. */
static char hx_log_at(struct hx_fixture *h, uint32_t i)
{
    char c = 0;

    return hx_read(h->log[i], HIVE_PAGE_SIZE + HX_VALUE_AT, 1u, &c) == 1 ? c : 0;
}

/* The name of the file a save makes of its own, in OUT[24]. */
static void hx_new_path(const struct hx_fixture *h, char *out)
{
    uint32_t n = 0;

    while (h->hive[n])
        n++;
    __builtin_memcpy(out, h->hive, n);
    __builtin_memcpy(out + n, ".new", 5);
}

/* Both journals gone: what is left is the hive. */
static void hx_drop_logs(struct hx_fixture *h)
{
    TEST_ASSERT(vfs_unlink(h->log[0]) == 0 && vfs_unlink(h->log[1]) == 0, "both journals are deleted");
}

/* Give the file at `path` the header of format `version`, its CRC right. */
static void hx_set_version(const char *path, uint32_t version)
{
    static uint8_t hdr[HIVE_HEADER_SIZE];
    hive_header_t *h = (hive_header_t *)hdr;

    TEST_ASSERT_EQ(hx_read(path, 0, HIVE_HEADER_SIZE, hdr), (int)HIVE_HEADER_SIZE, "a header reads");
    h->version = version;
    if (version == 1u)
        h->data_crc = 0;
    h->checksum = 0;
    h->checksum = kcrc32(hdr, HIVE_HEADER_SIZE);
    TEST_ASSERT_EQ(hx_write(path, 0, HIVE_HEADER_SIZE, hdr), (int)HIVE_HEADER_SIZE, "and goes back");
}

/* A payload changed after its header was written is refused and a whole copy
 * loaded, and the next save leaves that copy as it was. */
static void test_fat32_hive_damage_is_seen(void)
{
    static struct hx_fixture h;
    uint32_t version = 0;
    uint8_t held = 9, stale = 9;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT_EQ(hx_load(&h, &held, &stale), 0, "a hive that was never saved loads nothing");
    TEST_ASSERT(held == 0 && stale == 0, "and may be saved");
    TEST_ASSERT(hx_save(&h, 'O') == 0 && hx_save(&h, 'P') == 0, "two saves");
    TEST_ASSERT(hx_at(h.hive) == 'P' && hx_log_at(&h, 1) == 'P' && hx_log_at(&h, 0) == 'O' &&
                    vfs_name_state(h.bak) == VFS_NAME_ABSENT,
                "the hive and its newer journal hold the second, the older journal the first, and no backup");
    TEST_ASSERT(hx_read(h.hive, 4u, 4u, &version) == 4 && version == HIVE_VERSION, "in the current format");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'P' && held == 0 && stale == 0, "which loads");
    TEST_ASSERT_EQ(hx_write(h.hive, HX_VALUE_AT + 1u, 1u, "x"), 1, "one payload byte changes");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'P' && held == 0 && stale == 1 && h.older == 0,
                "its journal still has it whole, and it is not older");
    TEST_ASSERT_EQ(hx_write(h.log[1], HIVE_PAGE_SIZE + HX_VALUE_AT, 1u, "x"), 1, "a byte of that changes too");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'O' && held == 0 && stale == 1 && h.older == 1,
                "the save before is loaded instead, and said to be older");
    TEST_ASSERT_EQ(hx_at(h.hive), 'P', "and a load writes nothing");
    TEST_ASSERT_EQ(hx_save(&h, 'Q'), 0, "the next save");
    TEST_ASSERT(hx_at(h.hive) == 'Q' && hx_log_at(&h, 0) == 'O' && hx_log_at(&h, 1) == 'Q',
                "puts nothing over the whole copy it loaded");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'Q' && stale == 0, "and loads");
    TEST_ASSERT_EQ(hx_write(h.hive, 0, 4u, "bad!"), 4, "a hive with a damaged header");
    (void)vfs_unlink(h.log[0]);
    TEST_ASSERT(hx_write(h.log[1], 0, 4u, "old!") == 4 && hx_load(&h, &held, &stale) == 0 && held == 0,
                "and a journal that loads nothing, and may be saved");
    TEST_ASSERT(hx_save(&h, 'R') == 0 && hx_load(&h, &held, &stale) == 'R', "which puts it right");
    hx_close(&h);
}

/* Version 1 has no payload checksum: it loads, the next save writes version 2,
 * and it never replaces a version-2 copy. A version this system does not know
 * may be the newest copy, so nothing is written over it. */
static void test_fat32_hive_format_versions(void)
{
    static struct hx_fixture h;
    static uint8_t file[HX_FILE];
    char old[16];
    uint32_t version = 0;
    uint8_t held = 9, stale = 9;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    memcpy(old, h.hive, 8);
    memcpy(old + 8, ".log", 5);
    TEST_ASSERT(hx_save(&h, 'O') == 0 && hx_save(&h, 'P') == 0, "two saves");
    hx_set_version(h.hive, 1u);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'P' && held == 0 && stale == 1,
                "a hive with no payload checksum is damaged: its journal has it");
    hx_drop_logs(&h);
    TEST_ASSERT_EQ(hx_load(&h, &held, &stale), 0, "with no journal nothing loads");
    TEST_ASSERT(hx_save(&h, 'Q') == 0 && hx_at(h.hive) == 'Q', "a save takes nothing from it");
    TEST_ASSERT(hx_read(h.hive, 4u, 4u, &version) == 4 && version == HIVE_VERSION, "writes the one format");
    TEST_ASSERT_EQ(hx_read(h.hive, 0, HX_FILE, file), (int)HX_FILE, "the hive's bytes");
    file[HX_VALUE_AT] = 'z';
    TEST_ASSERT_EQ(hx_write(old, 0, HX_FILE, file), (int)HX_FILE, "left where a journal was once kept");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'Q' && held == 0, "are not taken");
    TEST_ASSERT(hx_save(&h, 'R') == 0 && hx_at(h.hive) == 'R' && hx_log_at(&h, 0) != 'z' && hx_log_at(&h, 1) != 'z',
                "nor saved over the hive");
    TEST_ASSERT(hx_save(&h, 'Q') == 0 && hx_save(&h, 'R') == 0, "two more saves");

    hx_set_version(h.hive, HIVE_VERSION + 1u);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'R' && held == 1, "with a newer format the journal loads, held");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'R' && held == 1 && h.kept == 0 && hx_at(h.hive) == 'R',
                "at every start, and the newer file stays where it is");
    TEST_ASSERT(hx_save(&h, 'S') != 0 && hx_at(h.hive) == 'R', "and no save goes over the newer file");
    hx_set_version(h.hive, HIVE_VERSION);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'R' && held == 0 && hx_save(&h, 'S') == 0, "as it was, it saves");

    /* A journal of a newer format may be what makes the newest hive. */
    TEST_ASSERT_EQ(hx_read(h.log[0], 0, HIVE_PAGE_SIZE, file), (int)HIVE_PAGE_SIZE, "the journal's header");
    ((hive_log_header_t *)file)->version = HIVE_LOG_VERSION + 1u;
    ((hive_log_header_t *)file)->checksum = 0;
    ((hive_log_header_t *)file)->installed = 0;
    ((hive_log_header_t *)file)->checksum = kcrc32(file, HIVE_PAGE_SIZE);
    TEST_ASSERT_EQ(hx_write(h.log[0], 0, HIVE_PAGE_SIZE, file), (int)HIVE_PAGE_SIZE, "of a newer format");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'S' && held == 1 && hx_save(&h, 'T') != 0 && hx_at(h.hive) == 'S',
                "holds the hive: nothing is saved over it");
    /* One whose header is not what it was when it was written is no journal. */
    ((hive_log_header_t *)file)->image_len++;
    TEST_ASSERT_EQ(hx_write(h.log[0], 0, HIVE_PAGE_SIZE, file), (int)HIVE_PAGE_SIZE, "and then damaged");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'S' && held == 0 && hx_save(&h, 'T') == 0, "it is passed over");
    hx_close(&h);
}

/* A copy whose reads fail is not known to be damaged or missing. With the hive
 * or its journal unreadable no copy is written, and what loads instead is held.
 * An unreadable backup an earlier build left stays as it is, and the save goes on. */
static void test_fat32_hive_unreadable_copies(void)
{
    static struct hx_fixture h;
    static uint8_t file[HX_FILE];
    char keep[24];
    uint8_t held = 9, stale = 9;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(hx_save(&h, 'O') == 0 && hx_save(&h, 'P') == 0, "two saves");
    hx_unreadable(&h, h.hive);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'P' && held == 1, "with the hive unreadable its journal loads, held");
    TEST_ASSERT(hx_save(&h, 'Q') != 0, "and a save is refused");
    hx_unreadable(&h, (const char *)0);
    TEST_ASSERT(hx_at(h.hive) == 'P' && hx_log_at(&h, 0) == 'O' && hx_log_at(&h, 1) == 'P', "having written no copy");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'P' && held == 0, "the hive loads once it reads");

    TEST_ASSERT(hx_read(h.hive, 0, HX_FILE, file) == (int)HX_FILE && hx_write(h.bak, 0, HX_FILE, file) == (int)HX_FILE,
                "a backup an earlier build left");
    hx_unreadable(&h, h.bak);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'P' && held == 1,
                "beside a whole hive an unreadable backup holds it: it may have a higher number");
    TEST_ASSERT(hx_save(&h, 'x') != 0, "and refuses a save");
    hx_unreadable(&h, (const char *)0);
    memcpy(keep, h.bak, 12);
    memcpy(keep + 12, ".kept1", 7);
    TEST_ASSERT(hx_at(h.hive) == 'P' && hx_at(h.bak) == 'P' && vfs_name_state(keep) == VFS_NAME_ABSENT,
                "which leaves it as it is");
    TEST_ASSERT(hx_save(&h, 'Q') == 0 && vfs_name_state(h.bak) == VFS_NAME_ABSENT,
                "once it reads a save succeeds, and deletes it");

    hx_unreadable(&h, h.log[1]);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'Q' && held == 1, "a journal that is unreadable holds the hive");
    TEST_ASSERT(hx_save(&h, 'S') != 0, "and refuses a save");
    hx_unreadable(&h, (const char *)0);
    TEST_ASSERT(hx_at(h.hive) == 'Q' && hx_log_at(&h, 0) == 'Q' && hx_log_at(&h, 1) == 'P',
                "having written no copy");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'Q' && held == 0 && stale == 0, "with all readable the hive loads");
    hx_close(&h);
}

/* A file that cannot be read at two starts in a row gets another name, and the hive is
 * saved again. With no free name it stays, held. Each file goes on its own: a crash
 * between two leaves the second for the next start, and no file is written over. */
static void test_fat32_hive_sets_unreadable_aside(void)
{
    static struct hx_fixture h;
    static uint8_t was[HX_FILE];
    char keep[24], note[24], log[24];
    /* REGU; not read; the checksum */
    uint32_t said[3] = { 0x55474552u, (1u << HIVE_COPY_MAIN) | (1u << HIVE_COPY_LOG2), 0 };
    uint8_t held = 9, stale = 9;
    uint32_t i;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    memcpy(keep, h.hive, 8);
    memcpy(keep + 8, ".kept?", 7);
    memcpy(note, h.hive, 8);
    memcpy(note + 8, ".unread", 8);
    memcpy(log, h.log[1], 13);
    memcpy(log + 13, ".kept1", 7);
    TEST_ASSERT(hx_save(&h, 'O') == 0 && hx_save(&h, 'P') == 0, "two saves");
    hx_unreadable(&h, h.hive);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'P' && held == 1 && h.kept == 0, "the hive unreadable once is held");
    hx_unreadable(&h, (const char *)0);
    TEST_ASSERT_EQ(vfs_name_state(note), VFS_NAME_PRESENT, "and noted");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'P' && held == 0 && h.kept == 0, "a start that reads it");
    TEST_ASSERT_EQ(vfs_name_state(note), VFS_NAME_ABSENT, "forgets that");
    TEST_ASSERT(hx_write(note, 0, 3u, "bad") == 3 && hx_load(&h, &held, &stale) == 'P' && held == 0 &&
                    vfs_name_state(note) == VFS_NAME_ABSENT, "and a note that says nothing goes too");

    for (i = 1u; i <= 9u; i++) {
        keep[13] = (char)('0' + i);
        TEST_ASSERT_EQ(hx_write(keep, 0, 1u, "k"), 1, "every name for it is taken");
    }
    hx_unreadable(&h, h.hive);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'P' && held == 1 && hx_load(&h, &held, &stale) == 'P' && held == 1 &&
                    h.kept == 0, "unreadable twice, it stays where it is, held");
    keep[13] = '3';
    TEST_ASSERT_EQ(vfs_unlink(keep), 0, "one is freed");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'P' && held == 0 && stale == 1 && h.kept == 3u, "the next start uses it");
    TEST_ASSERT_EQ(vfs_name_state(h.hive), VFS_NAME_ABSENT, "the hive is gone");
    TEST_ASSERT_EQ(hx_save(&h, 'Q'), 0, "and saved again");
    hx_unreadable(&h, (const char *)0);
    TEST_ASSERT_EQ(hx_at(keep), 'P', "the file it was is kept");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'Q' && held == 0 && stale == 0 && h.kept == 0, "and all is as before");

    /* The power goes between two renames, and the hive is put back by hand. */
    TEST_ASSERT_EQ(hx_read(h.hive, 0, HX_FILE, was), (int)HX_FILE, "someone has a copy of the hive");
    keep[13] = '4';
    TEST_ASSERT(vfs_unlink(keep) == 0 && vfs_rename(h.hive, keep) == 0 && hx_write(keep, HX_VALUE_AT, 1u, "k") == 1,
                "the hive has its other name, the journal not yet");
    said[2] = kcrc32(said, 8u);
    TEST_ASSERT_EQ(hx_write(note, 0, sizeof(said), said), (int)sizeof(said), "as noted before");
    TEST_ASSERT_EQ(hx_write(h.hive, 0, HX_FILE, was), (int)HX_FILE, "the copy is put back");
    hx_unreadable(&h, h.log[1]);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'Q' && held == 0 && h.kept == 1u, "the next start renames the journal");
    TEST_ASSERT(vfs_name_state(log) == VFS_NAME_PRESENT && vfs_name_state(h.log[1]) == VFS_NAME_ABSENT &&
                    vfs_name_state(note) == VFS_NAME_ABSENT, "and nothing is left to do");
    TEST_ASSERT(hx_at(keep) == 'k' && hx_at(h.hive) == 'Q', "both hives are as they were");
    hx_close(&h);
}

/* A journal of a newer format stays where it is, however often its pages cannot be read. */
static void test_fat32_hive_newer_journal_stays(void)
{
    static struct hx_fixture h;
    static uint8_t page[HIVE_PAGE_SIZE];
    hive_log_header_t *log = (hive_log_header_t *)page;
    uint8_t held = 9, stale = 9;
    uint32_t i;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(hx_save(&h, 'O') == 0 && hx_save(&h, 'P') == 0, "two saves");
    TEST_ASSERT_EQ(hx_read(h.log[0], 0, HIVE_PAGE_SIZE, page), (int)HIVE_PAGE_SIZE, "a journal");
    log->version = HIVE_LOG_VERSION + 1u;
    log->checksum = log->installed = 0;
    log->checksum = kcrc32(page, HIVE_PAGE_SIZE);
    TEST_ASSERT_EQ(hx_write(h.log[0], 0, HIVE_PAGE_SIZE, page), (int)HIVE_PAGE_SIZE, "now of a newer format");
    hx_unreadable(&h, h.log[0]);
    h.fx.fail_read_lba += HIVE_PAGE_SIZE / 512u;
    for (i = 0; i < 3u; i++)
        TEST_ASSERT(hx_load(&h, &held, &stale) == 'P' && held == 1 && h.kept == 0, "the hive loads, held");
    TEST_ASSERT_EQ(vfs_name_state(h.log[0]), VFS_NAME_PRESENT, "and the journal is there");
    hx_close(&h);
}

/* A save never writes over the journal that holds the state the hive has, even when the other
 * one has a higher number and makes nothing; a load of an older state is said to be one even
 * when the newer journal has only its header left. */
static void test_fat32_hive_keeps_its_state(void)
{
    static struct hx_fixture h;
    static uint8_t page[HIVE_PAGE_SIZE];
    hive_log_header_t *log = (hive_log_header_t *)page;
    uint8_t held = 9, stale = 9;
    uint32_t i;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(hx_save(&h, 'O') == 0 && hx_save(&h, 'P') == 0, "two saves");
    i = hx_log_at(&h, 0) == 'P' ? 0 : 1u;
    TEST_ASSERT(hx_log_at(&h, i) == 'P' && hx_log_at(&h, 1u - i) == 'O', "each journal has one");
    TEST_ASSERT_EQ(hx_read(h.log[i], 0, HIVE_PAGE_SIZE, page), (int)HIVE_PAGE_SIZE, "the newer journal's header");
    log->sequence++;
    log->checksum = log->installed = 0;
    log->checksum = kcrc32(page, HIVE_PAGE_SIZE);
    TEST_ASSERT_EQ(hx_write(h.log[1u - i], 0, HIVE_PAGE_SIZE, page), (int)HIVE_PAGE_SIZE,
                   "over the other with a higher number, its pages not written");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'P' && held == 0 && h.older == 0, "the hive loads");
    TEST_ASSERT(hx_save(&h, 'Q') == 0 && hx_log_at(&h, i) == 'P' && hx_log_at(&h, 1u - i) == 'Q',
                "and the next save writes the journal that makes nothing, not the one with the hive's state");

    TEST_ASSERT_EQ(hx_read(h.log[1u - i], 0, HIVE_PAGE_SIZE, page), (int)HIVE_PAGE_SIZE, "the newest header");
    TEST_ASSERT(vfs_unlink(h.log[1u - i]) == 0 &&
                    hx_write(h.log[1u - i], 0, HIVE_PAGE_SIZE, page) == (int)HIVE_PAGE_SIZE,
                "the newest journal cut back to its header");
    TEST_ASSERT_EQ(hx_write(h.hive, 0, 4u, "bad!"), 4, "and the hive's header damaged");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'P' && stale == 1 && h.older == 1,
                "the save before loads, and is said to be older than the one that finished");
    hx_close(&h);
}

/* A save whose hive header did not reach the disk leaves the hive not whole: the next save writes
 * the hive first, so the journal it then writes over is never one of the two that alone hold a
 * whole state. A journal whose pages do not read still says by its header that it was done. */
static void test_fat32_hive_retry_after_failed_header(void)
{
    static struct hx_fixture h;
    uint8_t held = 9, stale = 9;
    uint32_t q, p;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(hx_save(&h, 'O') == 0 && hx_save(&h, 'P') == 0, "two saves");
    p = hx_log_at(&h, 0) == 'P' ? 0 : 1u;
    q = 1u - p;
    h.fx.fail_write_lba = hx_sector(&h, h.hive);
    TEST_ASSERT(h.fx.fail_write_lba != FX_NO_FAULT && hx_save(&h, 'Q') != 0, "a save whose hive header fails");
    h.fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT(hx_log_at(&h, q) == 'Q' && hx_log_at(&h, p) == 'P', "leaves its journal and the one before");
    h.fx.fail_write_lba = hx_sector(&h, h.log[p]) + HIVE_PAGE_SIZE / 512u;
    TEST_ASSERT(hx_save(&h, 'R') != 0, "the next save fails in the pages of the journal it writes");
    h.fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT(vfs_unlink(h.log[q]) == 0, "and the journal of the failed save is lost");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'R' && held == 0, "the hive it wrote first loads");
    TEST_ASSERT(hx_save(&h, 'R') == 0, "the same save again is made: no journal holds its state whole");
    TEST_ASSERT(vfs_unlink(h.hive) == 0 && hx_load(&h, &held, &stale) == 'R', "so with the hive lost it loads");

    TEST_ASSERT(hx_save(&h, 'S') == 0 && hx_save(&h, 'T') == 0, "two more saves");
    TEST_ASSERT(vfs_unlink(h.hive) == 0, "the hive lost");
    p = hx_log_at(&h, 0) == 'T' ? 0 : 1u;
    hx_unreadable(&h, h.log[p]);
    h.fx.fail_read_lba += HIVE_PAGE_SIZE / 512u;
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'S' && held == 1 && h.older == 1,
                "with the newest journal's pages unreadable the one before loads, held, and said to be older");
    hx_unreadable(&h, (const char *)0);
    hx_close(&h);
}

/* A save reads the rest of a journal or of the backup only when it needs it: a page past the
 * first that does not read then refuses the save, as an unreadable first page does, and the save
 * writes and deletes nothing. */
static void test_fat32_hive_late_read_refuses(void)
{
    static struct hx_fixture h;
    static uint8_t file[HX_FILE];
    uint32_t p;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(hx_save(&h, 'O') == 0 && hx_save(&h, 'P') == 0, "two saves");
    p = hx_log_at(&h, 0) == 'P' ? 0 : 1u;
    hx_unreadable(&h, h.log[p]);
    h.fx.fail_read_lba += HIVE_PAGE_SIZE / 512u;
    TEST_ASSERT(hx_save(&h, 'Q') != 0, "a save for which the newest journal's second page does not read is refused");
    hx_unreadable(&h, (const char *)0);
    TEST_ASSERT(hx_at(h.hive) == 'P' && hx_log_at(&h, p) == 'P' && hx_log_at(&h, 1u - p) == 'O',
                "having written no copy");

    TEST_ASSERT(hx_read(h.hive, 0, HX_FILE, file) == (int)HX_FILE && hx_write(h.bak, 0, HX_FILE, file) == (int)HX_FILE,
                "a backup an earlier build left");
    hx_unreadable(&h, h.bak);
    h.fx.fail_read_lba += HIVE_PAGE_SIZE / 512u;
    TEST_ASSERT(hx_save(&h, 'Q') != 0, "a save whose backup reads only its first page is refused");
    hx_unreadable(&h, (const char *)0);
    TEST_ASSERT(hx_at(h.hive) == 'P' && hx_at(h.bak) == 'P', "and keeps it, and the hive as it was");
    TEST_ASSERT(hx_save(&h, 'Q') == 0 && vfs_name_state(h.bak) == VFS_NAME_ABSENT && hx_at(h.hive) == 'Q',
                "once it reads a save succeeds, and deletes it");

    /* A save that reached the hive and not its journal's mark: the mark is the last thing a
     * save that goes on writes, after every read it needs. */
    {
        static const uint32_t none;
        uint32_t mark = 1;

        p = hx_log_at(&h, 0) == 'Q' ? 0 : 1u;
        TEST_ASSERT(hx_write(h.log[p], 12u, 4u, &none) == 4 && hx_write(h.bak, 0, HX_FILE, file) == (int)HX_FILE,
                    "the newest journal not marked as in the hive, and a backup again");
        hx_unreadable(&h, h.bak);
        h.fx.fail_read_lba += HIVE_PAGE_SIZE / 512u;
        TEST_ASSERT(hx_save(&h, 'R') != 0, "a save whose backup reads only its first page is refused");
        hx_unreadable(&h, (const char *)0);
        TEST_ASSERT(hx_read(h.log[p], 12u, 4u, &mark) == 4 && mark == 0,
                    "before it marks the journal: it has written nothing");
        TEST_ASSERT(hx_save(&h, 'R') == 0 && hx_read(h.log[p], 12u, 4u, &mark) == 4 && mark == HIVE_LOG_INSTALLED,
                    "the next one that reads marks it, and saves");
    }
    hx_close(&h);
}

/* A file a save read the first page of, then changed by another before the save reads the rest,
 * is not the one it read: the save is refused and the file kept, never deleted as one that is
 * not a hive. */
static struct hx_fixture *s_hx_changed;
static uint32_t s_hx_keep;          /* bytes of the backup the change keeps; 0 = 100 zero bytes */

static void hx_replace_backup(const char *path)
{
    static uint8_t few[HIVE_PAGE_SIZE];
    const uint32_t n = s_hx_keep ? s_hx_keep : 100u;

    if (!s_hx_changed || __builtin_strcmp(path, s_hx_changed->bak) != 0)
        return;
    s_hx_changed = (struct hx_fixture *)0;
    __builtin_memset(few, 0, sizeof(few));
    if (s_hx_keep)
        (void)hx_read(path, 0, n, few);
    (void)vfs_unlink(path);
    (void)hx_write(path, 0, n, few);
}

/* The second read of the backup: the first is of its first page, before the save needs the rest. */
static struct hx_fixture *s_hx_cut;
static uint32_t s_hx_cuts, s_hx_opens;

static void hx_cut_backup(const char *path)
{
    if (!s_hx_cut || __builtin_strcmp(path, s_hx_cut->bak) != 0 || ++s_hx_opens < 2u)
        return;
    s_hx_cut = (struct hx_fixture *)0;
    s_hx_opens = 0;
    if (vfs_truncate(path, HIVE_PAGE_SIZE) == 0)
        s_hx_cuts++;
}

static void test_fat32_hive_changed_between_reads(void)
{
    static struct hx_fixture h;
    static uint8_t file[HX_FILE];

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(hx_save(&h, 'O') == 0 && hx_save(&h, 'P') == 0, "two saves");
    TEST_ASSERT(hx_read(h.hive, 0, HX_FILE, file) == (int)HX_FILE && hx_write(h.bak, 0, HX_FILE, file) == (int)HX_FILE,
                "a backup an earlier build left");
    s_hx_changed = &h;
    registry_test_hive_before_body(hx_replace_backup);
    TEST_ASSERT(hx_save(&h, 'Q') != 0, "a save whose backup is made a short file between its reads is refused");
    registry_test_hive_before_body((void (*)(const char *))0);
    TEST_ASSERT(s_hx_changed == (struct hx_fixture *)0 && vfs_name_state(h.bak) != VFS_NAME_ABSENT &&
                hx_at(h.hive) == 'P', "the backup was changed, and is kept with the hive as it was");

    TEST_ASSERT(vfs_unlink(h.bak) == 0 && hx_write(h.bak, 0, HX_FILE, file) == (int)HX_FILE,
                "the backup again");
    s_hx_changed = &h;
    s_hx_keep = HIVE_PAGE_SIZE;
    registry_test_hive_before_body(hx_replace_backup);
    TEST_ASSERT(hx_save(&h, 'Q') != 0, "a save whose backup is cut to its first page between its reads is refused");
    registry_test_hive_before_body((void (*)(const char *))0);
    s_hx_keep = 0;
    TEST_ASSERT(s_hx_changed == (struct hx_fixture *)0 && vfs_name_state(h.bak) != VFS_NAME_ABSENT &&
                hx_at(h.hive) == 'P', "and keeps it, with the hive as it was");

    /* Cut while the read has it open, after it took the file's length. */
    TEST_ASSERT(vfs_unlink(h.bak) == 0 && hx_write(h.bak, 0, HX_FILE, file) == (int)HX_FILE,
                "the backup again");
    s_hx_cut = &h;
    s_hx_cuts = 0;
    registry_test_hive_after_open(hx_cut_backup);
    TEST_ASSERT(hx_save(&h, 'Q') != 0, "a save whose backup ends early as it reads it is refused");
    registry_test_hive_after_open((void (*)(const char *))0);
    TEST_ASSERT(s_hx_cuts == 1u && vfs_name_state(h.bak) != VFS_NAME_ABSENT && hx_at(h.hive) == 'P',
                "and keeps it, with the hive as it was");
    hx_close(&h);
}

/* Two saves that fail one after the other lose nothing: the second had its state whole in a file
 * of its own before it wrote over a journal, so that state loads, and the next save, which rests
 * on that file, is there with any one file lost and leaves no such file. A page of a journal
 * whose bytes lie past the hive's end costs nothing when it cannot be read; a hive whose pages do
 * not read still says by its header which save it is of. */
static void test_fat32_hive_failed_saves_in_a_row(void)
{
    static struct hx_fixture h;
    static uint8_t was[2][4u * HIVE_PAGE_SIZE];
    char own[24];
    int len[2];
    uint8_t held = 9, stale = 9;
    uint32_t q, p;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(hx_save(&h, 'O') == 0 && hx_save(&h, 'P') == 0, "two saves");
    p = hx_log_at(&h, 0) == 'P' ? 0 : 1u;
    q = 1u - p;
    h.fx.fail_write_lba = hx_sector(&h, h.hive);
    TEST_ASSERT(hx_save(&h, 'Q') != 0, "a save whose hive header fails");
    h.fx.fail_write_lba = hx_sector_at(&h, h.log[p], HIVE_PAGE_SIZE);
    TEST_ASSERT(hx_save(&h, 'R') != 0 && hx_log_at(&h, q) == 'Q', "then one whose journal is cut short");
    h.fx.fail_write_lba = FX_NO_FAULT;
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'R' && held == 0 && stale == 1, "which loads, to be saved again");
    TEST_ASSERT(hx_save(&h, 'S') == 0 && hx_at(h.hive) == 'S' && (hx_log_at(&h, 0) == 'S' || hx_log_at(&h, 1) == 'S'),
                "the next save is in the hive and in a journal");
    hx_new_path(&h, own);
    TEST_ASSERT_EQ(vfs_name_state(own), VFS_NAME_ABSENT, "and the file of its own is gone");

    TEST_ASSERT(hx_save(&h, 'T') == 0 && vfs_unlink(h.hive) == 0, "a save more, and the hive lost");
    p = hx_log_at(&h, 0) == 'T' ? 0 : 1u;
    hx_unreadable_at(&h, h.log[p], 2u * HIVE_PAGE_SIZE + 7u * 512u);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'T' && held == 0,
                "the last sector of its newest journal, past the hive's end, does not read: that journal loads");

    TEST_ASSERT(hx_save(&h, 'U') == 0, "a save");
    p = hx_log_at(&h, 0) == 'U' ? 0 : 1u;
    hx_unreadable(&h, (const char *)0);
    TEST_ASSERT(vfs_unlink(h.log[p]) == 0, "its journal lost");
    hx_unreadable_at(&h, h.hive, HIVE_PAGE_SIZE);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'T' && held == 1 && h.older == 1,
                "the hive's records do not read: the save before loads, held, and is said to be older");
    hx_unreadable(&h, (const char *)0);

    TEST_ASSERT(hx_save(&h, 'V') == 0 && hx_save(&h, 'W') == 0, "two saves more");
    p = hx_log_at(&h, 0) == 'W' ? 0 : 1u;
    len[0] = hx_read(h.log[0], 0, sizeof(was[0]), was[0]);
    len[1] = hx_read(h.log[1], 0, sizeof(was[1]), was[1]);
    TEST_ASSERT(len[0] > 0 && len[0] < (int)sizeof(was[0]) && len[1] > 0 && len[1] < (int)sizeof(was[1]),
                "their journals kept aside");
    TEST_ASSERT(hx_save(&h, 'X') == 0 && hx_save(&h, 'Y') == 0, "two more saves");
    TEST_ASSERT(hx_write(h.log[0], 0, (uint32_t)len[0], was[0]) == len[0] &&
                    hx_write(h.log[1], 0, (uint32_t)len[1], was[1]) == len[1],
                "and the journals put back by hand, older than the hive");
    registry_test_hive_new_no_memory();
    TEST_ASSERT(hx_save(&h, 'Z') != 0 && hx_log_at(&h, p) == 'W' && hx_log_at(&h, 1u - p) == 'V',
                "no memory for a file of its own: the save is refused and writes no journal");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'Y', "and the hive still loads");
    hx_close(&h);
}

/* Three saves cut one after the other, each once its journal is on the device: the second made a
 * file of its own, the third rested on it. The newest state loads, that of the third's journal;
 * with that journal damaged, the file's; and the next save finishes and leaves no such file. */
static void test_fat32_hive_newest_of_cut_saves(void)
{
    static struct hx_fixture h;
    uint8_t held = 9, stale = 9;
    char own[24];
    uint32_t p;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    hx_new_path(&h, own);
    TEST_ASSERT_EQ(hx_save(&h, 'O'), 0, "a hive");
    for (p = 0; p < 3u; p++) {
        registry_test_hive_stop_after_journal();
        TEST_ASSERT(hx_save(&h, (char)('P' + p)) != 0, "a save cut once its journal is written");
    }
    TEST_ASSERT(hx_at(h.hive) == 'O' && vfs_name_state(own) == VFS_NAME_PRESENT, "none reached the hive");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'R' && held == 0 && stale == 1, "the newest loads");
    p = hx_log_at(&h, 0) == 'R' ? 0 : 1u;
    TEST_ASSERT(hx_write(h.log[p], HIVE_PAGE_SIZE + HX_VALUE_AT, 1u, "y") == 1 &&
                    hx_load(&h, &held, &stale) == 'Q' && held == 0 && stale == 1,
                "with its journal damaged, the one before loads, from the file");
    TEST_ASSERT(hx_save(&h, 'S') == 0 && hx_load(&h, &held, &stale) == 'S' && stale == 0 &&
                    vfs_name_state(own) == VFS_NAME_ABSENT,
                "a save that finishes loads, and the file is gone");
    hx_close(&h);
}

/* A journal newer than a save's own file, read wrong once in the pages its header does not prove:
 * the save goes back to that file, and would write over the journal, the only copy of the last
 * state. It reads such a journal again first (Q182). Here each read of the save in turn is wrong,
 * and the write of that journal's second page fails: the state is the last one or the new one. */
static void test_fat32_hive_newer_journal_read_wrong(void)
{
    static struct hx_fixture h;
    uint32_t nth, p, read = 1u, lost = 0, bad = 0;

    TEST_KLOG_SUPPRESS("hive");
    for (nth = 1u; read && nth < 80u; nth++) {
        uint8_t held = 9, stale = 9;
        char own[24], got;

        if (hx_open(&h) != 0)
            return;
        hx_new_path(&h, own);
        bad += hx_save(&h, 'O') != 0;
        registry_test_hive_stop_after_journal();
        bad += hx_save(&h, 'P') == 0;
        p = hx_log_at(&h, 0) == 'P' ? 0 : 1u;
        bad += vfs_rename(h.log[p], own) != 0;
        registry_test_hive_stop_after_journal();
        bad += hx_save(&h, 'Q') == 0;
        p = hx_log_at(&h, 0) == 'Q' ? 0 : 1u;
        bad += hx_at(h.hive) != 'O' || hx_log_at(&h, p) != 'Q' || hx_load(&h, &held, &stale) != 'Q';
        h.fx.fail_write_lba = hx_sector_at(&h, h.log[p], HIVE_PAGE_SIZE);
        (void)registry_test_hive_misread(nth, HIVE_PAGE_SIZE + HX_VALUE_AT);
        (void)hx_save(&h, 'R');
        read = registry_test_hive_misread(0, 0) == 0;
        h.fx.fail_write_lba = FX_NO_FAULT;
        got = hx_load(&h, &held, &stale);
        lost += got != 'Q' && got != 'R';
        hx_close(&h);
    }
    TEST_ASSERT_EQ(bad, 0u, "a hive, an own file and a newer journal, each a save apart");
    TEST_ASSERT(nth > 4u && nth < 80u, "each read of a save was wrong once");
    TEST_ASSERT_EQ(lost, 0u, "and none of them lost the last state");
}

/* A save marks its journal once the hive has the state. The rest of the mark's sector is not read
 * back for it: here the first read of that sector after the journal is written is wrong, with no
 * error, and the journal still gives the state when the hive is gone. */
static void test_fat32_hive_mark_keeps_its_journal(void)
{
    static struct hx_fixture h;
    uint32_t i, bad = 0;

    TEST_KLOG_SUPPRESS("hive");
    for (i = 0; i < 2u; i++) {
        uint8_t held = 9, stale = 9;

        if (hx_open(&h) != 0)
            return;
        bad += hx_save(&h, 'O') != 0 || hx_save(&h, 'P') != 0;
        h.fx.wrong_lba = hx_sector_at(&h, h.log[i], 0);
        h.fx.wrong_at = 0;                  /* of the magic */
        h.fx.wrong_waits = 1;
        bad += hx_save(&h, 'Q') != 0;
        h.fx.wrong_lba = 0;
        fx_cold(&h.fx);
        bad += vfs_unlink(h.hive) != 0;
        TEST_ASSERT_EQ(hx_load(&h, &held, &stale), 'Q', "the journal of the last save is whole");
        hx_close(&h);
    }
    TEST_ASSERT_EQ(bad, 0u, "three saves, and the hive deleted");
}

/* The first sector of the folder reads wrong once, as a folder with nothing in it, and the listing
 * made from it stays cached. The one file there is of a hive is still found, and a save after the
 * start keeps to it: `own`, the file a cut save made of its own, or the hive itself. */
static void test_fat32_hive_hidden_once(void)
{
    static struct hx_fixture h;
    uint32_t own, bad = 0;

    TEST_KLOG_SUPPRESS("hive");
    for (own = 0; own < 2u; own++) {
        uint8_t held = 9, stale = 9;
        char path[24];

        if (hx_open(&h) != 0)
            return;
        hx_new_path(&h, path);
        bad += hx_save(&h, 'O') != 0;
        if (own) {
            registry_test_hive_stop_after_journal();
            bad += hx_save(&h, 'P') == 0;
            bad += vfs_rename(h.log[hx_log_at(&h, 0) == 'P' ? 0 : 1u], path) != 0 || vfs_unlink(h.hive) != 0;
        }
        (void)vfs_unlink(h.log[0]);
        (void)vfs_unlink(h.log[1]);
        fx_cold(&h.fx);
        h.fx.wrong_lba = FX_RESERVED + 2u * FX_FAT_SECTORS;     /* the root folder */
        h.fx.wrong_at = 0;
        TEST_ASSERT_EQ(hx_load(&h, &held, &stale), own ? 'P' : 'O', "the start finds the state");
        TEST_ASSERT(h.fx.wrong_lba == 0, "after the folder read wrong once");
        TEST_ASSERT_EQ(held, 0u, "and holds nothing");
        fx_cold(&h.fx);
        h.fx.wrong_lba = FX_RESERVED + 2u * FX_FAT_SECTORS;
        TEST_ASSERT_EQ(hx_save(&h, 'R'), 0, "a save after another such read");
        h.fx.wrong_lba = 0;
        fx_cold(&h.fx);
        TEST_ASSERT_EQ(hx_load(&h, &held, &stale), 'R', "is what the next start loads");
        hx_close(&h);
    }
    TEST_ASSERT_EQ(bad, 0u, "each step before");
}

/* One change of a volume beside a neighbour whose entry, or whose link in the FAT, reads wrong
 * once, at each read of its sector in turn. */
static int fx_change_beside(struct fx_volume *fx, uint32_t op)
{
    struct fat32_file f;
    static uint8_t data[600];

    switch (op) {
    case 0:
        return fat32_create_file_vol(fx->vol, FX_ROOT_CLUSTER, "NEW.TXT");
    case 1:
        return fat32_create_file_vol(fx->vol, FX_ROOT_CLUSTER, "a new long name.text");
    case 2:
        return fat32_delete_file_vol(fx->vol, FX_ROOT_CLUSTER, "TARGET.TXT");
    case 3:
        return fat32_rename_vol(fx->vol, FX_ROOT_CLUSTER, "TARGET.TXT", "OTHER.TXT", 0);
    case 4:
        return fat32_truncate(fx->vol, FX_ROOT_CLUSTER, "TARGET.TXT", 0);
    case 5:
        if (fat32_dir_lookup(fx->vol, FX_ROOT_CLUSTER, "TARGET.TXT", &(struct fat32_dirent_loc){0}) != 1)
            return -1;
        return fx_set_attr(fx, "TARGET.TXT", FAT32_ATTR_HIDDEN);
    default:
        if (fat32_dir_lookup(fx->vol, FX_ROOT_CLUSTER, "TARGET.TXT", &(struct fat32_dirent_loc){0}) != 1)
            return -1;
        fx_file_from_entry(fx, "TARGET.TXT", &f);
        return vfs_write(&f.node, 0, sizeof(data), data) == (int)sizeof(data) ? 0 : -1;
    }
}

/* Finding a name in a folder nothing is cached of reads every sector of the FAT and of the folder
 * twice in a row, and a file's data once. */
static void test_fat32_metadata_reads_are_confirmed(void)
{
    struct fat32_dirent_loc loc;
    static uint8_t data[512];
    struct fat32_file f;
    struct fx_volume fx;

    if (fx_open(&fx) != 0) {
        TEST_ASSERT(0, "fixture volume allocated");
        fx_close(&fx);
        return;
    }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "FILE.TXT"), 0, "file created");
    fx_file_from_entry(&fx, "FILE.TXT", &f);
    TEST_ASSERT_EQ(vfs_write(&f.node, 0, sizeof(data), data), (int)sizeof(data), "and written");
    fx_cold(&fx);
    fx.reads = 0;
    fx.confirms = 0;
    TEST_ASSERT_EQ(fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "FILE.TXT", &loc), 1, "the name is found");
    TEST_ASSERT(fx.reads != 0, "from the device");
    TEST_ASSERT_EQ(fx.confirms, fx.reads, "each read of it made twice");
    fx.confirms = 0;
    TEST_ASSERT_EQ(vfs_read(&f.node, 0, sizeof(data), data), (int)sizeof(data), "the data is read");
    TEST_ASSERT_EQ(fx.confirms, 0u, "once");
    fx_close(&fx);
}

/* What the second read costs: a folder's cluster of 32 sectors is asked for twice, not in pieces, and a
 * file that grows asks the device for each sector of the FAT once, not once for each cluster it takes. */
static void test_fat32_confirmed_reads_ask_twice(void)
{
    static uint8_t got[32u * 512u], other[512];
    const uint32_t first = FX_RESERVED + 2u * FX_FAT_SECTORS + 8u;
    struct fx_volume fx;
    uint32_t i, next, last;

    if (fx_open(&fx) != 0) {
        TEST_ASSERT(0, "fixture volume allocated");
        fx_close(&fx);
        return;
    }
    for (i = 0; i < sizeof(got); i++)
        fx.disk[first * 512u + i] = (uint8_t)(i * 7u + i / 512u);
    fx.reads = fx.confirms = 0;
    TEST_ASSERT_EQ(fat32_read_proved(fx.vol, first, 32u, got), 0, "a cluster of 32 sectors is read");
    TEST_ASSERT_EQ(fx.reads + fx.confirms, 2u, "in two requests");
    memset(other, 0x5A, sizeof(other));
    fx.wrong_from = other;
    fx.wrong_lba = first + 31u;
    TEST_ASSERT_EQ(fat32_read_proved(fx.vol, first, 32u, got), 0, "and with its last sector read wrong once");
    TEST_ASSERT_EQ(fx.wrong_lba, 0u, "which was read");
    TEST_ASSERT_EQ(memcmp(got, fx.disk + first * 512u, sizeof(got)), 0, "it is what the device holds");
    fx.wrong_from = (const uint8_t *)0;

    fx_cold(&fx);
    last = fat32_alloc_cluster(fx.vol);
    TEST_ASSERT(last != 0u && last % 128u < 96u, "a cluster is taken, with 31 after it in its FAT sector");
    fx.reads = fx.confirms = 0;
    for (i = 1u; i < 32u; i++) {
        next = fat32_alloc_cluster(fx.vol);
        TEST_ASSERT_EQ(next, last + 1u, "and the next one");
        last = next;
    }
    TEST_ASSERT_EQ(fx.reads + fx.confirms, 0u, "without asking the device again");
    fx_close(&fx);
}

/* An older FAT sector, read once, changes neither the count of free clusters nor what a check finds. */
static void test_fat32_older_fat_sector_changes_no_count(void)
{
    static uint8_t data[2048], old[512];
    struct fat32_file f;
    struct fx_volume fx;
    uint32_t free_now, i;

    if (fx_open(&fx) != 0) {
        TEST_ASSERT(0, "fixture volume allocated");
        fx_close(&fx);
        return;
    }
    TEST_ASSERT_EQ(fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "FILE.TXT"), 0, "file created");
    fx_file_from_entry(&fx, "FILE.TXT", &f);
    TEST_ASSERT_EQ(vfs_write(&f.node, 0, sizeof(data), data), (int)sizeof(data), "and written");
    fx_cold(&fx);
    memcpy(old, fx.disk + FX_RESERVED * 512u, 512u);
    TEST_ASSERT_EQ(fat32_delete_file_vol(fx.vol, FX_ROOT_CLUSTER, "FILE.TXT"), 0, "and deleted");
    fx_cold(&fx);
    TEST_ASSERT(memcmp(old, fx.disk + FX_RESERVED * 512u, 512u) != 0, "which changed the FAT");
    free_now = fat32_count_free_clusters(fx.vol);
    fx.wrong_from = old;
    fx.wrong_lba = FX_RESERVED;
    TEST_ASSERT_EQ(fat32_count_free_clusters(fx.vol), free_now, "the count is the same");
    TEST_ASSERT_EQ(fx.wrong_lba, 0u, "with the older sector read once");
    for (i = 0; i < 8u; i++) {
        fx_cold(&fx);
        fx.wrong_skip = i;
        fx.wrong_lba = FX_RESERVED;
        TEST_ASSERT_EQ(fat32_fsck(fx.vol, 0), 0, "a check finds nothing lost, whichever read was wrong");
        TEST_ASSERT(i > 2u || fx.wrong_lba == 0u, "and one was");
        fx.wrong_lba = fx.wrong_skip = 0;
    }
    fx.wrong_from = (const uint8_t *)0;
    fx_close(&fx);
}

static void test_fat32_wrong_read_spares_neighbours(void)
{
    static const uint8_t as[3] = { 0xE5, 0x00, 0x00 };
    uint32_t op, how, nth, fired = 0, lost = 0, refused = 0, bad = 0;

    TEST_KLOG_SUPPRESS("fat32");
    for (op = 0; op < 7u; op++) {
        for (how = 0; how < 3u; how++) {
            for (nth = 0; nth < 24u; nth++) {
                struct fat32_dirent_loc loc;
                struct fx_volume fx;
                uint8_t entry[32], link[4];
                uint64_t entry_at, link_at;
                int hit;

                if (fx_open(&fx) != 0) {
                    TEST_ASSERT(0, "fixture volume allocated");
                    fx_close(&fx);
                    return;
                }
                bad += fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "TARGET.TXT") != 0;
                bad += fat32_create_file_vol(fx.vol, FX_ROOT_CLUSTER, "KEEP.TXT") != 0;
                bad += fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "KEEP.TXT", &loc) != 1;
                fx_cold(&fx);
                entry_at = (uint64_t)cluster_to_sector(fx.vol, loc.cluster) * 512u + loc.byte_offset;
                link_at = (uint64_t)FX_RESERVED * 512u + fx_first_cluster(&loc) * 4u;
                memcpy(entry, fx.disk + entry_at, sizeof(entry));
                memcpy(link, fx.disk + link_at, sizeof(link));
                fx.vol->fsinfo_next_free = 2u;
                fx.wrong_at = (uint32_t)((how == 2u ? link_at : entry_at) % 512u);
                fx.wrong_as = as[how];
                fx.wrong_more = how == 2u ? 3u : 0u;    /* the whole link: free */
                fx.wrong_skip = nth;
                fx.wrong_lba = (how == 2u ? link_at : entry_at) / 512u;
                refused += fx_change_beside(&fx, op) != 0;
                hit = fx.wrong_lba == 0;
                fx.wrong_lba = 0;
                fx_cold(&fx);
                lost += memcmp(entry, fx.disk + entry_at, sizeof(entry)) != 0 ||
                        memcmp(link, fx.disk + link_at, sizeof(link)) != 0 ||
                        fat32_dir_lookup(fx.vol, FX_ROOT_CLUSTER, "KEEP.TXT", &loc) != 1;
                fx_close(&fx);
                fired += hit != 0;
                if (!hit)
                    break;              /* the change reads that sector no more often */
            }
        }
    }
    TEST_ASSERT(fired >= 28u, "every change met a wrong read, and in the read that confirms it");
    TEST_ASSERT_EQ(refused, 0u, "and went through all the same");
    TEST_ASSERT_EQ(lost, 0u, "no neighbour lost its entry, its cluster or its name");
    TEST_ASSERT_EQ(bad, 0u, "each step before");
}

/* The one file of a hive is a newer system's, and the length its folder gives for it reads short
 * once: it seems too short to be a hive, so nothing would hold a save from writing over it. */
static void test_fat32_hive_length_read_wrong(void)
{
    static struct hx_fixture h;
    static uint8_t was[4096], now[4096];
    struct fat32_dirent_loc loc;
    uint8_t held = 9, stale = 9;
    uint32_t nth, fired = 0, bad = 0;

    TEST_KLOG_SUPPRESS("hive");
    for (nth = 0; nth < 8u; nth++) {
        if (hx_open(&h) != 0)
            return;
        bad += hx_save(&h, 'O') != 0;
        (void)vfs_unlink(h.log[0]);
        (void)vfs_unlink(h.log[1]);
        hx_set_version(h.hive, 99u);
        bad += hx_read(h.hive, 0, sizeof(was), was) != (int)sizeof(was);
        bad += fat32_dir_lookup(h.fx.vol, FX_ROOT_CLUSTER, h.hive + 3, &loc) != 1;
        fx_cold(&h.fx);
        h.fx.wrong_lba = cluster_to_sector(h.fx.vol, loc.cluster) + loc.byte_offset / 512u;
        h.fx.wrong_at = loc.byte_offset % 512u + 29u;       /* the length's second byte */
        h.fx.wrong_skip = nth;
        TEST_ASSERT(hx_save(&h, 'R') != 0, "a save over a newer system's hive is refused");
        fired += h.fx.wrong_lba == 0;
        h.fx.wrong_lba = 0;
        h.fx.wrong_skip = 0;
        fx_cold(&h.fx);
        bad += hx_read(h.hive, 0, sizeof(now), now) != (int)sizeof(now);
        TEST_ASSERT(__builtin_memcmp(was, now, sizeof(was)) == 0, "and the hive is as it was");
        (void)hx_load(&h, &held, &stale);
        TEST_ASSERT(held != 0, "and still held at the next start");
        hx_close(&h);
    }
    TEST_ASSERT(fired >= 2u, "with a listing read wrong in turn");
    TEST_ASSERT_EQ(bad, 0u, "each step before");
}

/* The file a cut save made of its own is all there is of the hive, and a setting in it reads wrong
 * once, so it seems no hive. Replacing it frees its name for a moment, in a write of its own on
 * this file system: the save reads it again, finds that it differs, and refuses. */
static void test_fat32_hive_only_its_own_file(void)
{
    static struct hx_fixture h;
    uint8_t held = 9, stale = 9;
    char own[24];
    uint32_t p;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    hx_new_path(&h, own);
    TEST_ASSERT(hx_save(&h, 'O') == 0 && hx_save(&h, 'P') == 0, "two saves");
    p = hx_log_at(&h, 0) == 'P' ? 0 : 1u;
    TEST_ASSERT(vfs_rename(h.log[p], own) == 0 && vfs_unlink(h.log[1u - p]) == 0 && vfs_unlink(h.hive) == 0,
                "of which only that file is left");
    TEST_ASSERT_EQ(hx_load(&h, &held, &stale), 'P', "it loads");
    (void)registry_test_hive_misread(2u, HIVE_PAGE_SIZE + HX_VALUE_AT);     /* its first pages, then all of it */
    TEST_ASSERT(hx_save(&h, 'Q') == 0, "a save that reads it wrong once reads it again, and goes on");
    TEST_ASSERT_EQ(registry_test_hive_misread(0, 0), 0u, "it did read it");
    TEST_ASSERT(hx_at(h.hive) == 'Q' && vfs_name_state(own) == VFS_NAME_ABSENT, "the file is gone");
    TEST_ASSERT_EQ(hx_load(&h, &held, &stale), 'Q', "and the new state loads");
    hx_close(&h);
}

/* A hive put back from another system with the number of the journal beside it, but other
 * settings, is saved again in full: the number alone does not say the journal holds it. */
static void test_fat32_hive_put_back_same_number(void)
{
    static struct hx_fixture h;
    static uint8_t was[HX_FILE];
    static uint8_t page[HIVE_PAGE_SIZE];
    hive_log_header_t *log = (hive_log_header_t *)page;
    uint8_t held = 9, stale = 9;
    uint32_t i, mark;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(hx_save(&h, 'O') == 0 && hx_read(h.hive, 0, HX_FILE, was) == (int)HX_FILE, "a hive, of which a copy");
    TEST_ASSERT(vfs_unlink(h.hive) == 0 && vfs_unlink(h.log[0]) + vfs_unlink(h.log[1]) <= 0,
                "and its files gone");
    TEST_ASSERT(hx_save(&h, 'Q') == 0, "another hive made in their place, with the same number");
    TEST_ASSERT(hx_write(h.hive, 0, HX_FILE, was) == (int)HX_FILE && hx_load(&h, &held, &stale) == 'O',
                "the copy put back over it loads");
    TEST_ASSERT_EQ(hx_save(&h, 'O'), 0, "and is saved unchanged");
    TEST_ASSERT(vfs_unlink(h.hive) == 0 && hx_load(&h, &held, &stale) == 'O',
                "so with the hive lost its settings, not the other's, load");

    TEST_ASSERT(hx_save(&h, 'P') == 0 && hx_save(&h, 'R') == 0, "two saves more");
    TEST_ASSERT(hx_read(h.hive, 0, HX_FILE, was) == (int)HX_FILE && hx_save(&h, 'S') == 0,
                "a copy of the hive kept, and a save over it");
    TEST_ASSERT(hx_write(h.hive, 0, HX_FILE, was) == (int)HX_FILE && hx_load(&h, &held, &stale) == 'R',
                "the copy put back beside the older journal that holds it");
    TEST_ASSERT_EQ(hx_save(&h, 'R'), 0, "and saved unchanged");
    TEST_ASSERT(vfs_unlink(h.hive) == 0 && hx_load(&h, &held, &stale) == 'R',
                "so with the hive lost it, not the newer journal's state, loads");

    TEST_ASSERT_EQ(hx_save(&h, 'U'), 0, "a save");
    i = hx_log_at(&h, 0) == 'U' ? 0 : 1u;
    TEST_ASSERT(hx_read(h.log[i], 0, HIVE_PAGE_SIZE, page) == (int)HIVE_PAGE_SIZE &&
                    hx_read(h.hive, 0, HX_FILE, was) == (int)HX_FILE,
                "the newest journal's header and its hive");
    log->sequence += 2u;
    mark = log->installed;
    log->checksum = log->installed = 0;
    log->checksum = kcrc32(page, HIVE_PAGE_SIZE);
    log->installed = mark;
    TEST_ASSERT(hx_save(&h, 'T') == 0 && hx_write(h.log[i], 0, HIVE_PAGE_SIZE, page) == (int)HIVE_PAGE_SIZE,
                "a save, then that journal's header given a number above it, as a cut header write leaves one");
    TEST_ASSERT(hx_write(h.hive, 0, HX_FILE, was) == (int)HX_FILE && hx_load(&h, &held, &stale) == 'U',
                "the hive before put back loads");
    TEST_ASSERT_EQ(hx_save(&h, 'U'), 0, "and is saved unchanged");
    TEST_ASSERT(vfs_unlink(h.hive) == 0 && hx_load(&h, &held, &stale) == 'U',
                "so with the hive lost it still loads");
    hx_close(&h);
}

/* A hive file put back by hand stays: no journal made before a save that was finished goes
 * over it, nor one whose own mark was lost in a crash, once a start has loaded the hive.
 * The next save has a higher number than any copy there is. */
static void test_fat32_hive_put_back(void)
{
    static struct hx_fixture h;
    static uint8_t was[HX_FILE];
    static const uint32_t no = 0;
    const uint32_t at = (uint32_t)__builtin_offsetof(hive_log_header_t, installed);
    struct vfs_node *by[2];
    int slot[2];
    uint32_t i, mark = 0, mark2 = 0;
    uint64_t before = 0, after = 0;
    char c = 0, own[24];
    uint8_t held = 9, stale = 9;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT_EQ(hx_save(&h, 'O'), 0, "a hive");
    TEST_ASSERT_EQ(hx_read(h.hive, 0, HX_FILE, was), (int)HX_FILE, "of which someone keeps a copy");
    registry_test_hive_stop_after_journal();
    TEST_ASSERT(hx_save(&h, 'P') != 0, "a save cut short when its journal is written");
    TEST_ASSERT_EQ(hx_load(&h, &held, &stale), 'P', "loads");
    registry_test_hive_stop_after_journal();
    TEST_ASSERT(hx_save(&h, 'x') != 0 && hx_read(h.log[0], HIVE_PAGE_SIZE + HX_VALUE_AT, 1u, &c) == 1, "the next too");
    i = c == 'x' ? 0 : 1u;
    TEST_ASSERT(hx_write(h.log[i], HIVE_PAGE_SIZE + HX_VALUE_AT, 1u, "y") == 1 &&
                    hx_load(&h, &held, &stale) == 'x' && held == 0 && stale == 1,
                "and with that journal only half written it loads from the file the save made first");
    hx_new_path(&h, own);
    TEST_ASSERT(vfs_unlink(own) == 0 && hx_load(&h, &held, &stale) == 'P' && held == 0 && stale == 1,
                "with that file gone too, the one before still loads");
    TEST_ASSERT_EQ(hx_save(&h, 'Q'), 0, "then a save that is finished");
    TEST_ASSERT_EQ(hx_write(h.hive, 0, HX_FILE, was), (int)HX_FILE, "the copy is put back");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'O' && held == 0 && stale == 0, "and is what loads");

    TEST_ASSERT_EQ(hx_save(&h, 'R'), 0, "a save over it");
    for (i = 0; i < 2u; i++)
        TEST_ASSERT_EQ(hx_write(h.log[i], at, 4u, &no), 4, "whose mark in the journals is lost");
    for (i = 0; i < 2u; i++) {
        /* READ for one that is open: it lets others read only. */
        by[i] = vfs_open_node(h.log[i], VFS_O_READ | VFS_O_SHARE_EXACT | 0x100u, &slot[i], NULL, NULL);
        TEST_ASSERT(by[i] != NULL, "a program has each open");
    }
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'R' && held == 0 && stale == 1,
                "the hive loads, to be saved since no mark could be made");
    for (i = 0; i < 2u; i++)
        if (by[i])
            (void)vfs_close_slot(by[i], slot[i]);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'R' && held == 0 && stale == 0, "loads");
    TEST_ASSERT(hx_read(h.log[0], at, 4u, &mark) == 4 && hx_read(h.log[1], at, 4u, &mark2) == 4 &&
                    mark == HIVE_LOG_INSTALLED && mark2 == HIVE_LOG_INSTALLED, "which marks both journals");
    i = hx_log_at(&h, 0) == 'R' ? 0 : 1u;
    mark ^= 1u;
    TEST_ASSERT_EQ(hx_write(h.log[i], at, 4u, &mark), 4, "one bit of the newest journal's mark goes bad");
    TEST_ASSERT_EQ(hx_write(h.hive, 0, HX_FILE, was), (int)HX_FILE, "the copy is put back once more");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'O' && held == 0 && stale == 0, "and is what loads");

    TEST_ASSERT(hx_save(&h, 'S') == 0 && hx_save(&h, 'T') == 0 &&
                    hx_read(h.hive, (uint32_t)__builtin_offsetof(hive_header_t, sequence), 8u, &before) == 8,
                "two saves more");
    TEST_ASSERT_EQ(hx_write(h.hive, 0, HX_FILE, was), (int)HX_FILE, "the copy is put back, beside both journals");
    TEST_ASSERT(hx_save(&h, 'U') == 0 &&
                    hx_read(h.hive, (uint32_t)__builtin_offsetof(hive_header_t, sequence), 8u, &after) == 8 &&
                    before > 1u && after > before, "a save has a higher number than the journals had");

    /* The only mark of a save that finished goes bad with its journal. */
    TEST_ASSERT_EQ(hx_read(h.hive, 0, HX_FILE, was), (int)HX_FILE, "a copy of the hive of now");
    registry_test_hive_stop_after_journal();
    TEST_ASSERT(hx_save(&h, 'V') != 0 && hx_save(&h, 'W') == 0, "a save cut short, and one that finishes");
    i = hx_log_at(&h, 0) == 'W' ? 0 : 1u;
    TEST_ASSERT(hx_log_at(&h, i) == 'W' && hx_log_at(&h, 1u - i) == 'V', "each has a journal");
    TEST_ASSERT(hx_write(h.hive, 0, HX_FILE, was) == (int)HX_FILE && hx_write(h.log[i], 0, 4u, &no) == 4,
                "the copy is put back, and the newest journal is damaged");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'U' && held == 0 && stale == 0, "the copy is what loads");

    /* The last number a save may take is taken, and ranked over the hive it was made beside. */
    TEST_ASSERT_EQ(hx_read(h.hive, 0, HIVE_HEADER_SIZE, was), (int)HIVE_HEADER_SIZE, "the header");
    ((hive_header_t *)was)->sequence = HIVE_SEQUENCE_MAX - 1u;
    ((hive_header_t *)was)->checksum = 0;
    ((hive_header_t *)was)->checksum = kcrc32(was, HIVE_HEADER_SIZE);
    TEST_ASSERT_EQ(hx_write(h.hive, 0, HIVE_HEADER_SIZE, was), (int)HIVE_HEADER_SIZE, "one number from the end");
    TEST_ASSERT(hx_save(&h, 'X') == 0 && hx_save(&h, 'Y') != 0, "a save takes the last number, and the next fails");
    {
        /* The journal of that number, its mark off as a cut save leaves it: a save that has no
         * number puts no mark on it either. */
        static uint8_t log_was[HX_FILE], log_now[HX_FILE];
        const uint32_t x = hx_log_at(&h, 0) == 'X' ? 0 : 1u;
        const uint32_t off = 0;
        int got;

        TEST_ASSERT(hx_log_at(&h, x) == 'X' &&
                        hx_write(h.log[x], (uint32_t)__builtin_offsetof(hive_log_header_t, installed), 4u, &off) == 4,
                    "the journal of the last number, its mark taken off");
        got = hx_read(h.log[x], 0, HX_FILE, log_was);
        TEST_ASSERT(got > 0 && hx_save(&h, 'Y') != 0 && hx_read(h.log[x], 0, HX_FILE, log_now) == got &&
                        __builtin_memcmp(log_was, log_now, (uint32_t)got) == 0,
                    "a save with no number left writes nothing, not even the mark");
    }
    TEST_ASSERT(hx_write(h.hive, 0, 4u, &no) == 4 && hx_load(&h, &held, &stale) == 'X' && held == 0 && stale == 1,
                "with the hive damaged its journal of that number loads");
    TEST_ASSERT(hx_save(&h, 'X') != 0, "and is not saved over");

    /* No number is left for a save. */
    TEST_ASSERT_EQ(hx_read(h.hive, 0, HIVE_HEADER_SIZE, was), (int)HIVE_HEADER_SIZE, "the header");
    ((hive_header_t *)was)->magic = HIVE_MAGIC;
    ((hive_header_t *)was)->sequence = ~0ull - 1u;
    ((hive_header_t *)was)->checksum = 0;
    ((hive_header_t *)was)->checksum = kcrc32(was, HIVE_HEADER_SIZE);
    TEST_ASSERT_EQ(hx_write(h.hive, 0, HIVE_HEADER_SIZE, was), (int)HIVE_HEADER_SIZE, "with the last but one");
    TEST_ASSERT(hx_save(&h, 'Z') != 0 && hx_load(&h, &held, &stale) == 'X', "a save fails, and the hive is as it was");
    hx_close(&h);
}

/* A backup an earlier build left that cannot be read may be newer than every other copy: the
 * hive is held while it cannot be read. A save needs no slot of another's open: a backup it
 * can read but not delete stays for the next save. */
static void test_fat32_hive_needs_its_backup(void)
{
    static struct hx_fixture h;
    static uint8_t file[HX_FILE];
    struct vfs_node *n, *by[VFS_MAX_HANDLES];
    int slots[VFS_MAX_HANDLES];
    char keep[24];
    uint8_t held = 9, stale = 9;
    uint32_t i, active = 0;
    int slot = -1;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(hx_save(&h, 'O') == 0 && hx_save(&h, 'P') == 0, "two saves");
    TEST_ASSERT(hx_read(h.hive, 0, HX_FILE, file) == (int)HX_FILE && hx_write(h.bak, 0, HX_FILE, file) == (int)HX_FILE,
                "a backup an earlier build left");
    n = vfs_open_node(h.bak, VFS_O_READ | VFS_O_SHARE_EXACT | 0x100u, &slot, NULL, NULL);
    TEST_ASSERT(n != NULL, "a program has the backup open");
    TEST_ASSERT(hx_save(&h, 'Q') == 0 && hx_at(h.hive) == 'Q', "and a save succeeds");
    TEST_ASSERT_EQ(vfs_name_state(h.bak), VFS_NAME_PRESENT, "leaving the backup it could not delete");
    if (n)
        (void)vfs_close_slot(n, slot);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'Q' && held == 0 && stale == 0, "which loads");
    TEST_ASSERT(hx_save(&h, 'R') == 0 && vfs_name_state(h.bak) == VFS_NAME_ABSENT, "and the next deletes it");

    memcpy(keep, h.bak, 12);
    memcpy(keep + 12, ".kept1", 7);
    TEST_ASSERT(hx_read(h.hive, 0, HX_FILE, file) == (int)HX_FILE && hx_write(h.bak, 0, HX_FILE, file) == (int)HX_FILE,
                "another backup an earlier build left");
    n = vfs_open_node(h.bak, VFS_O_READ | VFS_O_SHARE_EXACT, &slot, NULL, NULL);
    TEST_ASSERT(n != NULL, "a program has the backup open and lets nobody read it");
    TEST_ASSERT(hx_save(&h, 'x') != 0 && hx_at(h.hive) == 'R',
                "a save fails beside a whole hive: the backup may have a higher number than any save it makes");
    if (n)
        (void)vfs_close_slot(n, slot);
    TEST_ASSERT(hx_at(h.bak) == 'R' && vfs_name_state(keep) == VFS_NAME_ABSENT,
                "and the backup it could not read is where it was");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'R' && held == 0 && hx_save(&h, 'S') == 0 &&
                    vfs_name_state(h.bak) == VFS_NAME_ABSENT, "once it reads, a save succeeds and deletes it");

    TEST_ASSERT(hx_read(h.hive, 0, HX_FILE, file) == (int)HX_FILE && hx_write(h.bak, 0, HX_FILE, file) == (int)HX_FILE,
                "a third backup an earlier build left");
    hx_set_version(h.hive, 0);
    hx_unreadable(&h, h.bak);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'S' && held == 1, "a damaged hive beside an unreadable backup is held");
    hx_unreadable(&h, (const char *)0);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'S' && held == 0 && hx_save(&h, 'S') == 0, "and not once it reads");

    n = vfs_open(h.hive, VFS_O_READ);
    TEST_ASSERT(n != NULL, "the hive is open");
    if (n) {
        TEST_ASSERT(hx_load(&h, &held, &stale) == 'S', "while it loads");
        for (i = 1u; i < VFS_MAX_HANDLES; i++)
            active += n->open_handles[i].active ? 1u : 0u;
        TEST_ASSERT(n->open_handles[0].active && active == 0u, "which gives back its own place, not that one's");
        vfs_close(n);
    }

    /* Every place a file has for an open taken: the hive is in use, not damaged. */
    for (i = active = 0; i < VFS_MAX_HANDLES; i++) {
        by[i] = vfs_open_node(h.hive, VFS_O_READ, &slots[i], NULL, NULL);
        active += by[i] ? 1u : 0u;
    }
    TEST_ASSERT_EQ(active, (uint32_t)VFS_MAX_HANDLES, "programs have the hive open in every place there is");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'S' && held == 1 && h.kept == 0, "its journal loads, held");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'S' && held == 1 && h.kept == 0,
                "at the next start too: a file in use is not one that fails to read");
    TEST_ASSERT(hx_save(&h, 'T') != 0 && vfs_name_state(h.hive) == VFS_NAME_PRESENT,
                "no save is made, and the hive is not set aside");
    for (i = 0; i < VFS_MAX_HANDLES; i++)
        if (by[i])
            (void)vfs_close_slot(by[i], slots[i]);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'S' && held == 0 && h.kept == 0, "once they close the hive loads");
    hx_close(&h);
}

/* A backup of a newer format says a newer system has had the hive: like any file of the hive that
 * is another system's, it holds the hive (Q180), and no save takes it away. */
static void test_fat32_hive_newer_backup_is_kept(void)
{
    static struct hx_fixture h;
    static uint8_t file[HX_FILE];
    char keep[24];
    uint32_t version = 0;
    uint8_t held = 9, stale = 9;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(hx_save(&h, 'O') == 0 && hx_save(&h, 'P') == 0, "two saves");
    TEST_ASSERT(hx_read(h.hive, 0, HX_FILE, file) == (int)HX_FILE && hx_write(h.bak, 0, HX_FILE, file) == (int)HX_FILE,
                "a backup an earlier build left");
    hx_set_version(h.bak, HIVE_VERSION + 1u);
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'P' && held == 1,
                "beside a backup of a newer format the hive loads, held");
    memcpy(keep, h.bak, 12);
    memcpy(keep + 12, ".kept1", 7);
    TEST_ASSERT(hx_save(&h, 'Q') != 0 && hx_save(&h, 'P') != 0, "no save is made, changed or not");
    TEST_ASSERT(hx_read(h.bak, 4u, 4u, &version) == 4 && version == HIVE_VERSION + 1u && hx_at(h.bak) == 'P' &&
                    vfs_name_state(keep) == VFS_NAME_ABSENT,
                "and it is kept as it was, where it was");

    hx_set_version(h.hive, HIVE_VERSION + 1u);
    hx_unreadable(&h, h.hive);
    h.fx.fail_read_lba += HIVE_PAGE_SIZE / 512u;
    for (version = 0; version < 3u; version++)
        (void)hx_load(&h, &held, &stale);
    TEST_ASSERT(held == 1 && h.kept == 0 && vfs_name_state(h.hive) == VFS_NAME_PRESENT,
                "a hive of a newer format with a bad place in it is held, and stays where it is");
    hx_close(&h);
}

/* The hive cannot be read for the first time, and one read of the note gives an older one that
 * named it: the hive keeps its name, held. */
static void test_fat32_hive_note_one_wrong_read(void)
{
    static struct hx_fixture h;
    static uint8_t older[512];
    char note[24];
    uint32_t said[3] = { 0x55474552u, 1u << HIVE_COPY_LOG2, 0 };
    uint8_t held = 9, stale = 9;
    uint64_t lba;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    memcpy(note, h.hive, 8);
    memcpy(note + 8, ".unread", 8);
    TEST_ASSERT(hx_save(&h, 'O') == 0 && hx_save(&h, 'P') == 0, "two saves");
    said[2] = kcrc32(said, 8u);
    TEST_ASSERT_EQ(hx_write(note, 0, sizeof(said), said), (int)sizeof(said), "a journal was not read last time");
    lba = hx_sector_at(&h, note, 0);
    TEST_ASSERT(lba != FX_NO_FAULT, "the note has a sector");
    if (lba == FX_NO_FAULT) { hx_close(&h); return; }
    memcpy(older, h.fx.disk + lba * 512u, 512u);
    said[1] = 1u << HIVE_COPY_MAIN;
    said[2] = kcrc32(said, 8u);
    memcpy(older, said, sizeof(said));
    hx_unreadable(&h, h.hive);
    h.fx.wrong_from = older;
    h.fx.wrong_lba = lba;
    TEST_ASSERT(hx_load(&h, &held, &stale) == 'P' && held == 1 && h.kept == 0, "the hive is held, its name its own");
    TEST_ASSERT_EQ(h.fx.wrong_lba, 0u, "though one read of the note named it");
    hx_unreadable(&h, (const char *)0);
    TEST_ASSERT_EQ(vfs_name_state(h.hive), VFS_NAME_PRESENT, "and still there");
    hx_close(&h);
}

/* What is wrong with the disk where a file is not in use, or with the memory, is not held
 * against the file. */
static void test_fat32_hive_reads_what_it_uses(void)
{
    enum { LONG = 16384 };      /* the hive has two pages, its journal one more */
    static struct hx_fixture h;
    static uint8_t junk[LONG];
    char note[24];
    uint8_t held = 9, stale = 9;
    uint32_t i, noted = 0;

    if (hx_open_sized(&h, 8u) != 0)     /* one read takes a page */
        return;
    TEST_KLOG_SUPPRESS("hive");
    memcpy(note, h.hive, 8);
    memcpy(note + 8, ".unread", 8);
    memset(junk, 'j', sizeof(junk));
    TEST_ASSERT(hx_write(h.hive, 0, LONG, junk) == LONG && hx_write(h.log[0], 0, LONG, junk) == LONG,
                "two files longer than what is put in them");
    TEST_ASSERT_EQ(hx_save(&h, 'O'), 0, "a hive");
    for (i = 0; i < 2u; i++) {
        hx_unreadable(&h, i ? h.log[0] : h.hive);
        h.fx.fail_read_lba += (2u + i) * HIVE_PAGE_SIZE / 512u;
        TEST_ASSERT(hx_load(&h, &held, &stale) == 'O' && held == 0 && stale == 0, "loads with a bad place behind it");
        if (i == 0) {
            h.fx.fail_read_lba -= 1u;
            TEST_ASSERT(hx_load(&h, &held, &stale) == 'O' && held == 0, "also in the last page it uses");
            h.fx.fail_read_lba += 1u;
        }
        h.fx.fail_read_lba -= (2u + i) * HIVE_PAGE_SIZE / 512u;
        TEST_ASSERT(hx_load(&h, &held, &stale) == 'O' && held == 1, "and is held for one inside");
        hx_unreadable(&h, (const char *)0);
        TEST_ASSERT(hx_load(&h, &held, &stale) == 'O' && held == 0, "which is forgotten once it reads");
    }

    for (i = 1u; i < 24u; i++) {
        fx_cold(&h.fx);
        kmalloc_fail_countdown_set(i);
        (void)hx_load(&h, &held, &stale);
        kmalloc_fail_countdown_clear();
        noted += vfs_name_state(note) == VFS_NAME_ABSENT ? 0u : 1u;
    }
    TEST_ASSERT_EQ(noted, 0u, "a start short of memory blames no file");
    hx_close(&h);
}

/* A name is absent only once its folder was read to the end without it: a hive
 * whose folder cannot be read is not missing, so no older copy replaces it. */
static void test_fat32_unread_folder_is_not_a_missing_name(void)
{
    static struct hx_fixture h;
    char sub[] = "Z:\\Sub\\H.HIV", dir[] = "Z:\\Sub", below[] = "Z:\\A.HIV\\X", none[] = "Z:\\Gone\\H.HIV";
    char top[] = "Z:\\";
    uint8_t held = 9, stale = 9;
    struct vfs_node *root;

    if (hx_open(&h) != 0)
        return;
    sub[0] = dir[0] = below[0] = none[0] = top[0] = h.hive[0];
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT_EQ(vfs_name_state(h.hive), VFS_NAME_ABSENT, "a name in no listing is absent");
    TEST_ASSERT(hx_save(&h, 'O') == 0 && vfs_create(dir, VFS_DIRECTORY) == 0, "a hive and a folder");
    TEST_ASSERT_EQ(vfs_name_state(h.hive), VFS_NAME_PRESENT, "it is there");
    TEST_ASSERT_EQ(vfs_name_state(top), VFS_NAME_PRESENT, "and so is the root");
    root = vfs_open(top, VFS_O_READ);
    TEST_ASSERT(root != NULL, "which opens");
    if (root) {
        TEST_ASSERT_EQ(root->ops->name_state(root, "sub"), VFS_NAME_PRESENT, "and lists the folder");
        TEST_ASSERT_EQ(root->ops->name_state(root, "gone"), VFS_NAME_ABSENT, "and not another name");
        (void)vfs_close(root);
    }
    TEST_ASSERT_EQ(vfs_name_state(sub), VFS_NAME_ABSENT, "nothing is in the folder");
    TEST_ASSERT_EQ(vfs_name_state(none), VFS_NAME_ABSENT, "nor in a folder that is not there");
    TEST_ASSERT_EQ(vfs_name_state(below), VFS_NAME_ABSENT, "nor inside a file");
    fx_cold(&h.fx);
    fat32_dir_index_release(h.fx.vol);
    h.fx.fail_read_lba = cluster_to_sector(h.fx.vol, FX_ROOT_CLUSTER);
    h.fx.fail_read_once = 0;
    TEST_ASSERT(vfs_open(h.hive, VFS_O_READ) == NULL, "with the root unreadable the file does not open");
    TEST_ASSERT_EQ(vfs_name_state(h.hive), VFS_NAME_UNKNOWN, "and nobody can say it is missing");
    TEST_ASSERT_EQ(vfs_name_state(sub), VFS_NAME_UNKNOWN, "nor what a folder in it holds");
    TEST_ASSERT(hx_load(&h, &held, &stale) == 0 && held == 1, "so a tree with no hive loaded is held");
    h.fx.fail_read_lba = FX_NO_FAULT;
    fx_cold(&h.fx);
    TEST_ASSERT_EQ(vfs_name_state(h.hive), VFS_NAME_PRESENT, "it is there once the root reads");
    hx_close(&h);
    TEST_ASSERT_EQ(vfs_name_state(h.hive), VFS_NAME_UNKNOWN, "a volume that is not mounted says nothing");
}

/* A tree no load would take is not saved, and the last hive is kept: one past
 * the longest payload, and one nested past the deepest key a load reads. */
static void test_fat32_hive_save_keeps_to_load_limits(void)
{
    static struct hx_fixture h;
    static reg_key_t chain[HIVE_MAX_PARSE_DEPTH + 2u];
    const uint32_t count = HIVE_MAX_DATA_SIZE / REG_MAX_VALUE_SIZE + 1u;
    const uint64_t pages = ((uint64_t)count * sizeof(reg_value_t) + 4095u) / 4096u;
    reg_value_t *vals;
    uint32_t i;

    if (hx_open(&h) != 0)
        return;
    TEST_KLOG_SUPPRESS("hive");
    (void)registry_test_unlocked_reads();
    TEST_ASSERT_EQ(hx_save(&h, 'O'), 0, "a hive");
    TEST_ASSERT_EQ(registry_test_unlocked_reads(), 0u, "read under the lock its changes are made under");
    memset(chain, 0, sizeof(chain));
    for (i = 0; i < HIVE_MAX_PARSE_DEPTH + 2u; i++)
        chain[i].name[0] = 'K';
    for (i = 0; i < HIVE_MAX_PARSE_DEPTH; i++) {
        chain[i].children[0] = &chain[i + 1u];
        chain[i].child_count = 1u;
    }
    TEST_ASSERT_EQ(hive_save(&chain[0], h.bak), 0, "a tree as deep as a load reads is saved");
    chain[HIVE_MAX_PARSE_DEPTH].children[0] = &chain[HIVE_MAX_PARSE_DEPTH + 1u];
    chain[HIVE_MAX_PARSE_DEPTH].child_count = 1u;
    TEST_ASSERT_EQ(hive_save(&chain[0], h.hive), -1, "one key deeper is refused");
    TEST_ASSERT_EQ(hx_at(h.hive), 'O', "and the last hive kept");

    vals = (reg_value_t *)pmm_alloc_run(pages);
    TEST_ASSERT_NOT_NULL(vals, "memory for a large tree");
    if (vals) {
        memset(vals, 0, pages * 4096u);
        for (i = 0; i < count; i++) {
            vals[i].type = REG_BINARY;
            vals[i].data_size = REG_MAX_VALUE_SIZE;
            vals[i].next = i + 1u < count ? &vals[i + 1u] : (reg_value_t *)0;
        }
        memset(&chain[0], 0, sizeof(chain[0]));
        chain[0].values = vals;
        chain[0].value_count = count;
        TEST_ASSERT_EQ(hive_save(&chain[0], h.hive), -1, "a tree longer than a load reads is refused");
        TEST_ASSERT_EQ(hx_at(h.hive), 'O', "and the last hive kept");
        pmm_free_run(vals, pages);
    }
    hx_close(&h);
}

void test_register_fat32(void)
{
    test_suite_register_cat("FAT32: an unreadable FAT keeps the chain",
                            test_fat32_unreadable_fat_keeps_chain, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a failed write past the end keeps the size",
                            test_fat32_failed_write_past_end_keeps_size, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a listing past an unreadable FAT is an error",
                            test_fat32_listing_unreadable_fat_is_error, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an open node survives another listing",
                            test_fat32_open_node_survives_other_listing, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a half-linked cluster stays allocated",
                            test_fat32_half_linked_cluster_stays_allocated, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an open node keeps its directory",
                            test_fat32_open_node_keeps_its_directory, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an unreadable directory is an error",
                            test_fat32_unreadable_dir_is_error, TEST_CAT_FS);
    test_suite_register_cat("FAT32: LFN run crossing a directory cluster",
                            test_fat32_lfn_run_crossing_cluster, TEST_CAT_FS);
    test_suite_register_cat("FAT32: LFN run longer than one cluster",
                            test_fat32_lfn_run_longer_than_cluster, TEST_CAT_FS);
    test_suite_register_cat("FAT32: numeric tail follows a short base",
                            test_fat32_short_tail_follows_base, TEST_CAT_FS);
    test_suite_register_cat("FAT32: stale bytes after the terminator",
                            test_fat32_stale_bytes_after_terminator, TEST_CAT_FS);
    test_suite_register_cat("FAT32: extension zeroed on disk before its link",
                            test_fat32_extension_zeroed_on_disk_before_link,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: failed FAT link retains the cluster",
                            test_fat32_failed_link_retains_cluster, TEST_CAT_FS);
    test_suite_register_cat("FAT32: self-looping directory chain is refused intact",
                            test_fat32_cycle_self_loop, TEST_CAT_FS);
    test_suite_register_cat("FAT32: two-cluster directory cycle is refused intact",
                            test_fat32_cycle_two_clusters, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a cyclic directory chain ends the listing, size update and lookup",
                            test_fat32_dir_walk_self_loop, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a two-cluster directory cycle ends them too",
                            test_fat32_dir_walk_two_clusters, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a full listing stops reading the directory",
                            test_fat32_full_listing_stops_reading, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an empty listing is cached like any other",
                            test_fat32_empty_listing_is_cached, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an overwrite inside a file keeps the listing",
                            test_fat32_overwrite_keeps_listing, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an append updates the size where the entry is",
                            test_fat32_append_updates_size_in_place, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a size update moves the one sector holding the entry",
                            test_fat32_size_update_moves_one_sector, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a read near 4 GiB is cut at the end of the file",
                            test_fat32_read_cut_near_4gib, TEST_CAT_FS);
    test_suite_register_cat("FAT32: the allocator keeps its hint without FSInfo",
                            test_fat32_alloc_uses_hint_without_fsinfo, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a size waits for the links of a failed write",
                            test_fat32_size_waits_for_links_of_failed_write, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a long directory lists and opens every entry",
                            test_fat32_long_directory_lists_and_opens_all, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a selective cleanup reads each part of the directory once",
                            test_fat32_selective_cleanup_reads_each_part_once, TEST_CAT_FS);
    test_suite_register_cat("FAT32: five readers in a contiguous file walk no links",
                            test_fat32_five_readers_walk_no_links, TEST_CAT_FS);
    test_suite_register_cat("FAT32: two readers in a fragmented file walk only their own links",
                            test_fat32_two_readers_in_a_fragmented_file, TEST_CAT_FS);
    test_suite_register_cat("FAT32: five readers in a fragmented file walk only their own links",
                            test_fat32_five_readers_in_a_fragmented_file, TEST_CAT_FS);
    test_suite_register_cat("FAT32: eight readers in a fragmented file walk only their own links",
                            test_fat32_eight_readers_in_a_fragmented_file, TEST_CAT_FS);
    test_suite_register_cat("FAT32: full-path opens in a long subdirectory read two windows each",
                            test_fat32_path_opens_in_a_long_subdirectory, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a listing interleaved with lookups reads two windows a step",
                            test_fat32_listing_interleaved_with_lookups, TEST_CAT_FS);
    test_suite_register_cat("FAT32: truncating opens in a long subdirectory keep its index",
                            test_fat32_truncating_opens_keep_the_index, TEST_CAT_FS);
    test_suite_register_cat("FAT32: after deletes a listing with lookups still jumps to its window",
                            test_fat32_listing_after_deletes_with_lookups, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a delete in a part-built index still lets the listing index on",
                            test_fat32_delete_in_partial_index_then_listing, TEST_CAT_FS);
    test_suite_register_cat("FAT32: two long directories listed in turn read each part once",
                            test_fat32_two_listings_in_turn, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a copy that creates elsewhere keeps the source's index",
                            test_fat32_copy_keeps_source_index, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a window starts at its first name, past the deleted ones",
                            test_fat32_window_skips_leading_deletes, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a freed chain is forgotten by the nodes that proved it",
                            test_fat32_freed_chain_is_forgotten, TEST_CAT_FS);
    test_suite_register_cat("FAT32: deleting other files keeps a reader's place in a file",
                            test_fat32_unrelated_frees_keep_reader_place, TEST_CAT_FS);
    test_suite_register_cat("fat32_window_skips_inner_deletes",
                            test_fat32_window_skips_inner_deletes, TEST_CAT_FS);
    test_suite_register_cat("fat32_dir_growth_keeps_reader_place",
                            test_fat32_dir_growth_keeps_reader_place, TEST_CAT_FS);
    test_suite_register_cat("fat32_unrelated_truncate_keeps_reader_place",
                            test_fat32_unrelated_truncate_keeps_reader_place, TEST_CAT_FS);
    test_suite_register_cat("fat32_alias_rename_keeps_other_index",
                            test_fat32_alias_rename_keeps_other_index, TEST_CAT_FS);
    test_suite_register_cat("fat32_failed_publish_keeps_other_index",
                            test_fat32_failed_publish_keeps_other_index, TEST_CAT_FS);
    test_suite_register_cat("fat32_directory_entry_limit",
                            test_fat32_directory_entry_limit, TEST_CAT_FS);
    test_suite_register_cat("fat32_index_needs_no_contiguous_memory",
                            test_fat32_index_needs_no_contiguous_memory, TEST_CAT_FS);
    test_suite_register_cat("fat32_first_write_marks_volume_in_use",
                            test_fat32_first_write_marks_volume_in_use, TEST_CAT_FS);
    test_suite_register_cat("fat32_unreadable_marker_still_marked",
                            test_fat32_unreadable_marker_still_marked, TEST_CAT_FS);
    test_suite_register_cat("fat32_shutdown_flush_marks_in_use_first",
                            test_fat32_shutdown_flush_marks_in_use_first, TEST_CAT_FS);
    test_suite_register_cat("fat32_shutdown_seals_every_mounted_volume",
                            test_fat32_shutdown_seals_every_mounted_volume, TEST_CAT_FS);
    test_suite_register_cat("fat32_failed_marker_tried_once_per_flush",
                            test_fat32_failed_marker_tried_once_per_flush, TEST_CAT_FS);
    test_suite_register_cat("fat32_shutdown_flushes_cache_past_fsinfo_failure",
                            test_fat32_shutdown_flushes_cache_past_fsinfo_failure, TEST_CAT_FS);
    test_suite_register_cat("fat32_clean_marker_keeps_fat1_high_bits",
                            test_fat32_clean_marker_keeps_fat1_high_bits, TEST_CAT_FS);
    test_suite_register_cat("fat32_read_only_mount_seals_without_failure",
                            test_fat32_read_only_mount_seals_without_failure, TEST_CAT_FS);
    test_suite_register_cat("fat32_shutdown_retry_marks_in_use_first",
                            test_fat32_shutdown_retry_marks_in_use_first, TEST_CAT_FS);
    test_suite_register_cat("fat32_stale_marker_sector_keeps_in_use",
                            test_fat32_stale_marker_sector_keeps_in_use, TEST_CAT_FS);
    test_suite_register_cat("fat32_mirror_repair_keeps_marker",
                            test_fat32_mirror_repair_keeps_marker, TEST_CAT_FS);
    test_suite_register_cat("fat32_rename_refuses_unreadable_old_entry",
                            test_fat32_rename_refuses_unreadable_old_entry, TEST_CAT_FS);
    test_suite_register_cat("fat32_chosen_names_do_not_collide",
                            test_fat32_chosen_names_do_not_collide, TEST_CAT_FS);
    test_suite_register_cat("fat32_free_long_chain_without_contiguous_memory",
                            test_fat32_free_long_chain_without_contiguous_memory, TEST_CAT_FS);
    test_suite_register_cat("FAT32: lookups back and forth read two parts of a long directory",
                            test_fat32_lookups_back_and_forth_read_two_parts, TEST_CAT_FS);
    test_suite_register_cat("FAT32: opening a long directory in order reads each part once",
                            test_fat32_ordered_opens_read_each_part_once, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a full listing is kept across deletes",
                            test_fat32_full_listing_kept_across_deletes, TEST_CAT_FS);
    test_suite_register_cat("FAT32: interleaved readers keep their places",
                            test_fat32_interleaved_reads_keep_their_places, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a cleanup that deletes as it lists keeps the listing",
                            test_fat32_cleanup_keeps_the_listing, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a sequential read walks each FAT link once",
                            test_fat32_sequential_read_walks_each_link_once, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a fragmented chain is freed in FAT sector order",
                            test_fat32_free_fragmented_chain_sector_order, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an unreadable FAT sector ends an allocation",
                            test_fat32_alloc_stops_on_unreadable_fat, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a fresh cluster is built in the caller's scratch",
                            test_fat32_fill_fresh_cluster_in_scratch, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an allocation reads an uncached FAT sector once",
                            test_fat32_alloc_reads_fat_sector_once_uncached, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a free count over an unreadable FAT is unknown",
                            test_fat32_free_count_unknown_on_unreadable_fat, TEST_CAT_FS);
    test_suite_register_cat("FAT32: unknown free space is not a full volume",
                            test_fat32_free_bytes_unknown_is_not_full, TEST_CAT_FS);
    test_suite_register_cat("FAT32: freeing a cyclic chain through a stuck cache ends",
                            test_fat32_free_chain_cycle_with_stuck_cache_ends, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an unclean mount recounts the FSInfo free count",
                            test_fat32_untrusted_fsinfo_count_is_recounted, TEST_CAT_FS);
    test_suite_register_cat("FAT32: shrinking a cyclic chain frees nothing",
                            test_fat32_shrink_cyclic_chain_frees_nothing, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a cyclic release counts each cluster once",
                            test_fat32_free_chain_cycle_counts_once, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a free-space scan is kept",
                            test_fat32_free_bytes_keeps_a_scan, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an unreadable dirty marker is dirty",
                            test_fat32_unreadable_dirty_marker_is_dirty, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a half-done FAT update leaves the count unknown",
                            test_fat32_partial_fat_update_unknowns_count, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a mount after a repair takes fsck's count",
                            test_fat32_fsck_count_is_kept_for_mount, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a shrink frees exactly its recorded tail",
                            test_fat32_shrink_frees_recorded_tail, TEST_CAT_FS);
    test_suite_register_cat("FAT32: counting free space corrects a stale hint",
                            test_fat32_count_free_bytes_corrects_hint, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck keeps bad clusters",
                            test_fat32_fsck_keeps_bad_clusters, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck ends on a directory cycle",
                            test_fat32_fsck_directory_cycle_ends, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a half-done update unknowns FSInfo on disk",
                            test_fat32_partial_update_unknowns_fsinfo_on_disk, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a counted free count is not counted again",
                            test_fat32_count_free_bytes_trusts_a_counted_value, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a dirty mount compares the FATs once",
                            test_fat32_dirty_mount_compares_mirrors_once, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a shrink frees a fragmented tail",
                            test_fat32_shrink_frees_fragmented_tail, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck ends on an unreadable directory chain",
                            test_fat32_fsck_unreadable_directory_chain_ends, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck refuses a file and directory collision",
                            test_fat32_fsck_file_directory_collision_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck scans a self-linked directory a few times",
                            test_fat32_fsck_self_linked_directory_scan_bounded, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck reads an unreadable FAT sector once",
                            test_fat32_fsck_unreadable_fat_sector_read_once, TEST_CAT_FS);
    test_suite_register_cat("FAT32: the clean marker waits for FSInfo",
                            test_fat32_clean_marker_waits_for_fsinfo, TEST_CAT_FS);
    test_suite_register_cat("FAT32: runs sort by cluster",
                            test_fat32_runs_sort_orders_by_cluster, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck refuses a directory tail shared with a file",
                            test_fat32_fsck_directory_tail_collision_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck stops a failed walk",
                            test_fat32_fsck_failed_walk_stops, TEST_CAT_FS);
    test_suite_register_cat("FAT32: unread FSInfo withholds the clean marker",
                            test_fat32_unread_fsinfo_withholds_clean_marker, TEST_CAT_FS);
    test_suite_register_cat("FAT32: flush reports an FSInfo failure",
                            test_fat32_flush_reports_fsinfo_failure, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck stops when a loop cannot be cut",
                            test_fat32_fsck_failed_loop_cut_stops, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck ends a chain on a free entry",
                            test_fat32_fsck_ends_chain_on_free_entry, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck stops at a failing last slot",
                            test_fat32_fsck_last_slot_failure_stops, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck refuses a chain shorter than its size",
                            test_fat32_fsck_short_chain_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a bad or reserved link is refused",
                            test_fat32_bad_link_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck stops when a drop cannot be written",
                            test_fat32_fsck_failed_drop_stops, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck refuses a loop cut short of the size",
                            test_fat32_fsck_short_loop_cut_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck keeps a longer second name (shorter first)",
                            test_fat32_fsck_duplicate_shorter_first, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck keeps a longer second name (longer first)",
                            test_fat32_fsck_duplicate_longer_first, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck keeps both sizes over an intact chain (shorter first)",
                            test_fat32_fsck_duplicate_intact_shorter_first, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck keeps both sizes over an intact chain (longer first)",
                            test_fat32_fsck_duplicate_intact_longer_first, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck refuses data with no first cluster",
                            test_fat32_fsck_data_without_first_cluster_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck stops on a failed mirror write",
                            test_fat32_fsck_failed_mirror_write_stops, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an append over a free link is refused",
                            test_fat32_append_over_free_link_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an append over a self link is refused",
                            test_fat32_append_over_self_link_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an append inside a self loop is refused",
                            test_fat32_append_inside_self_loop_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an overwrite inside a cycle is refused",
                            test_fat32_overwrite_inside_cycle_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a growth links before its size",
                            test_fat32_grow_link_before_size, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a growth retried after a failed size",
                            test_fat32_grow_retry_after_failed_size, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a small growth writes one sector",
                            test_fat32_small_grow_writes_one_sector, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an append starts at the cursor",
                            test_fat32_append_starts_at_cursor, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a growth reads the FAT at the end",
                            test_fat32_grow_reads_fat_at_end, TEST_CAT_FS);
    test_suite_register_cat("FAT32: appends beside a delete",
                            test_fat32_append_beside_delete, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an append over a cycle is refused",
                            test_fat32_append_over_cycle_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: growing a file allocates zeros",
                            test_fat32_grow_allocates_zeros, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck name table grows",
                            test_fat32_fsck_names_table_grows, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck keeps a name's place in the largest cluster",
                            test_fat32_fsck_place_in_the_largest_cluster, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck reads no rename record after a failed walk",
                            test_fat32_fsck_failed_walk_reads_no_record, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an fsck repair reaches the device or fails",
                            test_fat32_fsck_repair_reaches_the_device, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a mount remembers that FSInfo takes no write",
                            test_fat32_mount_remembers_a_failed_fsinfo_write, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an invalid first cluster is refused",
                            test_fat32_invalid_first_cluster_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck keeps lost chains allocated",
                            test_fat32_fsck_keeps_lost_chains, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck keeps a torn entry's original chain",
                            test_fat32_fsck_torn_first_cluster_keeps_data, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a torn entry survives a remount",
                            test_fat32_torn_entry_survives_remount, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a kept lost chain marks an unread marker in use",
                            test_fat32_kept_chain_marks_unread_marker, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck compare stops on an unreadable sector",
                            test_fat32_fsck_compare_stops_on_unreadable, TEST_CAT_FS);
    test_suite_register_cat("FAT32: alias tails come from one walk of the directory",
                            test_fat32_alias_tails_from_one_walk, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a base with its own tilde still sees its taken aliases",
                            test_fat32_alias_with_literal_tilde, TEST_CAT_FS);
    test_suite_register_cat("FAT32: out-of-range directory chain is refused intact",
                            test_fat32_chain_out_of_range, TEST_CAT_FS);
    test_suite_register_cat("FAT32: last cluster takes the tightest bound",
                            test_fat32_last_cluster_bound, TEST_CAT_FS);
    test_suite_register_cat("FAT32: BAD link refused, last cluster accepted",
                            test_fat32_bad_link_and_last_cluster, TEST_CAT_FS);
    test_suite_register_cat("FAT32: BPB with a short FAT is refused",
                            test_fat32_bpb_refuses_short_fat, TEST_CAT_FS);
    test_suite_register_cat("FAT32: colliding names reach their own file",
                            test_fat32_colliding_names_reach_their_own_file, TEST_CAT_FS);
    test_suite_register_cat("FAT32: lookup alias rules",
                            test_fat32_lookup_alias_rules, TEST_CAT_FS);
    test_suite_register_cat("FAT32: lookup ignores an unbound run",
                            test_fat32_lookup_ignores_unbound_run, TEST_CAT_FS);
    test_suite_register_cat("FAT32: FSInfo free count bounded by the volume",
                            test_fat32_fsinfo_free_count_bounded, TEST_CAT_FS);
    test_suite_register_cat("FAT32: long-name run sequence rules",
                            test_fat32_lfn_run_sequence_rules, TEST_CAT_FS);
    test_suite_register_cat("FAT32: listing and stat ignore an unbound run",
                            test_fat32_listing_and_stat_ignore_unbound_run, TEST_CAT_FS);
    test_suite_register_cat("FAT32: removal clears a run across clusters",
                            test_fat32_remove_run_across_clusters, TEST_CAT_FS);
    test_suite_register_cat("FAT32: rmdir keeps a directory it cannot read",
                            test_fat32_rmdir_read_failure_keeps_directory, TEST_CAT_FS);
    test_suite_register_cat("FAT32: set_attr uses the file's parent directory",
                            test_fat32_set_attr_uses_parent_directory, TEST_CAT_FS);
    test_suite_register_cat("FAT32: rename rebinds the long name",
                            test_fat32_rename_rebinds_long_name, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck walk read failure keeps a live tail",
                            test_fat32_fsck_walk_read_failure_keeps_live_tail, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck repairs nothing when the FAT is unreadable",
                            test_fat32_fsck_unreadable_fat_repairs_nothing, TEST_CAT_FS);
    test_suite_register_cat("FAT32: read-only fsck reports a stale FAT mirror",
                            test_fat32_fsck_readonly_reports_fat_mirror, TEST_CAT_FS);
    test_suite_register_cat("FAT32: audit rotation replaces a generation across clusters",
                            test_fat32_audit_rotation_replaces_generation_across_clusters, TEST_CAT_FS);
    test_suite_register_cat("FAT32: replace repeatedly",
                            test_fat32_replace_repeatedly, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a replace whose switch did not land needs repair",
                            test_fat32_replace_unflushed_switch_needs_repair, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a rename keeps a name after an unconfirmed removal",
                            test_fat32_rename_keeps_a_name_after_unconfirmed_removal, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a log record survives a failed size check",
                            test_fat32_log_record_survives_a_failed_stat, TEST_CAT_FS);
    test_suite_register_cat("FAT32: create refuses an existing name",
                            test_fat32_create_refuses_existing_name, TEST_CAT_FS);
    test_suite_register_cat("FAT32: failed rename rolls back",
                            test_fat32_failed_rename_rolls_back, TEST_CAT_FS);
    test_suite_register_cat("fat32: directory delete-on-close removes only an empty one",
                            test_fat32_directory_delete_on_close, TEST_CAT_FS);
    test_suite_register_cat("fat32: a read-only volume refuses changing opens",
                            test_fat32_read_only_refuses_changing_opens, TEST_CAT_FS);
    test_suite_register_cat("fat32: a replace keeps hidden and system unless asked",
                            test_fat32_replace_keeps_hidden_and_system, TEST_CAT_FS);
    test_suite_register_cat("fat32: a native overwrite reads its directory in runs",
                            test_fat32_replace_reads_directory_in_runs, TEST_CAT_FS);
    test_suite_register_cat("fat32: a replace reads small clusters in runs",
                            test_fat32_replace_reads_small_clusters_in_runs, TEST_CAT_FS);
    test_suite_register_cat("fat32: a replace walk reads each FAT sector once",
                            test_fat32_replace_walk_reads_fat_once_dirty_cache, TEST_CAT_FS);
    test_suite_register_cat("fat32: a replace walk keeps alternating FAT sectors",
                            test_fat32_replace_walk_alternating_fat_sectors, TEST_CAT_FS);
    test_suite_register_cat("fat32: a replace walk stops at the 2 MiB directory limit",
                            test_fat32_replace_walk_stops_at_directory_limit, TEST_CAT_FS);
    test_suite_register_cat("fat32: a replace walk on fragmented memory keeps 24 FAT sectors",
                            test_fat32_replace_walk_fragmented_memory, TEST_CAT_FS);
    test_suite_register_cat("fat32: an ownership walk with twelve free frames keeps every FAT sector",
                            test_fat32_replace_walk_scarce_frames, TEST_CAT_FS);
    test_suite_register_cat("fat32: an ownership walk whose hash cannot double keeps storing",
                            test_fat32_own_store_failed_growth_keeps_storing, TEST_CAT_FS);
    test_suite_register_cat("fat32: a torn replace write stops writes until a repair",
                            test_fat32_replace_torn_entry_write, TEST_CAT_FS);
    test_suite_register_cat("fat32: a failed replace keeps the file",
                            test_fat32_failed_replace_keeps_file, TEST_CAT_FS);
    test_suite_register_cat("fat32: a replace frees the old chain after a device sync",
                            test_fat32_replace_frees_after_sync, TEST_CAT_FS);
    test_suite_register_cat("fat32: lock-free reads write nothing back and share no buffer",
                            test_fat32_reads_leave_writers_alone, TEST_CAT_FS);
    test_suite_register_cat("fat32: a sealed volume refuses a replace",
                            test_fat32_replace_refused_when_sealed, TEST_CAT_FS);
    test_suite_register_cat("fat32: a replace settles its old chain before a clean marker",
                            test_fat32_replace_reclaim_window, TEST_CAT_FS);
    test_suite_register_cat("fat32: an unverifiable replace write stops writes until repair",
                            test_fat32_replace_unverifiable_write, TEST_CAT_FS);
    test_suite_register_cat("fat32: a replace refuses an ambiguous entry",
                            test_fat32_replace_refuses_ambiguous_entry, TEST_CAT_FS);
    test_suite_register_cat("fat32: native replace and directory delete-on-close",
                            test_fat32_native_replace_and_dir_delete, TEST_CAT_FS);
    test_suite_register_cat("fat32: an 8.3 name and a label are decoded whole in the OEM page",
                            test_fat32_oem_fields_decode_whole, TEST_CAT_FS);
    test_suite_register_cat("ixfs: a lookup in another case keeps the file's own spelling",
                            test_ixfs_lookup_keeps_spelling, TEST_CAT_FS);
    test_suite_register_cat("ixfs: a rename names an open file, and delete-on-close deletes",
                            test_ixfs_rename_names_open_file, TEST_CAT_FS);
    test_suite_register_cat("fat32: names in every script through the native calls",
                            test_fat32_native_unicode_names, TEST_CAT_FS);
    test_suite_register_cat("FAT32: native volume facts from the volume", test_fat32_native_volume_facts,
                            TEST_CAT_FS);
    test_suite_register_cat("VFS: a volume with no facts", test_vfs_volume_info_unsupported, TEST_CAT_FS);
    test_suite_register_cat("FAT32: the serial is BS_VolID", test_fat32_volume_id_at_mount, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a broken root chain is no label", test_fat32_root_label_broken_chain,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a format gives a serial of its own", test_fat32_format_serial_own, TEST_CAT_FS);
    test_suite_register_cat("fat32: write reports only recorded bytes",
                            test_fat32_write_reports_only_recorded_bytes, TEST_CAT_FS);
    test_suite_register_cat("fat32: unlinked first cluster fails the write",
                            test_fat32_unlinked_first_cluster_fails_write, TEST_CAT_FS);
    test_suite_register_cat("FAT32: rollback when the alias is a long name",
                            test_fat32_rollback_alias_is_a_long_name, TEST_CAT_FS);
    test_suite_register_cat("FAT32: rollback of a respelling",
                            test_fat32_rollback_respelling, TEST_CAT_FS);
    test_suite_register_cat("FAT32: dot names are refused",
                            test_fat32_dot_names_are_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck owner scan failure is not clean",
                            test_fat32_fsck_owner_scan_failure_is_not_clean, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck keeps both in a file and directory conflict",
                            test_fat32_fsck_file_directory_conflict, TEST_CAT_FS);
    test_suite_register_cat("FAT32: replace stops on a cold destination read failure",
                            test_fat32_replace_cold_destination_read_failure, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a read failure is not the end of the file", test_fat32_read_failure_is_not_eof,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: replace survives a slot cleanup failure",
                            test_fat32_replace_survives_slot_cleanup_failure, TEST_CAT_FS);
    test_suite_register_cat("FAT32: replace keeps the source if its removal fails",
                            test_fat32_replace_failed_removal_keeps_source, TEST_CAT_FS);
    test_suite_register_cat("fat32: truncate keeps its chain when the directory write fails",
                            test_fat32_truncate_dir_write_failure_keeps_chain, TEST_CAT_FS);
    test_suite_register_cat("fat32: a shrink keeps its tail until the chain cut lands",
                            test_fat32_shrink_keeps_tail_until_cut_lands, TEST_CAT_FS);
    test_suite_register_cat("fat32: a shrink near the largest size keeps its chain",
                            test_fat32_shrink_near_largest_size_keeps_chain, TEST_CAT_FS);
    test_suite_register_cat("FAT32: rename into a hole survives a crash at every write",
                            test_fat32_rename_into_hole_crash_sweep, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a failing directory sector stops no other file",
                            test_fat32_bad_directory_sector_stops_no_other_file, TEST_CAT_FS);
    test_suite_register_cat("FAT32: repair drops the name it can of two",
                            test_fat32_repair_drops_the_name_it_can, TEST_CAT_FS);
    test_suite_register_cat("FAT32: every directory write that fails, for every operation",
                            test_fat32_directory_write_fault_table, TEST_CAT_FS);
    test_suite_register_cat("FAT32: the sector cache keeps what did not land",
                            test_fat32_cache_keeps_what_did_not_land, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a rename waits for what the cache owes",
                            test_fat32_rename_waits_for_what_is_owed, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck drops a name only of one file renamed",
                            test_fat32_fsck_unlike_entries_are_not_one_file, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a failed replace keeps its source", test_fat32_replace_keeps_its_source,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a failed write still owes a sync", test_fat32_failed_write_owes_a_sync,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a failed size leaves one entry", test_fat32_failed_size_leaves_one_entry,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck keeps both names of a shared directory",
                            test_fat32_fsck_shared_directory_keeps_both_names, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a directory with an owed name takes no files",
                            test_fat32_owed_directory_takes_no_files, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a file with an owed entry takes no data", test_fat32_owed_entry_fails_its_file,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a new entry needs its cluster zeroed", test_fat32_create_needs_its_cluster_zeroed,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a replace of an owed entry keeps both files",
                            test_fat32_replace_of_an_owed_entry_keeps_both, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an overwrite of an owed entry seals nothing",
                            test_fat32_overwrite_of_an_owed_entry_seals_nothing, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a rename to the 8.3 name needs its entry", test_fat32_alias_rename_needs_the_entry,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a replace needs the whole name", test_fat32_replace_needs_the_whole_name,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: an overwrite settles the name once", test_fat32_overwrite_settles_the_name_once,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: changes need the whole name", test_fat32_changes_need_the_whole_name,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a rename survives any write first", test_fat32_rename_survives_any_write_first,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: cleared folder space is stored first",
                            test_fat32_cleared_directory_space_is_stored_first, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a repair first writes what is owed",
                            test_fat32_repair_first_writes_what_is_owed, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a repair drops no only name", test_fat32_repair_drops_no_only_name,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a wrong read hides no mismatch", test_fat32_wrong_read_hides_no_mismatch,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a mirror repair reaches the cache",
                            test_fat32_mirror_repair_reaches_the_cache, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a deep tree's ancestors are found",
                            test_fat32_fsck_finds_ancestors_of_a_deep_tree, TEST_CAT_FS);
    test_suite_register_cat("FAT32: failing sectors cost a flush one write",
                            test_fat32_failing_sectors_cost_a_flush_one_write, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an owed name costs no directory walk",
                            test_fat32_owed_name_costs_no_directory_walk, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an overwrite asks for the name once",
                            test_fat32_overwrite_asks_for_the_name_once, TEST_CAT_FS);
    test_suite_register_cat("FAT32: the cluster before a name is remembered",
                            test_fat32_cluster_before_a_name_is_remembered, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck finds two names in a large directory",
                            test_fat32_fsck_two_names_in_a_large_directory, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a FAT scan that starts again reads in runs again",
                            test_fat32_scan_wraps_after_failed_run, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a count of the free clusters reads the FAT in runs", test_fat32_whole_fat_in_runs,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: the FAT copies are compared with less memory",
                            test_fat32_compare_with_less_memory, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an unverifiable overwrite beside an owed directory",
                            test_fat32_unverifiable_overwrite_beside_an_owed_directory, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an online repair sees no hidden name",
                            test_fat32_online_repair_sees_no_hidden_name, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an owed free asks for no repair after an overwrite",
                            test_fat32_replace_beside_an_owed_free, TEST_CAT_FS);
    test_suite_register_cat("FAT32: the clean marker is stored after an owed free",
                            test_fat32_clean_marker_after_an_owed_free, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a replace asks no repair for others",
                            test_fat32_replace_asks_no_repair_for_others, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a rename taken back unproved stops changes",
                            test_fat32_rename_taken_back_unproved, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a replace put back unproved asks for a repair",
                            test_fat32_replace_put_back_unproved, TEST_CAT_FS);
    test_suite_register_cat("FAT32: reads agree by their bytes", test_fat32_reads_agree_by_their_bytes, TEST_CAT_FS);
    test_suite_register_cat("FAT32: one wrong read judges no failed write",
                            test_fat32_failed_write_one_wrong_read, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a rename orders its two names", test_fat32_rename_orders_the_two_names,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: an owed free fails no other close", test_fat32_owed_free_fails_no_other_close,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a failed growth drops the listing", test_fat32_failed_growth_drops_the_listing,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: an unverifiable overwrite owes nothing",
                            test_fat32_unverifiable_overwrite_owes_nothing, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an unverifiable overwrite after an owed one",
                            test_fat32_unverifiable_overwrite_after_an_owed_one, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a freed cluster owes nothing", test_fat32_freed_cluster_owes_nothing,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a recovered device frees the cache's slots",
                            test_fat32_recovered_device_frees_slots, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an entry's result is its own", test_fat32_entry_result_is_its_own, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an overwrite ignores other owed entries",
                            test_fat32_replace_ignores_other_owed_entries, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a failing directory sector keeps what it owes",
                            test_fat32_bad_directory_sector_keeps_what_it_owes, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a failed rename is taken back or stops the volume",
                            test_fat32_rename_failed_publication, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an empty file's failed rename loses no name",
                            test_fat32_rename_empty_file_failed_removal, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an empty file's rename survives a crash at every write",
                            test_fat32_rename_empty_file_crash_sweep, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a file renamed while it is open",
                            test_fat32_rename_of_an_open_file, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an open file is not deleted by its 8.3 name",
                            test_fat32_delete_of_an_open_file, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a rename record never deletes a file",
                            test_fat32_rename_record_deletes_nothing, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a sector that is no FSInfo is left alone",
                            test_fat32_fsinfo_not_one_is_left_alone, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an FSInfo sector that fails stops no other file",
                            test_fat32_fsinfo_that_fails, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a rename to a name that starts or ends in a dot",
                            test_fat32_rename_to_dotted_name, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a rename torn at the end of a sector keeps one name",
                            test_fat32_rename_tail_torn_publication, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a free count writes one sector",
                            test_fat32_fsinfo_writes_one_sector, TEST_CAT_FS);
    test_suite_register_cat("FAT32: FSInfo never lands on the backup boot sector",
                            test_fat32_fsinfo_spares_backup_boot_sector, TEST_CAT_FS);
    test_suite_register_cat("FAT32: the mount reads FSInfo twice",
                            test_fat32_fsinfo_mount_reads_twice, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a rename record that cannot be written",
                            test_fat32_rename_record_write_fails, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a torn rename takes no other file's data",
                            test_fat32_rename_torn_publication, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a rename that grows the directory survives a crash",
                            test_fat32_rename_grows_directory_crash_sweep, TEST_CAT_FS);
    test_suite_register_cat("FAT32: repair reads a directory once for all its names",
                            test_fat32_repair_reads_the_directory_once, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a new directory's dot entries",
                            test_fat32_new_directory_dot_entries, TEST_CAT_FS);
    test_suite_register_cat("FAT32: names in every script",
                            test_fat32_names_in_every_script, TEST_CAT_FS);
    test_suite_register_cat("FAT32: unstorable names refused",
                            test_fat32_unstorable_names_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: unusable long name falls back",
                            test_fat32_unusable_long_name_falls_back, TEST_CAT_FS);
    test_suite_register_cat("FAT32: short names for every script",
                            test_fat32_short_names_for_every_script, TEST_CAT_FS);
    test_suite_register_cat("FAT32: short names run out",
                            test_fat32_short_names_run_out, TEST_CAT_FS);
    test_suite_register_cat("FAT32: short name avoids long names",
                            test_fat32_short_name_avoids_long_names, TEST_CAT_FS);
    test_suite_register_cat("FAT32: long paths are never cut",
                            test_fat32_long_paths_are_never_cut, TEST_CAT_FS);
    test_suite_register_cat("FAT32: long directory costs",
                            test_fat32_long_directory_costs, TEST_CAT_FS);
    test_suite_register_cat("FAT32: open by short name",
                            test_fat32_open_by_short_name, TEST_CAT_FS);
    test_suite_register_cat("FAT32: two files of one 8.3 name",
                            test_fat32_twin_short_names_are_two_files, TEST_CAT_FS);
    test_suite_register_cat("FAT32: odd short entries are files",
                            test_fat32_odd_short_entries_are_files, TEST_CAT_FS);
    test_suite_register_cat("FAT32: dot entries break a run",
                            test_fat32_dot_entries_break_a_run, TEST_CAT_FS);
    test_suite_register_cat("FAT32: names in two cases",
                            test_fat32_names_in_two_cases, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an open file is its own entry",
                            test_fat32_open_file_is_its_own_entry, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an entry naming its directory is refused",
                            test_fat32_entry_naming_its_directory_is_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a replacing file takes the kept name",
                            test_fat32_replacing_file_takes_the_kept_name, TEST_CAT_FS);
    test_suite_register_cat("FAT32: the serial log cap deletes the log it chose",
                            test_fat32_serial_cap_deletes_the_log_it_chose, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a replace reads before it removes",
                            test_fat32_replace_reads_before_it_removes, TEST_CAT_FS);
    test_suite_register_cat("FAT32: cache age survives the counter's wrap",
                            test_fat32_cache_age_survives_the_wrap, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a refusal reaches the next mount",
                            test_fat32_refusal_reaches_the_next_mount, TEST_CAT_FS);
    test_suite_register_cat("FAT32: clean-up wants the directory by name",
                            test_fat32_clean_up_wants_the_directory_by_name, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a clusterless directory is not the root",
                            test_fat32_clusterless_directory_is_not_the_root, TEST_CAT_FS);
    test_suite_register_cat("FAT32: refused long names",
                            test_fat32_refused_long_names_fall_back, TEST_CAT_FS);
    test_suite_register_cat("FAT32: 8.3 name claims",
                            test_fat32_short_name_claims, TEST_CAT_FS);
    test_suite_register_cat("FAT32: index page unavailable",
                            test_fat32_index_page_unavailable, TEST_CAT_FS);
    test_suite_register_cat("FAT32: unveil by every spelling",
                            test_fat32_unveil_rule_holds_for_every_spelling, TEST_CAT_FS);
    test_suite_register_cat("FAT32: orphan run after a cleanup failure stays dead",
                            test_fat32_orphan_run_after_cleanup_failure_stays_dead, TEST_CAT_FS);
    test_suite_register_cat("FAT32: orphan run after a failed publish stays dead",
                            test_fat32_orphan_run_after_failed_publish_stays_dead, TEST_CAT_FS);
    test_suite_register_cat("FAT32: short name collision is refused",
                            test_fat32_short_name_collision_refused, TEST_CAT_FS);
    test_suite_register_cat("FAT32: LFN extraction stays in bounds",
                            test_fat32_lfn_run_stays_in_bounds, TEST_CAT_FS);
    test_suite_register_cat("FAT32: long name limit",
                            test_fat32_long_name_limit, TEST_CAT_FS);
    test_suite_register_cat("FAT32: rename to the file's own alias",
                            test_fat32_rename_to_own_alias, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a long name put back in part fails no other file",
                            test_fat32_alias_rename_put_back_in_part, TEST_CAT_FS);
    test_suite_register_cat("FAT32: rename to own alias reports failure",
                            test_fat32_rename_to_own_alias_reports_failure, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck keeps children of a duplicate directory",
                            test_fat32_fsck_duplicate_directory_keeps_children, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck keeps names across directories",
                            test_fat32_fsck_keeps_names_across_directories, TEST_CAT_FS);
    test_suite_register_cat("FAT32: set_times stores the date given",
                            test_fat32_set_times_stores_the_date_given, TEST_CAT_FS);
    test_suite_register_cat("FAT32: attributes and times in one change", test_fat32_set_basic_is_one_change,
                            TEST_CAT_FS);
    test_suite_register_cat("NT: FileBasicInformation zero means unchanged",
                            test_nt_basic_info_zero_means_unchanged, TEST_CAT_FS);
    test_suite_register_cat("FAT32: failed removal keeps the chain",
                            test_fat32_failed_removal_keeps_chain, TEST_CAT_FS);
    test_suite_register_cat("FAT32: fsck drops a duplicate name",
                            test_fat32_fsck_drops_duplicate_name, TEST_CAT_FS);
    test_suite_register_cat("FAT32: replace survives a crash at every write",
                            test_fat32_replace_crash_sweep, TEST_CAT_FS);
    test_suite_register_cat("FAT32: rename survives a crash at every write",
                            test_fat32_rename_crash_sweep, TEST_CAT_FS);
    test_suite_register_cat("FAT32: device I/O under the volume lock with interrupts on",
                            test_fat32_io_under_lock_with_irqs_on, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a caller that cannot wait is refused with no I/O",
                            test_fat32_lock_refuses_with_no_io, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a sealed volume takes no metadata change",
                            test_fat32_sealed_volume_takes_no_change, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a chain free that stops early marks the volume for repair",
                            test_fat32_partial_chain_free_needs_repair, TEST_CAT_FS);
    test_suite_register_cat("FAT32: close, stat and repair refuse what they cannot do safely",
                            test_fat32_close_stat_fsck_refusals, TEST_CAT_FS);
    test_suite_register_cat("FAT32: the volume lock's owner check reads under its guard",
                            test_fat32_lock_owner_check_is_guarded, TEST_CAT_FS);
    test_suite_register_cat("FAT32: close writes FSInfo, a release failure needs repair",
                            test_fat32_round2_writeback_and_repair, TEST_CAT_FS);
    test_suite_register_cat("FAT32: damage in a hive's payload is seen", test_fat32_hive_damage_is_seen,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a hive's format versions", test_fat32_hive_format_versions, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a hive copy that cannot be read", test_fat32_hive_unreadable_copies,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a hive file unreadable at two starts is set aside",
                            test_fat32_hive_sets_unreadable_aside, TEST_CAT_FS);
    test_suite_register_cat("FAT32: one wrong read of the note renames no hive",
                            test_fat32_hive_note_one_wrong_read, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a hive file put back by hand stays", test_fat32_hive_put_back, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a hive save keeps the journal of its state", test_fat32_hive_keeps_its_state,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a hive save after a failed header writes the hive first",
                            test_fat32_hive_retry_after_failed_header, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a page of a copy read late that fails refuses the save",
                            test_fat32_hive_late_read_refuses, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a hive file changed between two reads of a save is kept",
                            test_fat32_hive_changed_between_reads, TEST_CAT_FS);
    test_suite_register_cat("FAT32: the newest of hive saves cut in a row", test_fat32_hive_newest_of_cut_saves,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: only the file a hive save made is left", test_fat32_hive_only_its_own_file,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a newer hive journal read wrong once",
                            test_fat32_hive_newer_journal_read_wrong, TEST_CAT_FS);
    test_suite_register_cat("FAT32: the mark of a hive journal keeps its journal",
                            test_fat32_hive_mark_keeps_its_journal, TEST_CAT_FS);
    test_suite_register_cat("FAT32: folders and the FAT are read twice", test_fat32_metadata_reads_are_confirmed,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a hive length read wrong once", test_fat32_hive_length_read_wrong, TEST_CAT_FS);
    test_suite_register_cat("FAT32: confirmed reads ask twice", test_fat32_confirmed_reads_ask_twice, TEST_CAT_FS);
    test_suite_register_cat("FAT32: an older FAT sector changes no count",
                            test_fat32_older_fat_sector_changes_no_count, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a wrong read spares the neighbours", test_fat32_wrong_read_spares_neighbours,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a hive file hidden by one wrong read", test_fat32_hive_hidden_once,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: hive saves that fail in a row", test_fat32_hive_failed_saves_in_a_row,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a hive put back with the number of its journal",
                            test_fat32_hive_put_back_same_number, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a hive save needs its backup", test_fat32_hive_needs_its_backup,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a hive journal of a newer format stays", test_fat32_hive_newer_journal_stays,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a hive backup of a newer format is kept", test_fat32_hive_newer_backup_is_kept,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: a hive load reads what is in use", test_fat32_hive_reads_what_it_uses,
                            TEST_CAT_FS);
    test_suite_register_cat("FAT32: an unreadable folder is not a missing name",
                            test_fat32_unread_folder_is_not_a_missing_name, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a hive save keeps to a load's limits",
                            test_fat32_hive_save_keeps_to_load_limits, TEST_CAT_FS);
    test_suite_register_cat("FAT32: a half-written allocation needs repair",
                            test_fat32_partial_alloc_needs_repair, TEST_CAT_FS);
}

#endif /* KERNEL_TESTS */
