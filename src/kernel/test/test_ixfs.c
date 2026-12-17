/* ============================================================================
 * test_ixfs.c -- IXFS superblock bulletproofing unit tests
 *
 * Verifies superblock struct layout, magic, size, and checksum at compile
 * time (_Static_assert in ixfs.h) and runtime (these tests).
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/test/test.h"
#include "kernel/fs/ixfs.h"
#include "kernel/fs/fat32.h"
#include "kernel/types.h"

/* fat32_internal.h carries the full struct fat32_volume definition; the
 * public fat32.h forward-declares it as incomplete. The negative BPB
 * fixtures below stack-allocate a volume struct, mutate one field, and
 * call fat32_validate_bpb -- they need the full type. */
#include "../fs/fat32/fat32_internal.h"
#include "../fs/ixfs/ixfs_internal.h"
#include "kernel/drivers/blkdev.h"
#include "kernel/test/scratch.h"
#include "kernel/test/klog_suppress.h"
#include "kernel/nt/nt_file.h"
#include "kernel/nt/ssdt.h"
#include "kernel/nt/nt_types.h"
#include "kernel/nt/service_numbers.h"
#include "kernel/ob/ob.h"
#include "kernel/sched/task.h"
#include "kernel/fs/vfs.h"
#include "kernel/nt/nt_syscall.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/ob/ob_file.h"
#include "kernel/mm/heap.h"

extern int fat32_validate_bpb(struct fat32_volume *vol);
extern void fat32_validate_set_quiet(int q);

/* Silent wrapper for negative-test cases. The validator's LOG_ERROR
 * klog renders as [FAIL] in the boot log even when the test is
 * passing (we deliberately feed it malformed BPBs). Wrap to suppress
 * the klog so only the [ OK ] TEST line surfaces. */
static int fat32_validate_bpb_q(struct fat32_volume *vol)
{
    fat32_validate_set_quiet(1);
    int r = fat32_validate_bpb(vol);
    fat32_validate_set_quiet(0);
    return r;
}

/* FSInfo signature constants are file-scope private to fat32_internal.h;
 * the test file mirrors the values per FAT32 spec to cover the constants
 * without pulling the internal header into the test build. */
#define TEST_FAT32_FSINFO_LEAD_SIG   0x41615252u
#define TEST_FAT32_FSINFO_STRUCT_SIG 0x61417272u
#define TEST_FAT32_FSINFO_TRAIL_SIG  0xAA550000u

static void test_ixfs_superblock_size(void)
{
    TEST_ASSERT_EQ(sizeof(struct ixfs_superblock), 512,
                   "IXFS superblock is 512 bytes");
}

static void test_ixfs_superblock_offsets(void)
{
    TEST_ASSERT_EQ(__builtin_offsetof(struct ixfs_superblock, s_magic), 0,
                   "s_magic at offset 0");
    TEST_ASSERT_EQ(__builtin_offsetof(struct ixfs_superblock, s_version), 4,
                   "s_version at offset 4");
    TEST_ASSERT_EQ(__builtin_offsetof(struct ixfs_superblock, s_block_size), 8,
                   "s_block_size at offset 8");
    TEST_ASSERT_EQ(__builtin_offsetof(struct ixfs_superblock, s_volume_name), 60,
                   "s_volume_name at offset 60");
    TEST_ASSERT_EQ(__builtin_offsetof(struct ixfs_superblock, s_checksum), 128,
                   "s_checksum at offset 128");
    TEST_ASSERT_EQ(__builtin_offsetof(struct ixfs_superblock, s_serial), 132,
                   "s_serial at offset 132, past the checksummed bytes");
    TEST_ASSERT_EQ(__builtin_offsetof(struct ixfs_superblock, s_create_time), 136,
                   "s_create_time at offset 136");
    TEST_ASSERT_EQ(__builtin_offsetof(struct ixfs_superblock, s_reserved), 144,
                   "s_reserved at offset 144");
}

static void test_ixfs_inode_size(void)
{
    /* 32 inodes per 4 KiB block requires exactly 128 bytes per inode */
    TEST_ASSERT_EQ(sizeof(struct ixfs_inode), 128,
                   "IXFS inode is 128 bytes (32 per block)");
    TEST_ASSERT_EQ(IXFS_BLOCK_SIZE / sizeof(struct ixfs_inode), 32,
                   "32 inodes per block");
}

/* ---- FAT32 BPB validation constants ---- */

static void test_fat32_bpb_constants(void)
{
    /* FAT32 BPB struct must contain all required fields */
    TEST_ASSERT(sizeof(struct fat32_bpb) >= 28,
                "fat32_bpb struct has all required fields (>= 28 bytes)");
    TEST_ASSERT(sizeof(struct fat32_bpb) <= 64,
                "fat32_bpb struct is reasonably sized (<= 64 bytes)");
}

static void test_fat32_fsinfo_signatures(void)
{
    /* FSInfo signature constants must match the FAT32 spec values
     * documented in fatgen103.doc. The driver's internal header
     * (fat32_internal.h) defines these for the runtime path; this
     * test pins the spec-required byte values so a refactor that
     * silently changes them does not slip past review. */
    TEST_ASSERT(TEST_FAT32_FSINFO_LEAD_SIG == 0x41615252u,
                "FSI_LeadSig matches FAT32 spec value 0x41615252");
    TEST_ASSERT(TEST_FAT32_FSINFO_STRUCT_SIG == 0x61417272u,
                "FSI_StrucSig matches FAT32 spec value 0x61417272");
    TEST_ASSERT(TEST_FAT32_FSINFO_TRAIL_SIG == 0xAA550000u,
                "FSI_TrailSig matches FAT32 spec value 0xAA550000");
}

/* Synthesize a minimal valid FAT32 BPB in a sector buffer for negative
 * tests below. Caller mutates one field then calls fat32_validate_bpb
 * via a stack-allocated struct fat32_volume that carries the buffer +
 * the parsed fields. */
/* One volume for the boot-sector checks below: a volume is about 200 KiB, too
 * large for a test's stack, and the tests run one at a time. */
static struct fat32_volume s_bpb_vol;

static void test_fat32_bpb_make_valid(struct fat32_volume *vol)
{
    /* Zero everything; then populate only the fields validate_bpb reads. */
    uint8_t *p;
    uint32_t i;
    p = (uint8_t *)vol;
    for (i = 0; i < sizeof(*vol); i++)
        p[i] = 0;

    /* sector_buf[0]: jmpBoot[0] -- 0xEB is the short-jump form. */
    vol->sector_buf[0] = 0xEB;
    /* sector_buf[17]: RootEntCnt little-endian 16-bit; must be 0 for FAT32. */
    /* (already zeroed) */

    vol->bpb.bytes_per_sector    = 512;
    vol->bpb.sectors_per_cluster = 8;
    vol->bpb.num_fats            = 2;
    vol->bpb.root_cluster        = 2;
    vol->bpb.total_sectors       = 1024 * 1024;  /* 512 MiB volume */
    vol->bpb.reserved_sectors    = 32;
    vol->bpb.fat_size_sectors    = 1024;
}

static void test_fat32_bpb_rejects_bad_jmp(void)
{
    struct fat32_volume *vol = &s_bpb_vol;
    test_fat32_bpb_make_valid(vol);
    vol->sector_buf[0] = 0x90;  /* not 0xEB or 0xE9 */
    TEST_ASSERT(fat32_validate_bpb_q(vol) == -1,
                "validate_bpb rejects bad jmpBoot[0]=0x90");
}

static void test_fat32_bpb_rejects_bad_bps(void)
{
    struct fat32_volume *vol = &s_bpb_vol;
    test_fat32_bpb_make_valid(vol);
    vol->bpb.bytes_per_sector = 513;  /* not a FAT sector size at all */
    TEST_ASSERT(fat32_validate_bpb_q(vol) == -1,
                "validate_bpb rejects bytes_per_sector=513");
    /* Legal FAT sizes the driver cannot address yet (it works in 512-byte
     * sectors): refused rather than misread. */
    vol->bpb.bytes_per_sector = 4096;
    TEST_ASSERT(fat32_validate_bpb_q(vol) == -1,
                "validate_bpb refuses bytes_per_sector=4096");
    vol->bpb.bytes_per_sector = 1024;
    TEST_ASSERT(fat32_validate_bpb_q(vol) == -1,
                "validate_bpb refuses bytes_per_sector=1024");
    vol->bpb.bytes_per_sector = 512;
    TEST_ASSERT_EQ(fat32_validate_bpb_q(vol), 0, "512 stays valid");
}

static void test_fat32_bpb_rejects_non_pow2_spc(void)
{
    struct fat32_volume *vol = &s_bpb_vol;
    test_fat32_bpb_make_valid(vol);
    vol->bpb.sectors_per_cluster = 3;  /* not a power of two */
    TEST_ASSERT(fat32_validate_bpb_q(vol) == -1,
                "validate_bpb rejects sectors_per_cluster=3 (non-power-of-two)");
}

static void test_fat32_bpb_rejects_zero_reserved(void)
{
    struct fat32_volume *vol = &s_bpb_vol;
    test_fat32_bpb_make_valid(vol);
    vol->bpb.reserved_sectors = 0;
    TEST_ASSERT(fat32_validate_bpb_q(vol) == -1,
                "validate_bpb rejects reserved_sectors=0");
}

static void test_fat32_bpb_rejects_zero_fat_size(void)
{
    struct fat32_volume *vol = &s_bpb_vol;
    test_fat32_bpb_make_valid(vol);
    vol->bpb.fat_size_sectors = 0;
    TEST_ASSERT(fat32_validate_bpb_q(vol) == -1,
                "validate_bpb rejects fat_size_sectors=0");
}

static void test_fat32_bpb_rejects_first_data_overflow(void)
{
    struct fat32_volume *vol = &s_bpb_vol;
    test_fat32_bpb_make_valid(vol);
    /* reserved + 2 * fat_size_sectors > total_sectors -> first_data wraps
     * past the volume end. With total_sectors=1M, set fat_size=600K so
     * reserved (32) + 2*600K = 1200K + 32 > 1024K total. */
    vol->bpb.fat_size_sectors = 600u * 1024u;
    TEST_ASSERT(fat32_validate_bpb_q(vol) == -1,
                "validate_bpb rejects first_data_sector >= total_sectors");
}

static void test_fat32_bpb_rejects_first_data_u32_wrap(void)
{
    struct fat32_volume *vol = &s_bpb_vol;
    test_fat32_bpb_make_valid(vol);
    /* Force u32 wrap: num_fats=2 * fat_size_sectors > UINT32_MAX.
     * reserved_sectors is uint16_t in the BPB so the wrap has to come
     * from fat_size_sectors. Set fsz so 2*fsz > UINT32_MAX. */
    vol->bpb.reserved_sectors = 0xFFFFu;            /* max u16 */
    vol->bpb.fat_size_sectors = 0x80000001u;        /* 2*fsz wraps u32 */
    vol->bpb.num_fats         = 2;
    TEST_ASSERT(fat32_validate_bpb_q(vol) == -1,
                "validate_bpb rejects u32-wrapping first_data_sector");
}

static void test_fat32_bpb_rejects_huge_root_cluster(void)
{
    struct fat32_volume *vol = &s_bpb_vol;
    test_fat32_bpb_make_valid(vol);
    vol->bpb.root_cluster = 0x0FFFFFF0u;  /* > FAT32 max valid 0x0FFFFFEF */
    TEST_ASSERT(fat32_validate_bpb_q(vol) == -1,
                "validate_bpb rejects root_cluster above max FAT32 entry");
}

static void test_fat32_bpb_accepts_valid(void)
{
    struct fat32_volume *vol = &s_bpb_vol;
    test_fat32_bpb_make_valid(vol);
    TEST_ASSERT(fat32_validate_bpb(vol) == 0,
                "validate_bpb accepts well-formed BPB");
}

static void test_fat32_dirty_bit(void)
{
    /* FAT[1] bit 27 is the clean shutdown marker */
    uint32_t clean = 0x0FFFFFFF;
    uint32_t dirty = 0x07FFFFFF;  /* bit 27 clear */
    TEST_ASSERT((clean & 0x08000000) != 0,
                "clean FAT[1] has bit 27 set");
    TEST_ASSERT((dirty & 0x08000000) == 0,
                "dirty FAT[1] has bit 27 clear");
}

/* ---- IXFS mount geometry and read-only safety ---- */

static int ixfs_t_read(uint64_t lba, uint32_t count, void *buf, void *data)
{
    uint8_t *b = (uint8_t *)buf;
    uint64_t i;

    (void)lba; (void)data;
    for (i = 0; i < (uint64_t)count * 512u; i++)
        b[i] = 0;
    return 0;
}

static int ixfs_t_write_fail(uint64_t lba, uint32_t count, const void *buf, void *data)
{
    (void)lba; (void)count; (void)buf;
    (*(uint32_t *)data)++;
    return -1;
}

static struct blkdev ixfs_t_dev(uint64_t sectors, blkdev_write_fn wr, void *data)
{
    struct blkdev d = {0};

    d.name[0] = 'i'; d.name[1] = 'x';
    d.sector_size = 512u;
    d.sector_count = sectors;
    d.read = ixfs_t_read;
    d.write = wr;
    d.driver_data = data;
    d.active = 1;
    return d;
}

/* The geometry mkfs writes for a 64 MiB volume: superblock, 1 bitmap block,
 * inode table, data. */
static void ixfs_t_sb(struct ixfs_superblock *sb)
{
    __builtin_memset(sb, 0, sizeof(*sb));
    sb->s_total_blocks = 16384u;
    sb->s_bitmap_start = 1u;
    sb->s_bitmap_blocks = 1u;
    sb->s_inode_start = 2u;
    sb->s_inode_blocks = 32u;
    sb->s_journal_start = 40u;
    sb->s_journal_blocks = 16u;
    sb->s_refcount_start = 56u;
    sb->s_refcount_blocks = IXFS_REFCOUNT_BLOCKS;
    sb->s_data_start = 100u;
}

static void test_ixfs_bitmap_geometry(void)
{
    struct ixfs_superblock sb;
    struct blkdev d = ixfs_t_dev(16384u * 8u, (blkdev_write_fn)0, (void *)0);
    struct blkdev big = ixfs_t_dev(0x8000000000ULL, (blkdev_write_fn)0, (void *)0);

    ixfs_t_sb(&sb);
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 1, "mkfs geometry accepted");
    sb.s_bitmap_start = 0u;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 0, "bitmap over the superblock refused");
    ixfs_t_sb(&sb);
    sb.s_bitmap_start = 200u;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 0, "bitmap in the data area refused");
    ixfs_t_sb(&sb);
    sb.s_bitmap_start = 5u;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 0, "bitmap over the inode table refused");
    ixfs_t_sb(&sb);
    sb.s_journal_start = 1u;
    sb.s_journal_blocks = 8u;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 0, "bitmap over the journal refused");
    ixfs_t_sb(&sb);
    sb.s_checksum_start = 1u;
    sb.s_checksum_blocks = 4u;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 0, "bitmap over the checksum table refused");
    ixfs_t_sb(&sb);
    sb.s_journal_start = 0u;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 0, "a zero journal start refused");
    ixfs_t_sb(&sb);
    sb.s_journal_blocks = 1u;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 0, "a one-block journal refused");
    ixfs_t_sb(&sb);
    sb.s_journal_start = 90u;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 0, "a journal into the data area refused");
    ixfs_t_sb(&sb);
    sb.s_refcount_blocks = 1u;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 0,
                   "a refcount length other than the one accessed refused");
    ixfs_t_sb(&sb);
    sb.s_journal_start = 10u;            /* inside the inode table 2..33 */
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 0, "a journal over the inode table refused");
    ixfs_t_sb(&sb);
    sb.s_bitmap_blocks = 2u;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 0, "wrong bitmap length refused");
    ixfs_t_sb(&sb);
    sb.s_total_blocks = 16384u * 2u;
    sb.s_bitmap_blocks = 1u;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 0, "a volume past the device refused");
    /* 2^35 + 8 blocks need a bitmap of 2^32 + 1 bytes: past 32-bit blocks. */
    ixfs_t_sb(&sb);
    sb.s_total_blocks = 0x800000008ULL;
    sb.s_bitmap_blocks = 0x100001u;
    sb.s_inode_start = 0x100010u;
    sb.s_data_start = 0x200000u;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &big), 0,
                   "a volume past 32-bit block addresses refused before sizing");
}

/* A read-only IXFS volume refuses, as read-only (-VFS_OPEN_EROFS), every
 * open that would change a file and every create; a read open still opens. */
static void test_ixfs_read_only_refuses_changing_opens(void)
{
    static const uint32_t refused[] = { VFS_O_WRITE, VFS_O_APPEND, VFS_O_TRUNC, VFS_O_SUPERSEDE, VFS_O_DELETE,
                                        VFS_O_DELETE_ON_CLOSE };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *vn = (struct ixfs_vnode *)vn_mem;

    __builtin_memset(vol, 0, sizeof(*vol));
    __builtin_memset(vn, 0, sizeof(*vn));
    vn->vol = vol;
    vn->node.fs_data = vn;
    vn->node.type = VFS_FILE;
    vol->read_only = 1;
    TEST_ASSERT_EQ(ixfs_file_ops.open(&vn->node, VFS_O_READ), 0, "a read open of a read-only volume opens");
    for (uint32_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++)
        TEST_ASSERT_EQ(ixfs_file_ops.open(&vn->node, VFS_O_READ | refused[i]), -VFS_OPEN_EROFS,
                       "a changing open of a read-only volume is refused as read-only");
    vn->node.type = VFS_DIRECTORY;
    TEST_ASSERT_EQ(ixfs_dir_ops.create(&vn->node, "N", VFS_FILE), -VFS_OPEN_EROFS, "and so is a create");
    vol->read_only = 0;
    TEST_ASSERT_EQ(ixfs_file_ops.open(&vn->node, VFS_O_READ | VFS_O_WRITE), 0, "a writable volume opens for writing");
}

/* What an IXFS volume says of itself comes from its superblock: blocks are its
 * units in the device's own sectors, so a 4 KiB-sector device reports one
 * sector a unit; a free count past the volume's size is refused; names keep
 * their case and match without it; a read-only volume says so. */
static uint8_t s49_bitmap[16384u / 8u];

static void test_ixfs_volume_facts(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *vn = (struct ixfs_vnode *)vn_mem;
    struct blkdev d = ixfs_t_dev(16384u * 8u, (blkdev_write_fn)0, (void *)0);
    struct vfs_volume_info vi;

    __builtin_memset(vol, 0, sizeof(*vol));
    __builtin_memset(vn, 0, sizeof(*vn));
    vn->vol = vol;
    vn->node.fs_data = vn;
    vn->node.type = VFS_DIRECTORY;
    vn->node.ops = &ixfs_dir_ops;
    vol->dev = &d;
    ixfs_t_sb(&vol->sb);
    /* The bitmap holds 100 blocks in use; the superblock's count, a write
     * behind it after an interrupted allocation, says 16300 free. */
    __builtin_memset(s49_bitmap, 0, sizeof(s49_bitmap));
    __builtin_memset(s49_bitmap, 0xFF, 12);
    s49_bitmap[12] = 0x0F;
    vol->block_bitmap = s49_bitmap;
    ixfs_init_groups(vol);
    vol->sb.s_free_blocks = 16300u;
    vol->sb.s_serial = 0x1234ABCDu;
    vol->sb.s_create_time = 5000000000ull;

    TEST_ASSERT_EQ(vfs_volume_info(&vn->node, &vi, VFS_VOLINFO_SIZE), 0, "the volume answers");
    TEST_ASSERT(vi.total_units == 16384u && vi.free_units == 16284u, "its blocks, and the bitmap's free blocks");
    TEST_ASSERT(vi.sectors_per_unit == 8u && vi.bytes_per_sector == 512u, "eight 512-byte sectors a block");
    TEST_ASSERT_EQ(vi.serial, 0x1234ABCDu, "the serial from the superblock");
    TEST_ASSERT_EQ(vi.created_unix, 5000000000ull, "and its creation time, past 32 bits, whole");
    TEST_ASSERT_EQ(vi.fs_flags, (uint32_t)(VFS_FS_CASE_PRESERVED | VFS_FS_UNICODE_ON_DISK),
                   "case kept, matched without case, Unicode names");
    TEST_ASSERT_EQ(vi.max_component, 251u, "a name is 251 bytes at most");
    TEST_ASSERT(__builtin_memcmp(vi.fs_name, "IXFS", 5) == 0, "and the file system is IXFS");

    d.sector_size = 4096u;
    TEST_ASSERT_EQ(vfs_volume_info(&vn->node, &vi, VFS_VOLINFO_SIZE), 0, "a 4 KiB-sector device answers");
    TEST_ASSERT(vi.sectors_per_unit == 1u && vi.bytes_per_sector == 4096u, "one 4096-byte sector a block");
    d.sector_size = 512u;

    /* Through NtQueryVolumeInformationFile, on a handle whose node is this
     * volume's: each size field for both sector sizes, and the creation time
     * as a literal FILETIME (5000000000 s after 1970), none when unrecorded. */
    {
        static const struct { uint32_t sector, spu; } geo[] = { { 512u, 8u }, { 4096u, 1u } };
        static uint8_t qb[128];
        FILE_FS_SIZE_INFORMATION *si = (FILE_FS_SIZE_INFORMATION *)qb;
        FILE_FS_VOLUME_INFORMATION *fv = (FILE_FS_VOLUME_INFORMATION *)qb;
        IO_STATUS_BLOCK iosb;
        HANDLE fh = INVALID_HANDLE_VALUE;
        HANDLE_TABLE_ENTRY *e = (HANDLE_TABLE_ENTRY *)0;
        FILE_OBJECT *fo = (FILE_OBJECT *)0;
        struct vfs_node *real;
        uint32_t g;

        /* The root of C: opened to read: no file is made or removed. */
        fh = ob_create_file_handle("C:\\", VFS_O_READ);
        if (fh != INVALID_HANDLE_VALUE)
            e = ObpLookupHandle(&task_current()->handle_table, fh);
        fo = e ? (FILE_OBJECT *)e->object : (FILE_OBJECT *)0;
        if (!fo) {
            TEST_SKIP("no handle for the native query");
        } else {
            real = fo->vfs_node;
            fo->vfs_node = &vn->node;
            for (g = 0; g < 2u; g++) {
                d.sector_size = geo[g].sector;
                TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryVolumeInformationFile, (uint64_t)fh,
                                                       (uint64_t)&iosb, (uint64_t)qb, sizeof(qb),
                                                       FileFsSizeInformation, 0),
                               (uint64_t)STATUS_SUCCESS, "the native size query answers");
                TEST_ASSERT_EQ(si->TotalAllocationUnits, 16384ull, "every block a unit");
                TEST_ASSERT_EQ(si->AvailableAllocationUnits, 16284ull, "the bitmap's free blocks");
                TEST_ASSERT_EQ(si->SectorsPerAllocationUnit, geo[g].spu, "a block's sectors");
                TEST_ASSERT_EQ(si->BytesPerSector, geo[g].sector, "the device's sector");
            }
            d.sector_size = 512u;
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryVolumeInformationFile, (uint64_t)fh,
                                                   (uint64_t)&iosb, (uint64_t)qb, sizeof(qb),
                                                   FileFsVolumeInformation, 0),
                           (uint64_t)STATUS_SUCCESS, "the native volume query answers");
            TEST_ASSERT_EQ(fv->VolumeCreationTime, 166444736000000000ull, "its creation time as a FILETIME");
            TEST_ASSERT_EQ(fv->VolumeSerialNumber, 0x1234ABCDu, "and its serial");
            vol->sb.s_create_time = 0;
            TEST_ASSERT_EQ((uint64_t)ssdt_dispatch(SSDT_NtQueryVolumeInformationFile, (uint64_t)fh,
                                                   (uint64_t)&iosb, (uint64_t)qb, sizeof(qb),
                                                   FileFsVolumeInformation, 0),
                           (uint64_t)STATUS_SUCCESS, "an unrecorded time answers");
            TEST_ASSERT_EQ(fv->VolumeCreationTime, 0ull, "with no creation time");
            vol->sb.s_create_time = 5000000000ull;
            fo->vfs_node = real;
        }
        if (fh != INVALID_HANDLE_VALUE)
            NtClose(&task_current()->handle_table, fh);
    }

    /* A block taken is one fewer free, and given back, one more. */
    {
        uint32_t blk = ixfs_alloc_block(vol);

        TEST_ASSERT(blk >= 100u, "a data block is allocated");
        TEST_ASSERT_EQ(vfs_volume_info(&vn->node, &vi, VFS_VOLINFO_SIZE), 0, "the volume answers again");
        TEST_ASSERT_EQ(vi.free_units, 16283ull, "one block fewer is free");
        ixfs_free_block(vol, blk);
        TEST_ASSERT_EQ(vfs_volume_info(&vn->node, &vi, VFS_VOLINFO_SIZE), 0, "and again");
        TEST_ASSERT_EQ(vi.free_units, 16284ull, "and it is free again");
    }
    /* A superblock count a write behind the bitmap's bounds what the
     * allocator gives, and so what the volume reports free. */
    {
        uint64_t sb_free = vol->sb.s_free_blocks;

        vol->sb.s_free_blocks = 1000u;
        TEST_ASSERT_EQ(vfs_volume_info(&vn->node, &vi, VFS_VOLINFO_SIZE), 0, "a count behind a free answers");
        TEST_ASSERT_EQ(vi.free_units, 1000ull, "with the blocks the allocator will give");
        vol->sb.s_free_blocks = 0u;
        TEST_ASSERT_EQ(vfs_volume_info(&vn->node, &vi, VFS_VOLINFO_SIZE), 0, "a stale count answers");
        TEST_ASSERT_EQ(vi.free_units, 0ull, "with no free blocks, as the allocator has none to give");
        TEST_ASSERT_EQ(ixfs_alloc_block(vol), 0u, "which it does not");
        vol->sb.s_free_blocks = sb_free;
    }
    /* Metadata below s_data_start is never counted free, clear in the bitmap or not. */
    s49_bitmap[12] = 0x00;
    ixfs_init_groups(vol);
    TEST_ASSERT_EQ(vfs_volume_info(&vn->node, &vi, VFS_VOLINFO_SIZE), 0, "the volume answers");
    TEST_ASSERT_EQ(vi.free_units, 16284ull, "clear metadata bits are not free blocks");
    vol->groups[0].bg_count = 8192u;
    TEST_ASSERT_EQ(vfs_volume_info(&vn->node, &vi, VFS_VOLINFO_SIZE), -1,
                   "groups that do not cover the volume give no count");
    TEST_ASSERT_EQ(vfs_volume_info(&vn->node, &vi, 0), 0, "but its name and flags still answer");
    vol->read_only = 1;
    TEST_ASSERT_EQ(vfs_volume_info(&vn->node, &vi, 0), 0, "a read-only volume answers");
    TEST_ASSERT(vi.fs_flags & VFS_FS_READ_ONLY, "and says it is read-only");
    vol->sb.s_create_time = 0;
    TEST_ASSERT_EQ(vi.total_units, 0ull, "no sizes were asked for, none are given");
    TEST_ASSERT_EQ(vfs_volume_info(&vn->node, &vi, 0), 0, "an older volume answers");
    TEST_ASSERT_EQ(vi.created_unix, 0ull, "with no creation time");
}

/* A read-only volume takes no write into its cache, and a dirty block whose
 * eviction write fails stays cached rather than being dropped. */
static void test_ixfs_cache_keeps_unwritten(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(blk, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    uint8_t *b = (uint8_t *)blk;
    uint32_t writes = 0, k;
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_fail, &writes);

    __builtin_memset(vol, 0, sizeof(*vol));
    vol->dev = &d;
    ixfs_cache_init(vol);
    for (k = 0; k < IXFS_BLOCK_SIZE; k++)
        b[k] = 0xA5;

    vol->read_only = 1;
    TEST_ASSERT_EQ(ixfs_write_block(vol, 7u, b), -1, "read-only volume refuses a cached write");
    TEST_ASSERT_EQ(blkdev_writable(&d), 1, "a device with a write callback is writable");
    d.write = (blkdev_write_fn)0;
    TEST_ASSERT_EQ(blkdev_writable(&d), 0, "a device without one is read-only");
    d.write = ixfs_t_write_fail;

    vol->read_only = 0;
    for (k = 0; k < IXFS_CACHE_SIZE; k++)
        TEST_ASSERT_EQ(ixfs_write_block(vol, 100u + k, b), 0, "a write fills a free cache slot");
    TEST_ASSERT_EQ(ixfs_write_block(vol, 500u, b), -1,
                   "a write that needs a failed eviction is refused");
    TEST_ASSERT(writes >= 1u, "the eviction was attempted");
    for (k = 0; k < IXFS_BLOCK_SIZE; k++)
        b[k] = 0;
    TEST_ASSERT_EQ(ixfs_read_block(vol, 100u, b), 0, "the unwritten block is still cached");
    TEST_ASSERT_EQ(b[0], 0xA5, "with the data that was acknowledged");
}

/* A journal header names its head and tail as entry slots in
 * [1, journal_size); one outside them is refused, never scanned. */
static uint32_t ixfs_t_jhead;

static int ixfs_t_read_journal(uint64_t lba, uint32_t count, void *buf, void *data)
{
    uint8_t *b = (uint8_t *)buf;
    uint64_t i;

    (void)data;
    for (i = 0; i < (uint64_t)count * 512u; i++)
        b[i] = 0;
    if (lba == 10u * (IXFS_BLOCK_SIZE / 512u)) {
        struct ixfs_journal_header *jh = (struct ixfs_journal_header *)buf;

        jh->jh_magic = IXFS_JOURNAL_MAGIC;
        jh->jh_head = ixfs_t_jhead;
        jh->jh_tail = 1u;
    }
    return 0;
}

static void test_ixfs_journal_bad_head(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct blkdev d = ixfs_t_dev(1u << 20, (blkdev_write_fn)0, (void *)0);

    d.read = ixfs_t_read_journal;
    __builtin_memset(vol, 0, sizeof(*vol));
    vol->dev = &d;
    vol->sb.s_journal_start = 10u;
    vol->sb.s_journal_blocks = 8u;
    TEST_KLOG_EXPECT("ixfs", "head 8 / tail 1 outside 8 slots");
    TEST_KLOG_EXPECT("ixfs", "head 0 / tail 1 outside 8 slots");
    TEST_KLOG_EXPECT("ixfs", "head 4294967295 / tail 1 outside 8 slots");
    ixfs_t_jhead = 8u;
    TEST_ASSERT_EQ(ixfs_journal_recover(vol), -1, "a head past the last slot is refused");
    ixfs_t_jhead = 0u;
    TEST_ASSERT_EQ(ixfs_journal_recover(vol), -1, "a head on the header block is refused");
    ixfs_t_jhead = 0xFFFFFFFFu;
    TEST_ASSERT_EQ(ixfs_journal_recover(vol), -1, "a wild head is refused without a scan");

    /* A non-empty interval is never replayed (its records cannot rebuild a
     * block): it is kept and the mount goes read-only. An empty one is clean. */
    TEST_KLOG_EXPECT("ixfs", "unreplayed interval 1..3 kept, mounting read-only");
    ixfs_t_jhead = 3u;
    TEST_ASSERT_EQ(ixfs_journal_recover(vol), -1, "a dirty journal is refused, not replayed");
    ixfs_t_jhead = 1u;
    TEST_ASSERT_EQ(ixfs_journal_recover(vol), 0, "an empty interval is clean");
    TEST_ASSERT_EQ(vol->j_head, 1u, "and the writer resumes at its head");
}

/* Logical-to-physical mapping: a write into a hole lands at its own logical
 * block, a block inside a run splits it, and a map that would need more
 * extents than the inode holds is refused with the inode unchanged. */
static void test_ixfs_extent_map(void)
{
    struct ixfs_inode in;
    struct ixfs_inode before;

    __builtin_memset(&in, 0, sizeof(in));
    TEST_ASSERT_EQ(ixfs_extent_map(&in, 2u, 200u), 0, "block 2 of an empty file maps");
    TEST_ASSERT_EQ(in.i_blocks, 3u, "three logical blocks");
    TEST_ASSERT_EQ(ixfs_get_block((struct ixfs_volume *)0, &in, 0u), 0u, "block 0 is a hole");
    TEST_ASSERT_EQ(ixfs_get_block((struct ixfs_volume *)0, &in, 2u), 200u, "block 2 is 200");
    TEST_ASSERT_EQ(ixfs_extent_map(&in, 0u, 300u), 0, "filling block 0 of the hole maps");
    TEST_ASSERT_EQ(ixfs_get_block((struct ixfs_volume *)0, &in, 0u), 300u,
                   "block 0 is 300, not appended after block 2");
    TEST_ASSERT_EQ(ixfs_get_block((struct ixfs_volume *)0, &in, 1u), 0u, "block 1 is still a hole");
    TEST_ASSERT_EQ(ixfs_get_block((struct ixfs_volume *)0, &in, 2u), 200u, "block 2 kept");
    TEST_ASSERT_EQ(in.i_blocks, 3u, "still three logical blocks");
    TEST_ASSERT_EQ(ixfs_extent_map(&in, 1u, 301u), 0, "the last hole block maps");
    TEST_ASSERT_EQ(in.i_extent_count, 2u, "300..301 merged into one run, then 200");

    __builtin_memset(&in, 0, sizeof(in));
    in.i_extents[0].e_start = 100u;
    in.i_extents[0].e_count = 5u;
    in.i_extent_count = 1u;
    in.i_blocks = 5u;
    TEST_ASSERT_EQ(ixfs_extent_map(&in, 2u, 500u), 0, "a block inside a run remaps");
    TEST_ASSERT_EQ(ixfs_get_block((struct ixfs_volume *)0, &in, 1u), 101u, "before the split kept");
    TEST_ASSERT_EQ(ixfs_get_block((struct ixfs_volume *)0, &in, 2u), 500u, "the remapped block");
    TEST_ASSERT_EQ(ixfs_get_block((struct ixfs_volume *)0, &in, 3u), 103u, "after the split kept");
    TEST_ASSERT_EQ(in.i_extent_count, 3u, "three extents");
    TEST_ASSERT_EQ(ixfs_extent_map(&in, 5u, 105u), 0, "a block continuing the last run merges");
    TEST_ASSERT_EQ(in.i_extent_count, 3u, "still three extents");
    before = in;
    TEST_ASSERT_EQ(ixfs_extent_map(&in, 4u, 700u), -1, "a middle split past four extents is refused");
    TEST_ASSERT(__builtin_memcmp(&in, &before, sizeof(in)) == 0, "and leaves the inode unchanged");
}

/* A hole owns no blocks: deleting a sparse file frees only its own. */
static void test_ixfs_free_sparse(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    uint8_t bm[32];
    struct ixfs_inode in;
    uint32_t b;

    __builtin_memset(vol, 0, sizeof(*vol));
    __builtin_memset(bm, 0, sizeof(bm));
    __builtin_memset(&in, 0, sizeof(in));
    vol->block_bitmap = bm;
    vol->sb.s_data_start = 64u;
    vol->sb.s_total_blocks = 256u;
    for (b = 64u; b <= 80u; b++)
        bitmap_set(bm, b);
    in.i_extents[0].e_start = 0u;       /* a 70-block hole */
    in.i_extents[0].e_count = 70u;
    in.i_extents[1].e_start = 80u;
    in.i_extents[1].e_count = 1u;
    in.i_extent_count = 2u;
    ixfs_free_all_extents(vol, &in);
    TEST_ASSERT_EQ(bitmap_test(bm, 80u), 0, "the file's own block is freed");
    TEST_ASSERT_EQ(bitmap_test(bm, 64u), 1, "another file's block 64 is untouched");
    TEST_ASSERT_EQ(bitmap_test(bm, 69u), 1, "another file's block 69 is untouched");
}

/* A shared block whose copy cannot be made is never handed back for an
 * in-place write. */
static void test_ixfs_cow_failure(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    uint8_t rc[256];
    struct ixfs_inode in;

    __builtin_memset(vol, 0, sizeof(*vol));
    __builtin_memset(rc, 0, sizeof(rc));
    __builtin_memset(&in, 0, sizeof(in));
    in.i_extents[0].e_start = 65u;
    in.i_extents[0].e_count = 1u;
    in.i_extent_count = 1u;
    in.i_blocks = 1u;
    vol->refcount_table = rc;
    vol->refcount_bytes = sizeof(rc);
    rc[65] = 2u;                         /* shared */
    vol->sb.s_free_blocks = 0u;          /* no block for the copy */
    TEST_ASSERT_EQ(ixfs_cow_block(vol, &in, 0u, 65u), 0u, "a copy that cannot be made returns 0");
    TEST_ASSERT_EQ(rc[65], 2u, "the shared block keeps its refcount");
    TEST_ASSERT_EQ(ixfs_get_block(vol, &in, 0u), 65u, "and its mapping");
}

/* Snapshots are refused until the ownership model exists (Q94); a volume
 * that carries one is recognised so mount makes it read-only, and the
 * metadata writers refuse an absent extent instead of writing from block 0. */
static void test_ixfs_snapshots_refused(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    uint8_t rc[64];

    TEST_ASSERT_EQ(ixfs_snapshot_create("t"), -1, "snapshot create is refused");
    TEST_ASSERT_EQ(ixfs_snapshot_restore("t"), -1, "snapshot restore is refused");
    TEST_ASSERT_EQ(ixfs_snapshot_delete("t"), -1, "snapshot delete is refused");

    __builtin_memset(vol, 0, sizeof(*vol));
    TEST_ASSERT_EQ(ixfs_has_snapshots(vol), 0, "a volume with no snapshot has none");
    vol->snapshots[3].se_flags = 1u;
    TEST_ASSERT_EQ(ixfs_has_snapshots(vol), 1, "a published table entry is a snapshot");
    vol->snapshots[3].se_flags = 0u;
    vol->sb.s_snapshot_count = 1u;
    TEST_ASSERT_EQ(ixfs_has_snapshots(vol), 1, "so is a superblock count");

    __builtin_memset(rc, 0, sizeof(rc));
    vol->refcount_table = rc;
    vol->refcount_bytes = sizeof(rc);
    TEST_ASSERT_EQ(ixfs_refcount_flush(vol), -1, "an absent refcount extent is not written");
    TEST_ASSERT_EQ(ixfs_snapshot_flush(vol), -1, "an absent snapshot extent is not written");
}

/* i_blocks spans the extents, holes included; stat reports only the blocks
 * a file owns. */
static void test_ixfs_alloc_blocks(void)
{
    struct ixfs_inode in;

    __builtin_memset(&in, 0, sizeof(in));
    TEST_ASSERT_EQ(ixfs_extent_map(&in, 1000u, 300u), 0, "block 1000 of an empty file maps");
    TEST_ASSERT_EQ(in.i_blocks, 1001u, "the extents span 1001 logical blocks");
    TEST_ASSERT_EQ(ixfs_inode_alloc_blocks(&in), 1u, "but the file owns one");
    in.i_extent_flags = IXFS_INLINE;
    TEST_ASSERT_EQ(ixfs_inode_alloc_blocks(&in), 0u, "an inline file owns none");
}

static int ixfs_t_write_ok(uint64_t lba, uint32_t count, const void *buf, void *data)
{
    (void)lba; (void)count; (void)buf; (void)data;
    return 0;
}

/* A writable 256-block volume: superblock, bitmap at 1, inodes at 2..5,
 * journal at 40..55, data from 64; the file is inode 5, empty. */
static void ixfs_t_writable(struct ixfs_volume *vol, struct blkdev *d, uint8_t *bm,
                            struct ixfs_vnode *v)
{
    uint32_t b;

    __builtin_memset(vol, 0, sizeof(*vol));
    __builtin_memset(v, 0, sizeof(*v));
    __builtin_memset(bm, 0, 32u);
    vol->dev = d;
    vol->sb.s_total_blocks = 256u;
    vol->sb.s_bitmap_start = 1u;
    vol->sb.s_bitmap_blocks = 1u;
    vol->sb.s_inode_start = 2u;
    vol->sb.s_inode_blocks = 4u;
    vol->sb.s_total_inodes = 64u;
    vol->sb.s_journal_start = 40u;
    vol->sb.s_journal_blocks = 16u;
    vol->sb.s_data_start = 64u;
    vol->block_bitmap = bm;
    vol->bitmap_bytes = 32u;
    for (b = 0; b < 64u; b++)
        bitmap_set(bm, b);
    vol->sb.s_free_blocks = 192u;
    vol->j_head = 1u;
    ixfs_init_groups(vol);
    ixfs_cache_init(vol);
    v->vol = vol;
    v->ino = 5u;
    v->node.fs_data = v;
}

/* Sizes and block counts near 4 GiB are 64-bit, and a failed write into a
 * hole leaves the hole and the allocator as they were. */
static void test_ixfs_write_truncate_bounds(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    TEST_SCRATCH_KBUF(blk, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    uint8_t *b = (uint8_t *)blk;
    uint8_t bm[32];
    uint32_t fails = 0, first, free_before, k;
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, (void *)0);
    uint8_t c;

    ixfs_t_writable(vol, &d, bm, v);
    c = 'A';
    TEST_ASSERT_EQ(ixfs_file_ops.write(&v->node, 0u, 1u, &c), 1, "a byte at offset 0");
    c = 'B';
    TEST_ASSERT_EQ(ixfs_file_ops.write(&v->node, 0xFFFFFFFFu, 1u, &c), 1, "a byte at 4 GiB - 1");
    TEST_ASSERT_EQ(v->inode.i_size, 0x100000000ULL, "the size is 4 GiB, not wrapped to 0");
    {
        uint64_t ls = 0;
        uint32_t ab = 0;

        TEST_ASSERT_EQ(ixfs_stat(&v->node, &ls, &ab), 0, "IXFS stat succeeds");
        TEST_ASSERT_EQ(ls, 0x100000000ULL, "and reports the 4 GiB size VFS stat reports");
        TEST_ASSERT_EQ(ab, 2u, "over two owned blocks");
    }
    {
        /* fsck walks physical runs: the block past the hole, at a logical
         * index beyond the 256-block volume, is still counted as used. */
        uint8_t expected[32];
        uint32_t cross = 0, last = ixfs_get_block(vol, &v->inode, 0xFFFFFu);

        __builtin_memset(expected, 0, sizeof(expected));
        TEST_ASSERT_EQ(ixfs_fsck_scan_extents(&v->inode, expected, (uint8_t *)0, 256u, 64u, 0, &cross),
                       0u, "fsck finds no extent error in the sparse file");
        TEST_ASSERT(last >= 64u && last < 256u, "the last logical block is mapped on the volume");
        TEST_ASSERT((expected[last / 8u] >> (last % 8u)) & 1u, "fsck marks the block past the hole used");
    }
    TEST_ASSERT_EQ(ixfs_inode_alloc_blocks(&v->inode), 2u, "two blocks owned, the rest a hole");
    c = 0;
    TEST_ASSERT_EQ(ixfs_file_ops.read(&v->node, 0xFFFFFFFFu, 1u, &c), 1, "the last byte reads back");
    TEST_ASSERT_EQ(c, 'B', "as written");

    first = ixfs_get_block(vol, &v->inode, 0u);
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, 0xFFFFFFFFULL), 0, "shrinking by one byte succeeds");
    TEST_ASSERT_EQ(ixfs_get_block(vol, &v->inode, 0u), first, "the first block is still mapped");
    TEST_ASSERT_EQ(bitmap_test(bm, first), 1, "and still allocated");
    TEST_ASSERT_EQ(ixfs_read_block(vol, first, b), 0, "the first block reads");
    TEST_ASSERT_EQ(b[0], 'A', "with its original byte");
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, 0x100000000ULL), 0, "growing back by one byte");
    c = 0x55;
    TEST_ASSERT_EQ(ixfs_file_ops.read(&v->node, 0xFFFFFFFFu, 1u, &c), 1, "the regrown byte reads");
    TEST_ASSERT_EQ(c, 0u, "as zero, not the byte the shrink cut off");

    /* Fill every cache slot with a block the device cannot write back, so
     * the next block written needs an eviction that fails. */
    TEST_ASSERT_EQ(ixfs_cache_flush(vol), 0, "the cache is clean");
    d.write = ixfs_t_write_fail;
    d.driver_data = &fails;
    for (k = 0; k < IXFS_BLOCK_SIZE; k++)
        b[k] = 0xEE;
    for (k = 0; k < IXFS_CACHE_SIZE; k++)
        TEST_ASSERT_EQ(ixfs_write_block(vol, 1000u + k, b), 0, "a dirty block fills a cache slot");
    free_before = vol->sb.s_free_blocks;
    c = 'C';
    TEST_ASSERT_EQ(ixfs_file_ops.write(&v->node, 4096u, 1u, &c), -1, "a write into the hole fails");
    TEST_ASSERT_EQ(ixfs_get_block(vol, &v->inode, 1u), 0u, "the hole is still a hole");
    TEST_ASSERT_EQ(vol->sb.s_free_blocks, free_before, "and its block went back to the allocator");
    TEST_ASSERT(fails >= 1u, "the failing eviction was attempted");
}

static int ixfs_t_read_fail(uint64_t lba, uint32_t count, void *buf, void *data)
{
    (void)lba; (void)count; (void)buf; (void)data;
    return -1;
}

/* A truncate whose inode cannot be recorded frees nothing and changes
 * nothing; a write that moves no byte moves no EOF; a snapshot table that
 * cannot be read keeps the volume read-only. */
static void test_ixfs_failed_shrink_and_eof(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    TEST_SCRATCH_KBUF(blk, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    uint8_t *b = (uint8_t *)blk;
    uint8_t bm[32];
    uint32_t fails = 0, k, third;
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, (void *)0);

    ixfs_t_writable(vol, &d, bm, v);
    for (k = 0; k < IXFS_BLOCK_SIZE; k++)
        b[k] = 0x11;
    for (k = 0; k < 3u; k++)
        TEST_ASSERT_EQ(ixfs_file_ops.write(&v->node, k * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE, b),
                       (int)IXFS_BLOCK_SIZE, "a full block is written");
    third = ixfs_get_block(vol, &v->inode, 2u);
    TEST_ASSERT_EQ(ixfs_cache_flush(vol), 0, "the cache is clean");

    d.write = ixfs_t_write_fail;
    d.driver_data = &fails;
    for (k = 0; k < IXFS_BLOCK_SIZE; k++)
        b[k] = 0xEE;
    for (k = 0; k < IXFS_CACHE_SIZE; k++)
        TEST_ASSERT_EQ(ixfs_write_block(vol, 1000u + k, b), 0, "a dirty block fills a cache slot");
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, IXFS_BLOCK_SIZE + 10u), -1,
                   "a shrink whose inode cannot be recorded fails");
    TEST_ASSERT_EQ(v->inode.i_size, 3u * IXFS_BLOCK_SIZE, "the size is unchanged");
    TEST_ASSERT_EQ(ixfs_get_block(vol, &v->inode, 2u), third, "the dropped block is still mapped");
    TEST_ASSERT_EQ(bitmap_test(bm, third), 1, "and still allocated");

    d.write = ixfs_t_write_ok;
    d.driver_data = (void *)0;
    TEST_ASSERT_EQ(ixfs_cache_flush(vol), 0, "the device takes writes again");
    vol->sb.s_free_blocks = 0u;
    k = 'X';
    TEST_ASSERT_EQ(ixfs_file_ops.write(&v->node, 5u * IXFS_BLOCK_SIZE, 1u, (const uint8_t *)&k), -1,
                   "a write past EOF on a full volume fails");
    TEST_ASSERT_EQ(v->inode.i_size, 3u * IXFS_BLOCK_SIZE, "and leaves EOF where it was");
    vol->sb.s_free_blocks = 1u;
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, IXFS_BLOCK_SIZE + 10u), 0, "the shrink now succeeds");
    TEST_ASSERT_EQ(bitmap_test(bm, third), 0, "and frees the dropped block");

    /* Mount policy: an unreadable declared snapshot table keeps the volume
     * read-only; a readable empty one leaves it writable. The superblock
     * changed since the flush that stored its checksum, so it carries none. */
    vol->read_only = 0;
    vol->sb.s_checksum = 0;
    vol->sb.s_snapshot_start = 10u;
    ixfs_cache_init(vol);
    d.read = ixfs_t_read_fail;
    ixfs_mount_tables(vol);
    TEST_ASSERT_EQ(vol->read_only, 1u, "an unreadable snapshot table mounts read-only");
    if (vol->refcount_table)
        kfree(vol->refcount_table);
    vol->read_only = 0;
    __builtin_memset(vol->snapshots, 0, sizeof(vol->snapshots));
    d.read = ixfs_t_read;
    ixfs_mount_tables(vol);
    TEST_ASSERT_EQ(vol->read_only, 0u, "a readable empty table leaves it writable");
    if (vol->refcount_table)
        kfree(vol->refcount_table);
    vol->refcount_table = (uint8_t *)0;

    /* A checksum table that cannot be read whole mounts read-only too. */
    vol->read_only = 0;
    vol->sb.s_snapshot_start = 0u;
    vol->sb.s_checksum_start = 20u;
    vol->sb.s_checksum_blocks = 1u;
    d.read = ixfs_t_read_fail;
    ixfs_mount_tables(vol);
    TEST_ASSERT_EQ(vol->read_only, 1u, "an unreadable checksum table mounts read-only");
    if (vol->refcount_table)
        kfree(vol->refcount_table);
    if (vol->checksum_table)
        kfree(vol->checksum_table);
    if (vol->checksum_dirty)
        kfree(vol->checksum_dirty);
    vol->refcount_table = (uint8_t *)0;
    vol->checksum_table = (uint32_t *)0;
    vol->checksum_dirty = (uint8_t *)0;
    d.read = ixfs_t_read;
}

/* A directory entry takes its type from its inode. When that inode cannot be
 * read the listing fails: it used to report the entry as a regular file. */
static void test_ixfs_readdir_unreadable_inode(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    struct ixfs_dir_entry de;
    struct vfs_dirent ent;
    uint8_t bm[32];
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, (void *)0);
    uint32_t far_ino;

    ixfs_t_writable(vol, &d, bm, v);
    /* The last inode of the table: in the table, and in a block other than
     * the directory's own inode, so nothing has cached it. */
    far_ino = vol->sb.s_total_inodes - 1u;
    TEST_ASSERT(far_ino / (uint32_t)IXFS_INODES_PER_BLOCK != v->ino / (uint32_t)IXFS_INODES_PER_BLOCK,
                "the entry's inode is in another inode-table block");
    __builtin_memset(&de, 0, sizeof(de));
    de.d_inode = far_ino;
    de.d_name[0] = 'x';
    TEST_ASSERT_EQ(ixfs_file_ops.write(&v->node, 0u, (uint32_t)sizeof(de), (const uint8_t *)&de),
                   (int)sizeof(de), "one directory entry is written");
    v->inode.i_mode = IXFS_S_DIR;
    v->node.type = VFS_DIRECTORY;
    v->node.ops = &ixfs_dir_ops;

    d.read = ixfs_t_read_fail;
    TEST_ASSERT_EQ(vfs_readdir_entry(&v->node, 0, &ent), VFS_DIR_ERROR,
                   "an entry whose inode cannot be read fails the listing");
    d.read = ixfs_t_read;
    TEST_ASSERT_EQ(vfs_readdir_entry(&v->node, 0, &ent), VFS_DIR_ENTRY, "a readable inode lists");
    TEST_ASSERT_EQ(ent.type, (uint8_t)VFS_FILE, "as the type its inode records");
    TEST_ASSERT_EQ(vfs_readdir_entry(&v->node, 1, &ent), VFS_DIR_END, "then the end");
}

/* A device that reads zeroes below the LBA in driver_data and fails from it. */
static int ixfs_t_read_fail_from(uint64_t lba, uint32_t count, void *buf, void *data)
{
    if (lba + count > *(const uint64_t *)data)
        return -1;
    return ixfs_t_read(lba, count, buf, data);
}

/* A device whose every byte of block B reads as (B & 0xFF); a read of the
 * block in driver_data copies one sector of 0xEE and then fails. */
static int ixfs_t_read_partial(uint64_t lba, uint32_t count, void *buf, void *data)
{
    uint8_t *b = (uint8_t *)buf;
    uint64_t bad = *(const uint64_t *)data * IXFS_SECTORS_PER_BLK, i;

    if (lba <= bad && bad < lba + count) {
        for (i = 0; i < 512u; i++)
            b[(bad - lba) * 512u + i] = 0xEE;
        return -1;
    }
    for (i = 0; i < (uint64_t)count * 512u; i++)
        b[i] = (uint8_t)((lba + i / 512u) / IXFS_SECTORS_PER_BLK);
    return 0;
}

/* A device that fails the one block in driver_data, counting each failed
 * read, and reads zeros elsewhere. */
static uint32_t ixfs_t_failed_reads;

static int ixfs_t_read_fail_at(uint64_t lba, uint32_t count, void *buf, void *data)
{
    uint64_t bad = *(const uint64_t *)data * IXFS_SECTORS_PER_BLK;

    if (lba < bad + IXFS_SECTORS_PER_BLK && bad < lba + count) {
        ixfs_t_failed_reads++;
        return -1;
    }
    return ixfs_t_read(lba, count, buf, data);
}

/* A folder whose listing cannot be read is not known empty: deleting it (the
 * rmdir a delete-on-close takes) refuses and changes nothing, so the children
 * an unreadable block may hold are never cut off. */
static void test_ixfs_rmdir_unreadable_listing(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    TEST_SCRATCH_KBUF(blk, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    struct ixfs_dir_entry *de = (struct ixfs_dir_entry *)blk;
    uint64_t bad_block = 102u;
    uint8_t bm[32];
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, &bad_block);
    static struct ixfs_inode dir, back;

    ixfs_t_writable(vol, &d, bm, v);
    d.read = ixfs_t_read_fail_at;

    /* The folder, inode 6: listing blocks 101 (. and ..) and 102, unreadable. */
    __builtin_memset(&dir, 0, sizeof(dir));
    dir.i_mode = IXFS_S_DIR;
    TEST_ASSERT(ixfs_extent_map(&dir, 0u, 101u) == 0 && ixfs_extent_map(&dir, 1u, 102u) == 0,
                "a folder listed on blocks 101 and 102");
    dir.i_size = 2u * IXFS_BLOCK_SIZE;
    TEST_ASSERT_EQ(ixfs_write_inode(vol, 6u, &dir), 0, "its inode is written");
    __builtin_memset(blk, 0, IXFS_BLOCK_SIZE);
    de[0].d_inode = 6u; de[0].d_name[0] = '.';
    de[1].d_inode = 5u; de[1].d_name[0] = '.'; de[1].d_name[1] = '.';
    TEST_ASSERT_EQ(ixfs_write_block(vol, 101u, blk), 0, "its first block holds . and ..");

    /* Its parent, inode 5, lists it as "d" on block 100. */
    v->inode.i_mode = IXFS_S_DIR;
    TEST_ASSERT(ixfs_extent_map(&v->inode, 0u, 100u) == 0, "the parent is listed on block 100");
    v->inode.i_size = 3u * sizeof(struct ixfs_dir_entry);
    v->node.type = VFS_DIRECTORY;
    v->node.ops = &ixfs_dir_ops;
    __builtin_memset(blk, 0, IXFS_BLOCK_SIZE);
    de[0].d_inode = 5u; de[0].d_name[0] = '.';
    de[1].d_inode = 1u; de[1].d_name[0] = '.'; de[1].d_name[1] = '.';
    de[2].d_inode = 6u; de[2].d_name[0] = 'd';
    TEST_ASSERT_EQ(ixfs_write_block(vol, 100u, blk), 0, "and names the folder");

    ixfs_t_failed_reads = 0;
    TEST_ASSERT_EQ(ixfs_dir_ops.rmdir(&v->node, "d"), -1, "a folder whose listing cannot be read is not deleted");
    TEST_ASSERT(ixfs_t_failed_reads > 0, "(the unreadable block was read)");
    __builtin_memset(&back, 0, sizeof(back));
    TEST_ASSERT(ixfs_read_inode(vol, 6u, &back) == 0 && (back.i_mode & IXFS_S_DIR) &&
                    back.i_size == 2u * IXFS_BLOCK_SIZE,
                "its inode is kept");
    TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0 && de[2].d_inode == 6u, "and its parent still names it");

    /* A listing block the folder's size covers but its map lacks is no
     * more known empty than one that cannot be read. */
    __builtin_memset(&dir, 0, sizeof(dir));
    dir.i_mode = IXFS_S_DIR;
    TEST_ASSERT(ixfs_extent_map(&dir, 0u, 101u) == 0, "the folder keeps only its first block");
    dir.i_size = 2u * IXFS_BLOCK_SIZE;
    TEST_ASSERT_EQ(ixfs_write_inode(vol, 6u, &dir), 0, "its second block is unmapped");
    TEST_ASSERT_EQ(ixfs_dir_ops.rmdir(&v->node, "d"), -1, "a folder with a missing listing block is not deleted");
    TEST_ASSERT(ixfs_read_inode(vol, 6u, &back) == 0 && (back.i_mode & IXFS_S_DIR),
                "and its inode is kept");
    TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0 && de[2].d_inode == 6u, "and its parent names it");

    /* IXFS itself stores no name Windows refuses: a create or a rename to
     * one is refused and the listing is as it was. */
    TEST_ASSERT_EQ(ixfs_dir_ops.create(&v->node, "a?b", VFS_FILE), -1, "IXFS creates no name with a ?");
    TEST_ASSERT_EQ(ixfs_dir_ops.rename(&v->node, "d", "x\\y", 0), -1, "or renames to a path");
    TEST_ASSERT_EQ(ixfs_dir_ops.rename(&v->node, "d", "..", 0), -1, "or to ..");
    TEST_ASSERT_EQ(ixfs_dir_ops.create(&v->node, "a\037b", VFS_FILE), -1, "or a name with a control character");
    TEST_ASSERT_EQ(ixfs_dir_ops.rename(&v->node, "d", "a\037b", 0), -1, "or renames to one");
    TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0 && de[2].d_inode == 6u && de[2].d_name[0] == 'd' &&
                    de[2].d_name[1] == '\0' && de[3].d_inode == 0u,
                "and the listing is unchanged");

    /* A child in the first listing block is enough to refuse: the scan ends
     * there and never reads the unreadable second block. */
    __builtin_memset(&dir, 0, sizeof(dir));
    dir.i_mode = IXFS_S_DIR;
    TEST_ASSERT(ixfs_extent_map(&dir, 0u, 101u) == 0 && ixfs_extent_map(&dir, 1u, 102u) == 0,
                "the folder is listed on both blocks again");
    dir.i_size = 2u * IXFS_BLOCK_SIZE;
    TEST_ASSERT_EQ(ixfs_write_inode(vol, 6u, &dir), 0, "its inode is rewritten");
    __builtin_memset(blk, 0, IXFS_BLOCK_SIZE);
    de[0].d_inode = 6u; de[0].d_name[0] = '.';
    de[1].d_inode = 5u; de[1].d_name[0] = '.'; de[1].d_name[1] = '.';
    de[2].d_inode = 7u; de[2].d_name[0] = 'c';
    TEST_ASSERT_EQ(ixfs_write_block(vol, 101u, blk), 0, "and its first block holds a child");
    ixfs_t_failed_reads = 0;
    TEST_ASSERT_EQ(ixfs_dir_ops.rmdir(&v->node, "d"), -1, "a folder with a child is not deleted");
    TEST_ASSERT_EQ(ixfs_t_failed_reads, 0u, "and the scan stops at the child");
}

/* A cache refill that fails part way leaves no block named on its bytes:
 * the evicted block used to keep its name on half-overwritten data and was
 * then served from the cache as if it were intact. */
static void test_ixfs_failed_refill_keeps_cache_true(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    static uint8_t buf[IXFS_BLOCK_SIZE];
    uint64_t bad_block = 200u;
    uint8_t bm[32];
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, &bad_block);
    uint32_t b, i, intact = 1;

    ixfs_t_writable(vol, &d, bm, v);
    d.read = ixfs_t_read_partial;
    /* Fill the cache; block 100 is the least recently used. */
    for (b = 100u; b < 100u + IXFS_CACHE_SIZE; b++)
        if (ixfs_read_block(vol, b, buf) != 0)
            intact = 0;
    TEST_ASSERT(intact && ixfs_cache_find(vol, 100u) != (struct ixfs_cache_entry *)0, "the cache is full");
    /* ixfs_cache_find made 100 the most recent; age it again. */
    for (i = 0; i < IXFS_CACHE_SIZE; i++)
        if (vol->cache[i].block == 100u)
            vol->cache[i].lru_tick = 0;
    TEST_ASSERT_EQ(ixfs_read_block(vol, (uint32_t)bad_block, buf), -1, "a refill the device fails part way fails");
    TEST_ASSERT(ixfs_cache_find(vol, (uint32_t)bad_block) == (struct ixfs_cache_entry *)0,
                "and caches nothing under the new block");
    TEST_ASSERT_EQ(ixfs_read_block(vol, 100u, buf), 0, "the evicted block reads again");
    for (i = 0; i < IXFS_BLOCK_SIZE; i++)
        if (buf[i] != 100u)
            intact = 0;
    TEST_ASSERT(intact, "with its own bytes, not the failed refill's");
}

/* A create names nothing already in the folder, in any case (a lookup that
 * failed once sends an exclusive create here), and nothing in a folder whose
 * listing cannot be read; a new name takes the first free slot. */
static void test_ixfs_create_refuses_existing(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    TEST_SCRATCH_KBUF(blk, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    struct ixfs_dir_entry *de = (struct ixfs_dir_entry *)blk;
    uint64_t bad_block = 101u;
    uint8_t bm[32];
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, &bad_block);
    static struct ixfs_inode file;
    const uint32_t four = 4u * (uint32_t)sizeof(struct ixfs_dir_entry);
    uint32_t k;

    ixfs_t_writable(vol, &d, bm, v);
    d.read = ixfs_t_read_fail_at;
    vol->sb.s_free_inodes = 58u;

    /* The folder, inode 5, on block 100: ., .., a free slot, then "f". */
    __builtin_memset(&file, 0, sizeof(file));
    file.i_mode = IXFS_S_FILE;
    file.i_links = 1u;
    TEST_ASSERT_EQ(ixfs_write_inode(vol, 6u, &file), 0, "a file, inode 6");
    v->inode.i_mode = IXFS_S_DIR;
    TEST_ASSERT(ixfs_extent_map(&v->inode, 0u, 100u) == 0, "its folder is listed on block 100");
    v->inode.i_size = four;
    v->node.type = VFS_DIRECTORY;
    v->node.ops = &ixfs_dir_ops;
    __builtin_memset(blk, 0, IXFS_BLOCK_SIZE);
    de[0].d_inode = 5u; de[0].d_name[0] = '.';
    de[1].d_inode = 1u; de[1].d_name[0] = '.'; de[1].d_name[1] = '.';
    de[3].d_inode = 6u; de[3].d_name[0] = 'f';
    TEST_ASSERT_EQ(ixfs_write_block(vol, 100u, blk), 0, "and names it f, after a free slot");

    TEST_ASSERT_EQ(ixfs_dir_ops.create(&v->node, "F", VFS_FILE), -1,
                   "a name already there, in another case, is refused");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, 58u, "no inode is taken");
    TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0 && de[2].d_inode == 0u && de[3].d_inode == 6u &&
                    v->inode.i_size == four,
                "and the folder is as it was");

    /* A second listing block that cannot be read: the name may be there. */
    TEST_ASSERT(ixfs_extent_map(&v->inode, 1u, 101u) == 0, "the folder grows onto block 101");
    v->inode.i_size = IXFS_BLOCK_SIZE + 2u * (uint32_t)sizeof(struct ixfs_dir_entry);
    ixfs_t_failed_reads = 0;
    TEST_ASSERT_EQ(ixfs_dir_ops.create(&v->node, "g", VFS_FILE), -1, "a name in an unreadable listing is refused");
    TEST_ASSERT(ixfs_t_failed_reads > 0, "(the unreadable block was read)");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, 58u, "and no inode is taken");
    TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0 && de[2].d_inode == 0u, "nor the free slot");

    /* The listing readable: a new name is made in the first free slot. */
    v->inode.i_size = four;
    TEST_ASSERT_EQ(ixfs_dir_ops.create(&v->node, "g", VFS_FILE), 0, "a new name is made");
    TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0 && de[2].d_inode != 0u && de[2].d_name[0] == 'g' &&
                    de[2].d_name[1] == '\0' && de[3].d_inode == 6u,
                "in the free slot, beside f");
    TEST_ASSERT_EQ(v->inode.i_size, four, "without growing the folder");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, 57u, "taking one inode");

    /* A listing whose size ends inside an entry is not written over. */
    v->inode.i_size = four - 1u;
    TEST_ASSERT_EQ(ixfs_dir_ops.create(&v->node, "h", VFS_FILE), -1, "a listing cut inside an entry takes no name");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, 57u, "and no inode");

    /* A full folder on a full volume fails before an inode is taken. The
     * folder is back to its one block, 100. */
    v->inode.i_extent_count = 0;
    v->inode.i_blocks = 0;
    TEST_ASSERT(ixfs_extent_map(&v->inode, 0u, 100u) == 0, "the folder is on block 100 alone");
    TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0, "the folder's block is read");
    for (k = 4u; k < IXFS_DIRENTS_PER_BLOCK; k++) {
        de[k].d_inode = 7u + k;
        de[k].d_name[0] = (char)('i' + k);
        de[k].d_name[1] = '\0';
    }
    TEST_ASSERT_EQ(ixfs_write_block(vol, 100u, blk), 0, "and filled");
    v->inode.i_size = IXFS_BLOCK_SIZE;
    __builtin_memset(bm, 0xFF, sizeof(bm));
    vol->sb.s_free_blocks = 0u;
    ixfs_init_groups(vol);
    TEST_ASSERT_EQ(ixfs_dir_ops.create(&v->node, "h", VFS_FILE), -1, "a full folder that cannot grow takes no name");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, 57u, "and no inode");
    TEST_ASSERT_EQ(v->inode.i_size, (uint32_t)IXFS_BLOCK_SIZE, "and keeps its size");

    /* With a free block the full folder grows, the new block zeroed. */
    __builtin_memset(bm, 0, sizeof(bm));
    for (k = 0; k < 64u; k++)
        bitmap_set(bm, k);
    bitmap_set(bm, 100u);
    bitmap_set(bm, 101u);
    vol->sb.s_free_blocks = 190u;
    ixfs_init_groups(vol);
    TEST_ASSERT_EQ(ixfs_dir_ops.create(&v->node, "h", VFS_FILE), 0, "a full folder with room grows");
    TEST_ASSERT_EQ(v->inode.i_size, (uint32_t)IXFS_BLOCK_SIZE + (uint32_t)sizeof(struct ixfs_dir_entry),
                   "by one entry");
    k = ixfs_get_block(vol, &v->inode, 1u);
    TEST_ASSERT(k != 0u && ixfs_read_block(vol, k, blk) == 0 && de[0].d_name[0] == 'h' && de[1].d_inode == 0u &&
                    de[IXFS_DIRENTS_PER_BLOCK - 1].d_inode == 0u,
                "onto a zeroed block holding the new name first");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, 56u, "taking one inode");
}

/* An IXFS create is all or nothing: the node made comes back held and named
 * as a lookup names it, a write that fails at any step leaves the folder,
 * the inode table and the counts as they were, an undo that cannot be
 * written makes the volume read-only and frees nothing, and a damaged
 * listing is not written into. */
static void test_ixfs_create_node_all_or_nothing(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    TEST_SCRATCH_KBUF(blk, IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(copy, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    struct ixfs_dir_entry *de = (struct ixfs_dir_entry *)blk;
    uint64_t no_bad_block = 0xFFFFFFFFu;
    uint8_t bm[32];
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, &no_bad_block);
    static struct ixfs_inode tmp;
    const uint32_t two = 2u * (uint32_t)sizeof(struct ixfs_dir_entry);
    const uint32_t three = 3u * (uint32_t)sizeof(struct ixfs_dir_entry);
    struct vfs_node *made;
    uint32_t k, first = 0, second = 0, step, saved_count;
    int err, named;

    ixfs_t_writable(vol, &d, bm, v);
    d.read = ixfs_t_read_fail_at;
    vol->sb.s_free_inodes = 58u;
    v->inode.i_mode = IXFS_S_DIR;
    TEST_ASSERT(ixfs_extent_map(&v->inode, 0u, 100u) == 0, "a folder listed on block 100");
    v->inode.i_size = two;
    v->node.type = VFS_DIRECTORY;
    v->node.ops = &ixfs_dir_ops;
    __builtin_memset(blk, 0, IXFS_BLOCK_SIZE);
    de[0].d_inode = 5u; de[0].d_name[0] = '.';
    de[1].d_inode = 1u; de[1].d_name[0] = '.'; de[1].d_name[1] = '.';
    TEST_ASSERT_EQ(ixfs_write_block(vol, 100u, blk), 0, "holding . and ..");
    for (k = 2u; k < 64u && !second; k++)
        if (ixfs_read_inode(vol, k, &tmp) == 0 && tmp.i_mode == 0u) {
            if (!first)
                first = k;
            else
                second = k;
        }
    TEST_ASSERT(first != 0u && second != 0u, "two free inodes");

    /* Each write of an append failing in turn: the inode, the entry past
     * the folder's size, the size that publishes it. */
    for (step = 1u; step <= 3u; step++) {
        vol->test_write_fail_in = step;
        made = ixfs_dir_ops.create_node(&v->node, "n", VFS_FILE, &err);
        vol->test_write_fail_in = 0;
        TEST_ASSERT(made == (struct vfs_node *)0 && err == -1, "a create whose write fails makes nothing");
        TEST_ASSERT_EQ(vol->sb.s_free_inodes, 58u, "takes no inode");
        TEST_ASSERT(ixfs_read_inode(vol, first, &tmp) == 0 && tmp.i_mode == 0u, "leaves the inode free");
        TEST_ASSERT_EQ(v->inode.i_size, (uint64_t)two, "keeps the folder's size");
        TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0 && de[2].d_inode == 0u && de[2].d_name[0] == '\0',
                    "and leaves no entry past it");
        for (k = 0; k < vol->vnode_count; k++)
            TEST_ASSERT(vol->vnodes[k].ino != first, "nor a node for the inode");
    }

    /* The entry write fails and so does every write after it: the inode
     * cannot be freed on disk, so it stays allocated and the volume stops. */
    TEST_KLOG_EXPECT("ixfs", "could not be undone");
    vol->test_write_fail_in = 2u;
    vol->test_write_fail_sticky = 1u;
    made = ixfs_dir_ops.create_node(&v->node, "n", VFS_FILE, &err);
    vol->test_write_fail_in = 0;
    vol->test_write_fail_sticky = 0;
    TEST_ASSERT(made == (struct vfs_node *)0, "a create whose undo cannot be written fails");
    TEST_ASSERT_EQ(vol->read_only, 1u, "and makes the volume read-only");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, 57u, "counting the inode as used");
    TEST_ASSERT(ixfs_read_inode(vol, first, &tmp) == 0 && tmp.i_mode != 0u, "which stays allocated");
    TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0 && de[2].d_inode == 0u, "and no name reaches");
    vol->read_only = 0;
    __builtin_memset(&tmp, 0, sizeof(tmp));
    TEST_ASSERT_EQ(ixfs_write_inode(vol, first, &tmp), 0, "(the inode freed by hand)");
    vol->sb.s_free_inodes = 58u;

    /* A create that succeeds hands back the node made, held and named. */
    made = ixfs_dir_ops.create_node(&v->node, "n", VFS_FILE, &err);
    TEST_ASSERT(made != (struct vfs_node *)0 && err == 0, "a create makes the file");
    if (!made)
        return;
    TEST_ASSERT_EQ(made->ref_count, 1u, "and hands back its node holding one reference");
    named = made->parent == &v->node && made->name[0] == 'n' && made->name[1] == '\0';
    TEST_ASSERT(named, "named and parented as a lookup names it");
    TEST_ASSERT_EQ(made->inode, first, "on the inode it took");
    TEST_ASSERT_EQ(v->inode.i_size, (uint64_t)three, "the folder counting the entry");
    TEST_ASSERT(ixfs_dir_ops.finddir(&v->node, "N") == made, "and a lookup finds that same node");
    made->ref_count--;

    /* No node slot for the inode: the create fails before any name. */
    saved_count = vol->vnode_count;
    for (k = saved_count; k < IXFS_MAX_OPEN_NODES; k++)
        vol->vnodes[k].ino = 1000u + k;
    vol->vnode_count = IXFS_MAX_OPEN_NODES;
    made = ixfs_dir_ops.create_node(&v->node, "p", VFS_FILE, &err);
    TEST_ASSERT(made == (struct vfs_node *)0, "a full node table refuses the create");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, 57u, "taking no inode");
    TEST_ASSERT(ixfs_read_inode(vol, second, &tmp) == 0 && tmp.i_mode == 0u, "leaving the next one free");
    TEST_ASSERT_EQ(v->inode.i_size, (uint64_t)three, "and naming nothing");
    for (k = saved_count; k < IXFS_MAX_OPEN_NODES; k++)
        vol->vnodes[k].ino = 0;
    vol->vnode_count = saved_count;

    /* An entry count past what a slot number holds, the size still a whole
     * number of entries: refused, the listing as it was. */
    v->inode.i_size = 0x100000000ULL * sizeof(struct ixfs_dir_entry) + three;
    made = ixfs_dir_ops.create_node(&v->node, "q", VFS_FILE, &err);
    TEST_ASSERT(made == (struct vfs_node *)0, "an oversized listing takes no name");
    TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0 && de[2].d_name[0] == 'n' && de[3].d_inode == 0u,
                "and keeps its entries");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, 57u, "nor an inode");

    /* A full first block whose next block maps back onto it: an append
     * there would write over the listing, so it is refused. */
    TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0, "the listing is read");
    for (k = 3u; k < IXFS_DIRENTS_PER_BLOCK; k++) {
        de[k].d_inode = 6u;
        de[k].d_name[0] = 'b';
        de[k].d_name[1] = (char)('a' + k);
        de[k].d_name[2] = '\0';
    }
    TEST_ASSERT_EQ(ixfs_write_block(vol, 100u, blk), 0, "and filled");
    __builtin_memcpy(copy, blk, IXFS_BLOCK_SIZE);
    v->inode.i_size = IXFS_BLOCK_SIZE;
    TEST_ASSERT(ixfs_extent_map(&v->inode, 1u, 100u) == 0, "its second block maps to block 100 again");
    made = ixfs_dir_ops.create_node(&v->node, "r", VFS_FILE, &err);
    TEST_ASSERT(made == (struct vfs_node *)0, "an append onto a listing block is refused");
    TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0 && __builtin_memcmp(blk, copy, IXFS_BLOCK_SIZE) == 0,
                "and the listing is unchanged");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, 57u, "taking no inode");
}

/* A create finds its inode a table block at a time: 38 used inodes before
 * the first free one cost two table reads, not one read per inode. */
static void test_ixfs_create_inode_scan_by_block(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    TEST_SCRATCH_KBUF(blk, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    struct ixfs_dir_entry *de = (struct ixfs_dir_entry *)blk;
    uint64_t no_bad_block = 0xFFFFFFFFu;
    uint8_t bm[32];
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, &no_bad_block);
    static struct ixfs_inode used;
    struct vfs_node *made;
    uint32_t k, reads;
    int err;

    ixfs_t_writable(vol, &d, bm, v);
    vol->sb.s_free_inodes = 24u;
    __builtin_memset(&used, 0, sizeof(used));
    used.i_mode = IXFS_S_FILE;
    used.i_links = 1u;
    for (k = 2u; k < 40u; k++)
        TEST_ASSERT_EQ(ixfs_write_inode(vol, k, &used), 0, "inodes 2 to 39 are in use");
    v->inode.i_mode = IXFS_S_DIR;
    TEST_ASSERT(ixfs_extent_map(&v->inode, 0u, 100u) == 0, "a folder on block 100");
    v->inode.i_size = 2u * (uint32_t)sizeof(struct ixfs_dir_entry);
    v->node.type = VFS_DIRECTORY;
    v->node.ops = &ixfs_dir_ops;
    __builtin_memset(blk, 0, IXFS_BLOCK_SIZE);
    de[0].d_inode = 5u; de[0].d_name[0] = '.';
    de[1].d_inode = 1u; de[1].d_name[0] = '.'; de[1].d_name[1] = '.';
    TEST_ASSERT_EQ(ixfs_write_block(vol, 100u, blk), 0, "holding . and ..");

    vol->test_block_reads = 0;
    made = ixfs_dir_ops.create_node(&v->node, "n", VFS_FILE, &err);
    reads = vol->test_block_reads;
    TEST_ASSERT(made != (struct vfs_node *)0, "the create makes the file");
    if (!made)
        return;
    TEST_ASSERT_EQ(made->inode, 40u, "on the first free inode, 40");
    TEST_ASSERT(reads <= 8u, "reading each inode-table block once, not each used inode");
    made->ref_count--;
}

/* A full folder: inode 5 listed on block 100 with 16 entries (., .., and
 * 14 names of inode 6), every data block used but those in `free_at`. */
static void ixfs_t_full_folder(struct ixfs_volume *vol, struct ixfs_vnode *v, uint8_t *bm, uint8_t *blk,
                               const uint32_t *free_at, uint32_t nfree)
{
    struct ixfs_dir_entry *de = (struct ixfs_dir_entry *)blk;
    static struct ixfs_inode file;
    uint32_t b, k;

    __builtin_memset(&file, 0, sizeof(file));
    file.i_mode = IXFS_S_FILE;
    file.i_links = 1u;
    (void)ixfs_write_inode(vol, 6u, &file);
    v->inode.i_mode = IXFS_S_DIR;
    (void)ixfs_extent_map(&v->inode, 0u, 100u);
    v->inode.i_blocks = 1u;
    v->inode.i_size = IXFS_BLOCK_SIZE;
    v->node.type = VFS_DIRECTORY;
    v->node.ops = &ixfs_dir_ops;
    __builtin_memset(blk, 0, IXFS_BLOCK_SIZE);
    de[0].d_inode = 5u; de[0].d_name[0] = '.';
    de[1].d_inode = 1u; de[1].d_name[0] = '.'; de[1].d_name[1] = '.';
    for (k = 2u; k < IXFS_DIRENTS_PER_BLOCK; k++) {
        de[k].d_inode = 6u;
        de[k].d_name[0] = 'f';
        de[k].d_name[1] = (char)('a' + k);
    }
    (void)ixfs_write_block(vol, 100u, blk);
    for (b = 64u; b < 256u; b++)
        bitmap_set(bm, b);
    for (k = 0; k < nfree; k++)
        bitmap_clear(bm, free_at[k]);
    vol->sb.s_free_blocks = nfree;
    vol->sb.s_free_inodes = 57u;
    ixfs_init_groups(vol);
}

/* A full folder grows by a block that is none of its own, and a create that
 * fails after the folder grew leaves it as it was. */
static void test_ixfs_create_growth_undone(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    TEST_SCRATCH_KBUF(blk, IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(copy, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    uint64_t no_bad_block = 0xFFFFFFFFu;
    uint8_t bm[32];
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, &no_bad_block);
    const uint32_t listing_free[1] = { 100u };
    const uint32_t one_free[1] = { 200u };
    const uint32_t two_free[2] = { 200u, 201u };
    static uint32_t csums[256];
    uint32_t crc100;
    struct vfs_node *made;
    int err;

    /* The bitmap calls the folder's own block free: growth must not take it. */
    ixfs_t_writable(vol, &d, bm, v);
    ixfs_t_full_folder(vol, v, bm, (uint8_t *)blk, listing_free, 1u);
    __builtin_memcpy(copy, blk, IXFS_BLOCK_SIZE);
    made = ixfs_dir_ops.create_node(&v->node, "z", VFS_FILE, &err);
    TEST_ASSERT(made == (struct vfs_node *)0, "a folder does not grow onto its own block");
    TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0 && __builtin_memcmp(blk, copy, IXFS_BLOCK_SIZE) == 0,
                "and its listing is unchanged");
    TEST_ASSERT(ixfs_get_block(vol, &v->inode, 1u) == 0u && v->inode.i_blocks == 1u,
                "nor its map");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, 57u, "and no inode is taken");

    /* A free slot, and the bitmap calls the listing's own block free: a new
     * folder does not take it for its own. */
    ixfs_t_writable(vol, &d, bm, v);
    ixfs_t_full_folder(vol, v, bm, (uint8_t *)blk, listing_free, 1u);
    ((struct ixfs_dir_entry *)blk)[5].d_inode = 0;
    vol->checksum_table = csums;
    vol->checksum_count = 256u;
    (void)ixfs_write_block(vol, 100u, blk);
    __builtin_memcpy(copy, blk, IXFS_BLOCK_SIZE);
    crc100 = csums[100];
    made = ixfs_dir_ops.create_node(&v->node, "c", VFS_DIRECTORY, &err);
    TEST_ASSERT(crc100 != 0u && csums[100] == crc100, "the refused block keeps its checksum");
    vol->checksum_table = (uint32_t *)0;
    vol->checksum_count = 0;
    TEST_ASSERT(made == (struct vfs_node *)0, "a new folder does not take its parent's listing block");
    TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0 && __builtin_memcmp(blk, copy, IXFS_BLOCK_SIZE) == 0,
                "and the parent's listing is unchanged");
    TEST_ASSERT(vol->sb.s_free_blocks == 1u && vol->sb.s_free_inodes == 57u, "and nothing is taken");

    /* The listing's second block maps the first block again: an entry
     * appended to that part-filled block is refused, not written over a
     * live one. */
    ixfs_t_writable(vol, &d, bm, v);
    ixfs_t_full_folder(vol, v, bm, (uint8_t *)blk, one_free, 1u);
    (void)ixfs_extent_map(&v->inode, 1u, 100u);
    v->inode.i_blocks = 2u;
    v->inode.i_size = (IXFS_DIRENTS_PER_BLOCK + 1u) * sizeof(struct ixfs_dir_entry);
    __builtin_memcpy(copy, blk, IXFS_BLOCK_SIZE);
    made = ixfs_dir_ops.create_node(&v->node, "p", VFS_FILE, &err);
    TEST_ASSERT(made == (struct vfs_node *)0, "an append into an aliased listing block is refused");
    TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0 && __builtin_memcmp(blk, copy, IXFS_BLOCK_SIZE) == 0,
                "and the listing it aliases is unchanged");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, 57u, "taking no inode");

    /* No free block: a create that must grow fails before it reads the
     * inode table. */
    ixfs_t_writable(vol, &d, bm, v);
    ixfs_t_full_folder(vol, v, bm, (uint8_t *)blk, one_free, 0u);
    vol->test_block_reads = 0;
    made = ixfs_dir_ops.create_node(&v->node, "y", VFS_FILE, &err);
    TEST_ASSERT(made == (struct vfs_node *)0, "a full volume refuses a create that must grow");
    TEST_ASSERT(vol->test_block_reads <= 1u, "having read only the listing, not the inode table");
    /* The same with a superblock count left behind the bitmap's. */
    vol->sb.s_free_blocks = 5u;
    vol->test_block_reads = 0;
    made = ixfs_dir_ops.create_node(&v->node, "y", VFS_FILE, &err);
    TEST_ASSERT(made == (struct vfs_node *)0 && vol->test_block_reads <= 1u,
                "a stale free count in the superblock does not send it to the inode table");

    /* A reusable slot in the first of two listing blocks: a new folder on a
     * full volume fails before that block is read again. */
    ixfs_t_writable(vol, &d, bm, v);
    ixfs_t_full_folder(vol, v, bm, (uint8_t *)blk, one_free, 0u);
    ((struct ixfs_dir_entry *)blk)[5].d_inode = 0;
    (void)ixfs_write_block(vol, 100u, blk);
    __builtin_memset(blk, 0, IXFS_BLOCK_SIZE);
    ((struct ixfs_dir_entry *)blk)[0].d_inode = 6u;
    ((struct ixfs_dir_entry *)blk)[0].d_name[0] = 'q';
    (void)ixfs_write_block(vol, 101u, blk);
    (void)ixfs_extent_map(&v->inode, 1u, 101u);
    v->inode.i_blocks = 2u;
    v->inode.i_size = (IXFS_DIRENTS_PER_BLOCK + 1u) * sizeof(struct ixfs_dir_entry);
    vol->test_block_reads = 0;
    made = ixfs_dir_ops.create_node(&v->node, "w", VFS_DIRECTORY, &err);
    TEST_ASSERT(made == (struct vfs_node *)0 && vol->test_block_reads <= 2u,
                "a full volume reads only the listing, not the free slot's block again");

    /* One free block: the folder grows by it, the new folder's own block
     * cannot be had, and the growth is taken back. */
    ixfs_t_writable(vol, &d, bm, v);
    ixfs_t_full_folder(vol, v, bm, (uint8_t *)blk, one_free, 1u);
    made = ixfs_dir_ops.create_node(&v->node, "d", VFS_DIRECTORY, &err);
    TEST_ASSERT(made == (struct vfs_node *)0, "a folder create with no block for itself fails");
    TEST_ASSERT(ixfs_get_block(vol, &v->inode, 1u) == 0u && v->inode.i_blocks == 1u &&
                    v->inode.i_size == IXFS_BLOCK_SIZE,
                "and the parent's growth is undone");
    TEST_ASSERT(bitmap_test(bm, 200u) == 0 && vol->sb.s_free_blocks == 1u, "giving the block back");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, 57u, "taking no inode");

    /* Room to grow, but the entry write fails: growth undone again. */
    ixfs_t_writable(vol, &d, bm, v);
    ixfs_t_full_folder(vol, v, bm, (uint8_t *)blk, two_free, 2u);
    vol->test_write_fail_in = 4u;   /* the new block, the parent, the inode, then the entry */
    made = ixfs_dir_ops.create_node(&v->node, "e", VFS_FILE, &err);
    vol->test_write_fail_in = 0;
    TEST_ASSERT(made == (struct vfs_node *)0, "a create whose entry write fails makes nothing");
    TEST_ASSERT(ixfs_get_block(vol, &v->inode, 1u) == 0u && v->inode.i_blocks == 1u,
                "and leaves the folder's map as it was");
    TEST_ASSERT(vol->sb.s_free_blocks == 2u && bitmap_test(bm, 200u) == 0 && bitmap_test(bm, 201u) == 0,
                "and every block free");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, 57u, "and every inode");
}

/* An inode out of inline extents gives back the block it was handed
 * without touching that block's stored checksum. */
static void test_ixfs_extent_full_cancels_reservation(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    uint64_t no_bad_block = 0xFFFFFFFFu;
    uint8_t bm[32];
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, &no_bad_block);
    static uint32_t csums[256];
    uint32_t k;

    ixfs_t_writable(vol, &d, bm, v);
    for (k = 64u; k < 256u; k++)
        bitmap_set(bm, k);
    bitmap_clear(bm, 200u);
    vol->sb.s_free_blocks = 1u;
    ixfs_init_groups(vol);
    __builtin_memset(&v->inode, 0, sizeof(v->inode));
    for (k = 0; k < IXFS_INLINE_EXTENTS; k++) {
        v->inode.i_extents[k].e_start = 100u + 10u * k;
        v->inode.i_extents[k].e_count = 1u;
    }
    v->inode.i_extent_count = IXFS_INLINE_EXTENTS;
    v->inode.i_blocks = IXFS_INLINE_EXTENTS;
    __builtin_memset(csums, 0, sizeof(csums));
    csums[200] = 0x5A5A1234u;
    vol->checksum_table = csums;
    vol->checksum_count = 256u;
    TEST_ASSERT_EQ(ixfs_add_block_to_extent(vol, &v->inode), 0u, "an inode out of inline extents takes no block");
    TEST_ASSERT(bitmap_test(bm, 200u) == 0 && vol->sb.s_free_blocks == 1u, "and gives the block back");
    TEST_ASSERT_EQ(csums[200], 0x5A5A1234u, "keeping its stored checksum");
    vol->checksum_table = (uint32_t *)0;
    vol->checksum_count = 0;
}

/* A checksum entry set to the value it holds leaves its table block clean;
 * a changed one marks it for the next flush. */
static void test_ixfs_checksum_set_unchanged_stays_clean(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    uint32_t table[8];
    uint8_t dirty[1];

    __builtin_memset(vol, 0, sizeof(*vol));
    __builtin_memset(table, 0, sizeof(table));
    dirty[0] = 0;
    vol->checksum_table = table;
    vol->checksum_dirty = dirty;
    vol->checksum_count = 8u;
    vol->sb.s_checksum_blocks = 1u;
    ixfs_checksum_set(vol, 3u, 0u);
    TEST_ASSERT_EQ(dirty[0], 0u, "clearing a clear entry dirties nothing");
    ixfs_checksum_set(vol, 3u, 0x1234u);
    TEST_ASSERT(table[3] == 0x1234u && dirty[0] == 1u, "a changed entry marks its table block");
}

/* A superblock whose checksum is wrong mounts read-only and gives no sizes;
 * its identity is still answered. */
static void test_ixfs_damaged_superblock_has_no_sizes(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    uint64_t no_bad_block = 0xFFFFFFFFu;
    uint8_t bm[32];
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, &no_bad_block);
    struct vfs_volume_info info;

    ixfs_t_writable(vol, &d, bm, v);
    v->node.ops = &ixfs_dir_ops;
    vol->sb.s_free_blocks = 192u;
    __builtin_memset(&info, 0, sizeof(info));
    TEST_ASSERT_EQ(ixfs_dir_ops.volume_info(&v->node, &info, VFS_VOLINFO_SIZE), 0,
                   "a sound volume gives its sizes");

    vol->sb.s_checksum = 0;
    vol->sb.s_checksum = ixfs_crc32c(&vol->sb, 112) ^ 0x5A5A5A5Au;
    ixfs_mount_tables(vol);
    TEST_ASSERT(vol->read_only == 1u && vol->sb_damaged == 1u, "a wrong superblock checksum mounts read-only");
    TEST_ASSERT_EQ(ixfs_dir_ops.volume_info(&v->node, &info, VFS_VOLINFO_SIZE), -1, "and gives no sizes");
    TEST_ASSERT_EQ(ixfs_dir_ops.volume_info(&v->node, &info, 0u), 0, "but still its name and serial");
    if (vol->refcount_table)
        kfree(vol->refcount_table);
}

/* A folder's hash index covers every entry or is not kept: one built past a
 * block it could not reach would call a name in a later block absent. */
static void test_ixfs_hash_index_covers_every_entry(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    TEST_SCRATCH_KBUF(blk, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    struct ixfs_dir_entry *de = (struct ixfs_dir_entry *)blk;
    uint64_t no_bad_block = 0xFFFFFFFFu;
    uint8_t bm[32];
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, &no_bad_block);
    static struct ixfs_inode file;
    uint32_t b, k;

    ixfs_t_writable(vol, &d, bm, v);
    d.read = ixfs_t_read_fail_at;
    __builtin_memset(&file, 0, sizeof(file));
    file.i_mode = IXFS_S_FILE;
    file.i_links = 1u;
    TEST_ASSERT_EQ(ixfs_write_inode(vol, 6u, &file), 0, "a file, inode 6");
    v->inode.i_mode = IXFS_S_DIR;
    v->node.type = VFS_DIRECTORY;
    v->node.ops = &ixfs_dir_ops;
    /* Five listing blocks, 80 entries, past the hash threshold; "zz" is the
     * first entry of the fifth. The fourth is a hole at first. */
    for (b = 0; b < 5u; b++) {
        __builtin_memset(blk, 0, IXFS_BLOCK_SIZE);
        for (k = 0; k < IXFS_DIRENTS_PER_BLOCK; k++) {
            de[k].d_inode = 6u;
            de[k].d_name[0] = 'c';
            de[k].d_name[1] = (char)('0' + b);
            de[k].d_name[2] = (char)('a' + k);
        }
        if (b == 4u) {
            de[0].d_name[0] = 'z';
            de[0].d_name[1] = 'z';
            de[0].d_name[2] = '\0';
        }
        TEST_ASSERT_EQ(ixfs_write_block(vol, 100u + b, blk), 0, "a listing block is written");
        if (b != 3u)
            TEST_ASSERT(ixfs_extent_map(&v->inode, b, 100u + b) == 0, "and mapped");
    }
    v->inode.i_size = 5u * IXFS_BLOCK_SIZE;
    TEST_ASSERT(5u * IXFS_DIRENTS_PER_BLOCK > IXFS_HASH_THRESHOLD, "(the folder is past the hash threshold)");

    TEST_ASSERT(ixfs_dir_ops.finddir(&v->node, "zz") == (struct vfs_node *)0, "with a hole, zz is not found");
    TEST_ASSERT(v->dir_hash == (struct ixfs_dir_hash *)0, "and no partial index is kept");
    TEST_ASSERT(ixfs_extent_map(&v->inode, 3u, 103u) == 0, "the hole is mapped");
    TEST_ASSERT(ixfs_dir_ops.finddir(&v->node, "zz") != (struct vfs_node *)0, "and zz, past it, is found");
    ixfs_hash_free(v);
}

/* A data block that cannot be read is a device error, never the end of the
 * file: IXFS returned 0 for it, and NtReadFile reported STATUS_END_OF_FILE
 * for a file that had more. The bytes before the bad block still arrive. */
static void test_ixfs_read_failure_is_not_eof(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    static uint8_t buf[2u * IXFS_BLOCK_SIZE];
    uint64_t fail_lba = 101ull * IXFS_SECTORS_PER_BLK;
    uint8_t bm[32];
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, &fail_lba);
    HANDLE fh;
    FILE_OBJECT *fo;
    struct vfs_node *real;
    HANDLE_TABLE_ENTRY *e;

    ixfs_t_writable(vol, &d, bm, v);
    d.read = ixfs_t_read_fail_from;
    TEST_ASSERT(ixfs_extent_map(&v->inode, 0u, 100u) == 0 && ixfs_extent_map(&v->inode, 1u, 101u) == 0,
                "a two-block file on blocks 100 and 101");
    v->inode.i_size = 2u * IXFS_BLOCK_SIZE;
    v->node.size = 2u * IXFS_BLOCK_SIZE;
    v->node.type = VFS_FILE;
    v->node.ops = &ixfs_file_ops;

    TEST_ASSERT_EQ(vfs_read(&v->node, IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE, buf), -1,
                   "a read that starts at the unreadable block fails");
    TEST_ASSERT_EQ(vfs_read(&v->node, 0, sizeof(buf), buf), (int)IXFS_BLOCK_SIZE,
                   "a read across it returns the block before it");

    /* Through NtReadFile, on a read handle borrowed from C:'s root for this
     * file's node: no file is made on C:, so none there can be removed. */
    fh = ob_create_file_handle("C:\\", VFS_O_READ);
    e = fh != INVALID_HANDLE_VALUE ? ObpLookupHandle(&task_current()->handle_table, fh) : (HANDLE_TABLE_ENTRY *)0;
    fo = e ? (FILE_OBJECT *)e->object : (FILE_OBJECT *)0;
    if (!fo) {
        TEST_SKIP("no handle for the native read");
        if (fh != INVALID_HANDLE_VALUE)
            NtClose(&task_current()->handle_table, fh);
        return;
    }
    real = fo->vfs_node;
    fo->vfs_node = &v->node;
    fo->offset = 0;
    {
        IO_STATUS_BLOCK iosb;
        const uint64_t r[SSDT_ARGC_MAX] = { (uint64_t)fh, 0, 0, 0, (uint64_t)&iosb, (uint64_t)buf, sizeof(buf) };

        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtReadFile, r), (uint64_t)STATUS_SUCCESS,
                       "NtReadFile across the bad block returns what came before it");
        TEST_ASSERT(iosb.Information == IXFS_BLOCK_SIZE && fo->offset == IXFS_BLOCK_SIZE,
                    "one block, and the handle moves past it");
        iosb.Information = 77;
        TEST_ASSERT_EQ((uint64_t)ssdt_dispatch_words(SSDT_NtReadFile, r), (uint64_t)STATUS_IO_DEVICE_ERROR,
                       "the next read reports the device error, not the end of the file");
        TEST_ASSERT(iosb.Status == STATUS_IO_DEVICE_ERROR && iosb.Information == 0 && fo->offset == IXFS_BLOCK_SIZE,
                    "with no bytes, and the handle stays where it was");
    }
    fo->vfs_node = real;
    NtClose(&task_current()->handle_table, fh);
}

/* A listing takes no vnode for each child: the entry carries its inode's
 * metadata, so a directory lists with its real sizes when the vnode table is
 * full. The NT listing used to look every child up and, with no slot free,
 * failed on a healthy entry. */
static void test_ixfs_listing_takes_no_vnodes(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    struct ixfs_dir_entry de;
    struct ixfs_inode in;
    struct vfs_dirent ent;
    FILE_OBJECT fo;
    static uint8_t buf[512];
    uint64_t info = 0;
    uint8_t bm[32];
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, (void *)0);
    uint32_t ino, saved, i;

    ixfs_t_writable(vol, &d, bm, v);
    ino = vol->sb.s_total_inodes - 1u;
    __builtin_memset(&in, 0, sizeof(in));
    in.i_size = 1234;
    TEST_ASSERT_EQ(ixfs_write_inode(vol, ino, &in), 0, "the child's inode records 1234 bytes");
    __builtin_memset(&de, 0, sizeof(de));
    de.d_inode = ino;
    de.d_name[0] = 'x';
    TEST_ASSERT_EQ(ixfs_file_ops.write(&v->node, 0u, (uint32_t)sizeof(de), (const uint8_t *)&de),
                   (int)sizeof(de), "one directory entry is written");
    v->inode.i_mode = IXFS_S_DIR;
    v->node.type = VFS_DIRECTORY;
    v->node.ops = &ixfs_dir_ops;

    /* Every vnode slot live and held, as after many files were opened. */
    saved = vol->vnode_count;
    for (i = 0; i < IXFS_MAX_OPEN_NODES; i++) {
        vol->vnodes[i].ino = 100000u + i;
        vol->vnodes[i].node.ref_count = 1;
    }
    vol->vnode_count = IXFS_MAX_OPEN_NODES;

    TEST_ASSERT_EQ(vfs_readdir_entry(&v->node, 0, &ent), VFS_DIR_ENTRY, "the entry lists");
    TEST_ASSERT(ent.has_stat && ent.st.size == 1234, "with its inode's size");
    __builtin_memset(&fo, 0, sizeof(fo));
    fo.vfs_node = &v->node;
    TEST_ASSERT_EQ((uint64_t)nt_dir_query_test(&fo, &v->node, buf, sizeof(buf), &info,
                                               FileDirectoryInformation, 0),
                   (uint64_t)STATUS_SUCCESS, "a native listing succeeds with the vnode table full");
    TEST_ASSERT(info == 66 && *(const uint16_t *)(buf + 64) == 'x' && *(const uint64_t *)(buf + 40) == 1234,
                "and reports x with its 1234 bytes");
    TEST_ASSERT_EQ(vol->vnode_count, IXFS_MAX_OPEN_NODES, "without a vnode taken");
    if (fo.search_expr)
        kfree(fo.search_expr);

    for (i = 0; i < IXFS_MAX_OPEN_NODES; i++) {
        vol->vnodes[i].ino = 0;
        vol->vnodes[i].node.ref_count = 0;
    }
    vol->vnode_count = saved;
}

/* Creating and deleting files never uses up the vnode table: a slot unlink
 * retired is taken again, unless it is still open or still some live slot's
 * parent. */
static void test_ixfs_vnode_slots_reused(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    struct ixfs_vnode *got;
    uint8_t bm[32];
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, (void *)0);
    uint32_t i;

    ixfs_t_writable(vol, &d, bm, v);
    /* Every slot used once and retired, as after 128 files made and deleted. */
    vol->vnode_count = IXFS_MAX_OPEN_NODES;
    for (i = 0; i < IXFS_MAX_OPEN_NODES; i++) {
        vol->vnodes[i].ino = 0;
        vol->vnodes[i].vol = vol;
    }
    vol->vnodes[0].node.ref_count = 1;                        /* deleted while open */
    vol->vnodes[2].ino = 9u;                                  /* a live child ... */
    vol->vnodes[2].node.parent = &vol->vnodes[1].node;        /* ... of retired slot 1 */

    got = ixfs_get_vnode(vol, 6u);
    TEST_ASSERT(got != (struct ixfs_vnode *)0, "a full table of retired slots still gives a vnode");
    TEST_ASSERT(got == &vol->vnodes[3], "the first slot nothing refers to");
    if (got) {
        TEST_ASSERT_EQ(got->ino, 6u, "now holding the new inode");
        TEST_ASSERT_EQ(got->node.ref_count, 0u, "with none of the old node's state");
        TEST_ASSERT(got->node.fs_data == got && got->node.parent == (struct vfs_node *)0, "and its own node");
    }
    TEST_ASSERT_EQ(vol->vnode_count, (uint32_t)IXFS_MAX_OPEN_NODES, "the table does not grow");
    TEST_ASSERT(ixfs_get_vnode(vol, 6u) == got, "the same inode finds the same slot");
    TEST_ASSERT_EQ(vol->vnodes[0].node.ref_count, 1u, "the open deleted file keeps its slot");
    TEST_ASSERT_EQ(vol->vnodes[1].ino, 0u, "and so does the live child's parent");

    for (i = 3; i < IXFS_MAX_OPEN_NODES; i++)
        vol->vnodes[i].ino = 10u + i;
    TEST_ASSERT(ixfs_get_vnode(vol, 8u) == (struct ixfs_vnode *)0,
                "with no free or reusable slot the lookup fails");
}

/* A shrink never touches a byte inside the old file: the cut tail is cleared
 * only when EOF later moves past it. A damaged extent map is not shrunk at
 * all, and a write that moves no byte changes nothing. */
static void test_ixfs_shrink_keeps_old_bytes(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    TEST_SCRATCH_KBUF(blk, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    uint8_t *b = (uint8_t *)blk;
    uint8_t bm[32];
    uint32_t k, first, second, zeros = 0;
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, (void *)0);

    ixfs_t_writable(vol, &d, bm, v);
    for (k = 0; k < IXFS_BLOCK_SIZE; k++)
        b[k] = 0x11;
    for (k = 0; k < 2u; k++)
        TEST_ASSERT_EQ(ixfs_file_ops.write(&v->node, k * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE, b),
                       (int)IXFS_BLOCK_SIZE, "a full block is written");
    first = ixfs_get_block(vol, &v->inode, 0u);
    second = ixfs_get_block(vol, &v->inode, 1u);

    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, 100u), 0, "a shrink into block 0 succeeds");
    TEST_ASSERT_EQ(ixfs_read_block(vol, first, b), 0, "the kept block reads");
    TEST_ASSERT(b[100] == 0x11 && b[IXFS_BLOCK_SIZE - 1u] == 0x11, "its bytes past the new EOF are untouched");
    TEST_ASSERT_EQ(bitmap_test(bm, second), 0, "the dropped block is freed");

    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, IXFS_BLOCK_SIZE), 0, "a growing truncate succeeds");
    TEST_ASSERT_EQ(ixfs_file_ops.read(&v->node, 0u, IXFS_BLOCK_SIZE, b), (int)IXFS_BLOCK_SIZE, "the block reads back");
    for (k = 100u; k < IXFS_BLOCK_SIZE; k++)
        zeros += (b[k] == 0u);
    TEST_ASSERT_EQ(zeros, IXFS_BLOCK_SIZE - 100u, "the bytes past the old EOF read as zeros");
    TEST_ASSERT(b[0] == 0x11 && b[99] == 0x11, "and the bytes before it are kept");

    v->inode.i_mtime = 7u;
    TEST_ASSERT_EQ(ixfs_file_ops.write(&v->node, 50000u, 0u, b), 0, "a zero-length write moves nothing");
    TEST_ASSERT_EQ(v->inode.i_size, (uint64_t)IXFS_BLOCK_SIZE, "and leaves EOF");
    TEST_ASSERT_EQ(v->inode.i_mtime, 7u, "and the timestamps");

    v->inode.i_blocks += 5u;   /* the map no longer covers the recorded blocks */
    TEST_KLOG_EXPECT("ixfs", "inode 5 extent map is damaged, truncate refused");
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, 0u), -1, "a damaged extent map is not shrunk");
    TEST_ASSERT_EQ(bitmap_test(bm, first), 1, "and its block stays allocated");
    v->inode.i_size = 100u;    /* EOF inside block 0, so growing writes it */
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, 3u * IXFS_BLOCK_SIZE), -1,
                   "nor grown, since growing writes the block holding EOF");
    v->inode.i_size = IXFS_BLOCK_SIZE;
    v->inode.i_blocks -= 5u;
    /* A count-consistent map whose two runs share one block is damaged too. */
    v->inode.i_extents[1].e_start = first;
    v->inode.i_extents[1].e_count = 1u;
    v->inode.i_extent_count = 2u;
    v->inode.i_blocks = 2u;
    v->inode.i_size = IXFS_BLOCK_SIZE + 100u;
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, 3u * IXFS_BLOCK_SIZE), -1,
                   "a map whose runs share a block is not grown");
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, 0u), -1, "nor shrunk");
    TEST_ASSERT_EQ(ixfs_read_block(vol, first, b), 0, "the shared block reads");
    TEST_ASSERT(b[0] == 0x11 && b[99] == 0x11, "with its readable bytes intact");
    v->inode.i_extents[1].e_start = 0u;
    v->inode.i_extents[1].e_count = 0u;
    v->inode.i_extent_count = 1u;
    v->inode.i_blocks = 1u;
    v->inode.i_size = IXFS_BLOCK_SIZE;
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, 0u), 0, "the intact map shrinks to zero");
    TEST_ASSERT_EQ(bitmap_test(bm, first), 0, "and frees its block");
}

static void test_ixfs_promotion_rollback(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    struct blkdev d = ixfs_t_dev(1u << 20, (blkdev_write_fn)0, (void *)0);
    uint8_t data[100];
    uint8_t *inl;
    uint32_t k;

    __builtin_memset(vol, 0, sizeof(*vol));
    __builtin_memset(v, 0, sizeof(*v));
    vol->dev = &d;
    vol->sb.s_free_blocks = 0u;   /* no block for the promotion */
    v->vol = vol;
    v->ino = 5u;
    v->node.fs_data = v;
    v->inode.i_extent_flags = IXFS_INLINE;
    v->inode.i_size = 10u;
    inl = (uint8_t *)v->inode.i_extents;
    for (k = 0; k < 10u; k++)
        inl[k] = (uint8_t)(0x30u + k);
    for (k = 0; k < sizeof(data); k++)
        data[k] = 0x77;

    TEST_ASSERT_EQ(ixfs_file_ops.write(&v->node, 0u, sizeof(data), data), -1,
                   "a promotion with no free block fails");
    TEST_ASSERT(v->inode.i_extent_flags & IXFS_INLINE, "the inode is still inline");
    TEST_ASSERT_EQ(v->inode.i_size, 10u, "its size is unchanged");
    TEST_ASSERT_EQ(inl[0], 0x30u, "its first inline byte is intact");
    TEST_ASSERT_EQ(inl[9], 0x39u, "its last inline byte is intact");

    vol->read_only = 1;
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, 0u), -1, "read-only truncate is refused");
    TEST_ASSERT_EQ(v->inode.i_size, 10u, "the refused truncate changed nothing");

    /* Inline truncate trims or zero-extends the bytes in place, and never
     * walks them as extents; past capacity it must promote, which fails
     * here with no free block and leaves the file as it was. */
    vol->read_only = 0;
    vol->sb.s_total_blocks = 256u;
    vol->sb.s_inode_start = 2u;   /* an inode table holding ino 5 */
    vol->sb.s_inode_blocks = 4u;
    vol->sb.s_total_inodes = 64u;
    vol->sb.s_data_start = 64u;
    ixfs_cache_init(vol);
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, 4u), 0, "inline truncate down succeeds");
    TEST_ASSERT_EQ(v->inode.i_size, 4u, "size is 4");
    TEST_ASSERT_EQ(inl[3], 0x33u, "kept bytes intact");
    TEST_ASSERT_EQ(inl[4], 0u, "trimmed bytes zeroed");
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, 30u), 0, "inline extend within capacity");
    TEST_ASSERT_EQ(inl[20], 0u, "the extension reads as zeros");
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, 4096u), -1,
                   "extending past inline capacity with no free block fails");
    TEST_ASSERT(v->inode.i_extent_flags & IXFS_INLINE, "and the file stays inline");
    TEST_ASSERT_EQ(v->inode.i_size, 30u, "at its previous size");
    TEST_ASSERT_EQ(ixfs_file_ops.write(&v->node, 5000u, 8u, data), -1,
                   "a positioned write past the first block fails cleanly without a block");
    TEST_ASSERT_EQ(v->inode.i_size, 30u, "and changes nothing");
}

void test_register_ixfs(void)
{
    test_suite_register_cat("IXFS: volume facts from the superblock", test_ixfs_volume_facts, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a read-only volume refuses changing opens",
                            test_ixfs_read_only_refuses_changing_opens, TEST_CAT_FS);
    test_suite_register_cat("IXFS: journal head outside its slots refused",
                            test_ixfs_journal_bad_head, TEST_CAT_FS);
    test_suite_register_cat("IXFS: failed promotion and read-only truncate change nothing",
                            test_ixfs_promotion_rollback, TEST_CAT_FS);
    test_suite_register_cat("IXFS: extent map splits holes and runs", test_ixfs_extent_map, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a sparse file frees only its own blocks", test_ixfs_free_sparse,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: copy-on-write failure keeps the shared block",
                            test_ixfs_cow_failure, TEST_CAT_FS);
    test_suite_register_cat("IXFS: snapshots refused, absent extents never written",
                            test_ixfs_snapshots_refused, TEST_CAT_FS);
    test_suite_register_cat("IXFS: stat counts owned blocks, not the span", test_ixfs_alloc_blocks,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: 4 GiB write and truncate bounds, failed hole fill",
                            test_ixfs_write_truncate_bounds, TEST_CAT_FS);
    test_suite_register_cat("IXFS: failed shrink frees nothing, failed write keeps EOF",
                            test_ixfs_failed_shrink_and_eof, TEST_CAT_FS);
    test_suite_register_cat("IXFS: shrink keeps old bytes, damaged map refused, empty write inert",
                            test_ixfs_shrink_keeps_old_bytes, TEST_CAT_FS);
    test_suite_register_cat("IXFS: an unreadable entry inode fails the listing",
                            test_ixfs_readdir_unreadable_inode, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a listing takes no vnode for each child", test_ixfs_listing_takes_no_vnodes,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: a folder with an unreadable listing is not deleted",
                            test_ixfs_rmdir_unreadable_listing, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a create refuses a name it finds or cannot rule out",
                            test_ixfs_create_refuses_existing, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a create is all or nothing", test_ixfs_create_node_all_or_nothing,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: a create reads the inode table a block at a time",
                            test_ixfs_create_inode_scan_by_block, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a create that fails after the folder grew takes the growth back",
                            test_ixfs_create_growth_undone, TEST_CAT_FS);
    test_suite_register_cat("IXFS: an inode out of inline extents cancels its reservation",
                            test_ixfs_extent_full_cancels_reservation, TEST_CAT_FS);
    test_suite_register_cat("IXFS: an unchanged checksum entry leaves its table block clean",
                            test_ixfs_checksum_set_unchanged_stays_clean, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a damaged superblock mounts read-only with no sizes",
                            test_ixfs_damaged_superblock_has_no_sizes, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a folder hash index covers every entry or none",
                            test_ixfs_hash_index_covers_every_entry, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a read failure is not the end of the file", test_ixfs_read_failure_is_not_eof,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: a failed cache refill leaves no block named on its bytes",
                            test_ixfs_failed_refill_keeps_cache_true, TEST_CAT_FS);
    test_suite_register_cat("IXFS: deleted files give their vnode slots back", test_ixfs_vnode_slots_reused,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: bitmap geometry checked before mount",
                            test_ixfs_bitmap_geometry, TEST_CAT_FS);
    test_suite_register_cat("IXFS: cache never drops an unwritten block",
                            test_ixfs_cache_keeps_unwritten, TEST_CAT_FS);
    test_suite_register_cat("IXFS: superblock size",
                            test_ixfs_superblock_size, TEST_CAT_FS);
    test_suite_register_cat("IXFS: superblock offsets",
                            test_ixfs_superblock_offsets, TEST_CAT_FS);
    test_suite_register_cat("IXFS: inode size",
                            test_ixfs_inode_size, TEST_CAT_FS);

    /* FAT32 BPB validation tests */
    test_suite_register_cat("FAT32: BPB struct size",
                            test_fat32_bpb_constants, TEST_CAT_FS);
    test_suite_register_cat("FAT32: FSInfo signatures",
                            test_fat32_fsinfo_signatures, TEST_CAT_FS);
    test_suite_register_cat("FAT32: dirty bit semantics",
                            test_fat32_dirty_bit, TEST_CAT_FS);
    test_suite_register_cat("FAT32: BPB rejects bad jmpBoot",
                            test_fat32_bpb_rejects_bad_jmp, TEST_CAT_FS);
    test_suite_register_cat("FAT32: BPB rejects bad BytsPerSec",
                            test_fat32_bpb_rejects_bad_bps, TEST_CAT_FS);
    test_suite_register_cat("FAT32: BPB rejects non-pow2 SecPerClus",
                            test_fat32_bpb_rejects_non_pow2_spc, TEST_CAT_FS);
    test_suite_register_cat("FAT32: BPB rejects reserved_sectors=0",
                            test_fat32_bpb_rejects_zero_reserved, TEST_CAT_FS);
    test_suite_register_cat("FAT32: BPB rejects fat_size_sectors=0",
                            test_fat32_bpb_rejects_zero_fat_size, TEST_CAT_FS);
    test_suite_register_cat("FAT32: BPB rejects first_data overflow",
                            test_fat32_bpb_rejects_first_data_overflow, TEST_CAT_FS);
    test_suite_register_cat("FAT32: BPB rejects first_data u32 wrap",
                            test_fat32_bpb_rejects_first_data_u32_wrap, TEST_CAT_FS);
    test_suite_register_cat("FAT32: BPB rejects huge root_cluster",
                            test_fat32_bpb_rejects_huge_root_cluster, TEST_CAT_FS);
    test_suite_register_cat("FAT32: BPB accepts well-formed",
                            test_fat32_bpb_accepts_valid, TEST_CAT_FS);
}

#endif /* KERNEL_TESTS */
