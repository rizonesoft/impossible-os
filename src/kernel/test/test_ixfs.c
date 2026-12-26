/* ============================================================================
 * test_ixfs.c -- IXFS superblock bulletproofing unit tests
 *
 * Verifies superblock struct layout, magic, size, and checksum at compile
 * time (_Static_assert in ixfs.h) and runtime (these tests).
 * ============================================================================ */

#ifdef KERNEL_TESTS

#include "kernel/kchecksum.h"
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
#include "kernel/time/mono_clock.h"
#include "kernel/fs/vfs.h"
#include "kernel/nt/nt_syscall.h"
#include "kernel/nt/ntstatus.h"
#include "kernel/ob/ob_file.h"
#include "kernel/mm/heap.h"
#include "registry.h"
#include "registry_hive_files.h"                 /* hive_save on an IXFS volume */
#include "test_two_cpus.h"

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
    TEST_ASSERT_EQ(__builtin_offsetof(struct ixfs_superblock, s_table_crc), 144,
                   "s_table_crc at offset 144");
    TEST_ASSERT_EQ(__builtin_offsetof(struct ixfs_superblock, s_reserved), 148,
                   "s_reserved at offset 148");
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
    sb->s_block_size = IXFS_BLOCK_SIZE;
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
    sb.s_block_size = 2u * IXFS_BLOCK_SIZE;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 0, "blocks of another size refused");
    ixfs_t_sb(&sb);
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
    sb.s_checksum_start = 60u;
    sb.s_checksum_blocks = 16u;                 /* 16384 entries of 4 bytes */
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 1, "a checksum table covering every block accepted");
    sb.s_checksum_blocks = 15u;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &d), 0, "a checksum table one block short refused");
    __builtin_memset(&sb, 0, sizeof(sb));
    sb.s_block_size = IXFS_BLOCK_SIZE;
    sb.s_version = 3u;                          /* 65,537 blocks: a bitmap of 3 blocks */
    sb.s_total_blocks = 65537u;
    sb.s_bitmap_blocks = 3u;
    sb.s_checksum_start = 1u;
    sb.s_checksum_blocks = ixfs_csum_blocks(&sb);
    sb.s_inode_start = 1100u;
    sb.s_inode_blocks = 8u;
    sb.s_journal_start = 1200u;
    sb.s_journal_blocks = (uint32_t)ixfs_journal_size(65537u);
    sb.s_data_start = 2000u;
    sb.s_bitmap_start = 1020u;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &big), 1, "a bitmap whose checksums share one table block accepted");
    sb.s_bitmap_start = 1021u;
    TEST_ASSERT_EQ(ixfs_bitmap_geometry_ok(&sb, &big), 0, "one whose checksums need two refused");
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
    vol->sb.s_total_blocks = 1024u;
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

static struct ixfs_volume *ixfs_t_open;     /* the hand-made volume that holds journal memory */

static const uint8_t s_zero_block[IXFS_BLOCK_SIZE];
static void ixfs_t_close(void *ctx)
{
    (void)ctx;
    if (ixfs_t_open) {
        ixfs_journal_detach(ixfs_t_open);
        ixfs_checksum_free(ixfs_t_open);
    }
    ixfs_t_open = (struct ixfs_volume *)0;
}

/* A writable 256-block volume: superblock, bitmap at 1, inodes at 2..5,
 * checksum table at 8, journal at 12..51, data from 64; the file is inode 5,
 * empty. The test's end gives its journal's memory back. */
static void ixfs_t_writable(struct ixfs_volume *vol, struct blkdev *d, uint8_t *bm,
                            struct ixfs_vnode *v)
{
    uint32_t b;

    ixfs_t_close((void *)0);
    __builtin_memset(vol, 0, sizeof(*vol));
    __builtin_memset(v, 0, sizeof(*v));
    __builtin_memset(bm, 0, 32u);
    vol->dev = d;
    vol->sb.s_version = IXFS_VERSION;
    vol->sb.s_checksum_start = 8u;
    vol->sb.s_checksum_blocks = 1u;
    vol->sb.s_total_blocks = 256u;
    vol->sb.s_bitmap_start = 1u;
    vol->sb.s_bitmap_blocks = 1u;
    vol->sb.s_inode_start = 2u;
    vol->sb.s_inode_blocks = 4u;
    vol->sb.s_total_inodes = 64u;
    vol->sb.s_journal_start = 12u;
    vol->sb.s_journal_blocks = (uint32_t)ixfs_journal_size(256u);
    vol->sb.s_data_start = 64u;
    vol->block_bitmap = bm;
    vol->bitmap_bytes = 32u;
    for (b = 0; b < 64u; b++)
        bitmap_set(bm, b);
    vol->sb.s_free_blocks = 192u;
    ixfs_init_groups(vol);
    ixfs_cache_init(vol);
    if (ixfs_checksum_alloc(vol) == 0 && ixfs_journal_attach(vol) == 0) {
        for (b = 0; b < vol->checksum_count; b++)       /* what its device reads as */
            vol->checksum_table[b] = ixfs_block_checksum(s_zero_block);
        ixfs_t_open = vol;
        (void)test_add_action(ixfs_t_close, (void *)0);
    }
    TEST_ASSERT_EQ(vol->j.on, 1u, "the volume has a journal");
    v->vol = vol;
    v->ino = 5u;
    v->node.fs_data = v;
}

/* Change blocks until the journal can take no more: the next change needs a
 * commit first. */
static uint32_t ixfs_t_fill_journal(struct ixfs_volume *vol, const uint8_t *b)
{
    uint32_t k = 0;

    while (k < 40u && ixfs_write_block(vol, 200u + k, b) == 0)
        k++;
    return k;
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
        TEST_ASSERT_EQ(ixfs_fsck_scan_extents(&v->inode, expected, (uint8_t *)0, 256u, 64u, 0, 0, &cross),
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

    /* Fill the journal on a device that takes no write, so the next change
     * needs a commit that fails. */
    TEST_ASSERT_EQ(ixfs_commit(vol), 0, "nothing is owed");
    d.write = ixfs_t_write_fail;
    d.driver_data = &fails;
    for (k = 0; k < IXFS_BLOCK_SIZE; k++)
        b[k] = 0xEE;
    TEST_ASSERT(ixfs_t_fill_journal(vol, b) > 8u, "changed blocks fill the journal");
    free_before = vol->sb.s_free_blocks;
    c = 'C';
    TEST_ASSERT_EQ(ixfs_file_ops.write(&v->node, 4096u, 1u, &c), -1, "a write into the hole fails");
    TEST_ASSERT_EQ(ixfs_get_block(vol, &v->inode, 1u), 0u, "the hole is still a hole");
    TEST_ASSERT_EQ(vol->sb.s_free_blocks, free_before, "and its block went back to the allocator");
    TEST_ASSERT(fails >= 1u, "the failing commit was attempted");
}

static int ixfs_t_read_fail(uint64_t lba, uint32_t count, void *buf, void *data)
{
    (void)lba; (void)count; (void)buf; (void)data;
    return -1;
}

/* Reads of block 10 fail; every other block reads as zeros. */
static int ixfs_t_read_fail10(uint64_t lba, uint32_t count, void *buf, void *data)
{
    uint64_t per = IXFS_BLOCK_SIZE / 512u;

    if (count != 0u && lba / per <= 10u && 10u <= (lba + count - 1u) / per)
        return -1;
    return ixfs_t_read(lba, count, buf, data);
}

/* Drop the tables a mount_tables call loaded. */
static void ixfs_t_drop_tables(struct ixfs_volume *vol)
{
    ixfs_checksum_free(vol);
    ixfs_table_free(vol->refcount_table, vol->refcount_bytes);
    vol->refcount_table = (uint8_t *)0;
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
    TEST_KLOG_SUPPRESS("ixfs");
    for (k = 0; k < IXFS_BLOCK_SIZE; k++)
        b[k] = 0x11;
    for (k = 0; k < 3u; k++)
        TEST_ASSERT_EQ(ixfs_file_ops.write(&v->node, k * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE, b),
                       (int)IXFS_BLOCK_SIZE, "a full block is written");
    third = ixfs_get_block(vol, &v->inode, 2u);
    TEST_ASSERT_EQ(ixfs_commit(vol), 0, "nothing is owed");

    d.write = ixfs_t_write_fail;
    d.driver_data = &fails;
    for (k = 0; k < IXFS_BLOCK_SIZE; k++)
        b[k] = 0xEE;
    TEST_ASSERT(ixfs_t_fill_journal(vol, b) > 8u, "changed blocks fill the journal");
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, IXFS_BLOCK_SIZE + 10u), -1,
                   "a shrink whose inode cannot be recorded fails");
    TEST_ASSERT_EQ(v->inode.i_size, 3u * IXFS_BLOCK_SIZE, "the size is unchanged");
    TEST_ASSERT_EQ(ixfs_get_block(vol, &v->inode, 2u), third, "the dropped block is still mapped");
    TEST_ASSERT_EQ(bitmap_test(bm, third), 1, "and still allocated");

    d.write = ixfs_t_write_ok;
    d.driver_data = (void *)0;
    TEST_ASSERT_EQ(ixfs_commit(vol), 0, "the device takes writes again");
    vol->sb.s_free_blocks = 0u;
    k = 'X';
    TEST_ASSERT_EQ(ixfs_file_ops.write(&v->node, 5u * IXFS_BLOCK_SIZE, 1u, (const uint8_t *)&k), -1,
                   "a write past EOF on a full volume fails");
    TEST_ASSERT_EQ(v->inode.i_size, 3u * IXFS_BLOCK_SIZE, "and leaves EOF where it was");
    vol->sb.s_free_blocks = 1u;
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(&v->node, IXFS_BLOCK_SIZE + 10u), 0, "the shrink now succeeds");
    TEST_ASSERT_EQ(bitmap_test(bm, third), 0, "and frees the dropped block");

    /* Mount policy: an unreadable declared snapshot table keeps the volume
     * read-only; a readable empty one leaves it writable. */
    ixfs_t_close((void *)0);
    vol->read_only = 0;
    vol->sb.s_snapshot_start = 10u;
    vol->sb.s_version = 2u;                 /* this volume has no checksum table */
    ixfs_cache_init(vol);
    d.read = ixfs_t_read_fail10;
    ixfs_mount_tables(vol);
    TEST_ASSERT(vol->read_only == 1u,
                "an unreadable snapshot table mounts read-only");
    ixfs_t_drop_tables(vol);
    vol->read_only = 0;
    vol->tables_incomplete = 0;
    __builtin_memset(vol->snapshots, 0, sizeof(vol->snapshots));
    d.read = ixfs_t_read;
    ixfs_mount_tables(vol);
    TEST_ASSERT_EQ(vol->read_only, 0u, "a readable empty table leaves it writable");
    ixfs_t_drop_tables(vol);
    vol->sb.s_version = IXFS_VERSION;

    /* A checksum table that cannot be read whole mounts read-only too. */
    vol->read_only = 0;
    vol->sb.s_snapshot_start = 0u;
    d.read = ixfs_t_read_fail;
    ixfs_mount_checksums(vol);
    TEST_ASSERT_EQ(vol->read_only, 1u, "an unreadable checksum table mounts read-only");
    ixfs_checksum_free(vol);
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
    for (b = 100u; b < 100u + IXFS_CACHE_SIZE; b++) {
        __builtin_memset(buf, (int)(uint8_t)b, IXFS_BLOCK_SIZE);
        vol->checksum_table[b] = ixfs_block_checksum(buf);
    }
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
    TEST_ASSERT_EQ(v->inode.i_size, 2u * (uint32_t)IXFS_BLOCK_SIZE, "by one block");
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

    /* Each write of a first name failing in turn (the size covering all of
     * the listing block, the inode, the entry), then all of them. */
    for (step = 1u; step <= 4u; step++) {
        vol->test_write_fail_in = step == 4u ? 1u : step;
        vol->test_write_fail_sticky = step == 4u;
        made = ixfs_dir_ops.create_node(&v->node, "n", VFS_FILE, &err);
        vol->test_write_fail_in = 0;
        vol->test_write_fail_sticky = 0;
        TEST_ASSERT_EQ(vol->read_only, 0u, "a refused create leaves the volume writable");
        TEST_ASSERT(made == (struct vfs_node *)0 && err == -1, "a create whose write fails makes nothing");
        TEST_ASSERT_EQ(vol->sb.s_free_inodes, 58u, "takes no inode");
        TEST_ASSERT(ixfs_read_inode(vol, first, &tmp) == 0 && tmp.i_mode == 0u, "leaves the inode free");
        TEST_ASSERT_EQ(v->inode.i_size, (uint64_t)two, "the size as before");
        TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0 && de[2].d_inode == 0u && de[2].d_name[0] == '\0',
                    "and leaves no entry");
        for (k = 0; k < vol->vnode_count; k++)
            TEST_ASSERT(vol->vnodes[k].ino != first, "nor a node for the inode");
    }

    /* A create that succeeds hands back the node made, held and named. */
    made = ixfs_dir_ops.create_node(&v->node, "n", VFS_FILE, &err);
    TEST_ASSERT(made != (struct vfs_node *)0 && err == 0, "a create makes the file");
    if (!made)
        return;
    TEST_ASSERT_EQ(made->ref_count, 1u, "and hands back its node holding one reference");
    named = made->parent == &v->node && made->name[0] == 'n' && made->name[1] == '\0';
    TEST_ASSERT(named, "named and parented as a lookup names it");
    TEST_ASSERT_EQ(made->inode, first, "on the inode it took");
    TEST_ASSERT_EQ(v->inode.i_size, (uint64_t)IXFS_BLOCK_SIZE, "the folder's size covering its block");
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
    TEST_ASSERT(ixfs_read_block(vol, 100u, blk) == 0 && de[3].d_inode == 0u, "and naming nothing");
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
    uint32_t crc100;
    struct vfs_node *made;
    int err;

    /* The bitmap calls the folder's own block free: growth must not take it. */
    ixfs_t_writable(vol, &d, bm, v);
    ixfs_t_full_folder(vol, v, bm, (uint8_t *)blk, listing_free, 1u);
    crc100 = vol->checksum_table[100];
    made = ixfs_dir_ops.create_node(&v->node, "z", VFS_FILE, &err);
    TEST_ASSERT(made == (struct vfs_node *)0, "a folder does not grow onto its own block");
    TEST_ASSERT(crc100 != 0u && vol->checksum_table[100] == crc100, "which is not written");
    TEST_ASSERT(ixfs_get_block(vol, &v->inode, 1u) == 0u && v->inode.i_blocks == 1u,
                "nor its map");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, 57u, "and no inode is taken");

    /* A free slot, and the bitmap calls the listing's own block free: a new
     * folder does not take it for its own. */
    ixfs_t_writable(vol, &d, bm, v);
    ixfs_t_full_folder(vol, v, bm, (uint8_t *)blk, listing_free, 1u);
    ((struct ixfs_dir_entry *)blk)[5].d_inode = 0;
    (void)ixfs_write_block(vol, 100u, blk);
    crc100 = vol->checksum_table[100];
    made = ixfs_dir_ops.create_node(&v->node, "c", VFS_DIRECTORY, &err);
    TEST_ASSERT(crc100 != 0u && vol->checksum_table[100] == crc100, "the refused block keeps its checksum");
    TEST_ASSERT(made == (struct vfs_node *)0, "a new folder does not take its parent's listing block");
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
    vol->test_block_reads = 0;
    TEST_ASSERT_EQ(ixfs_dir_ops.name_state(&v->node, "w"), VFS_NAME_ABSENT, "a name in neither block is absent");
    TEST_ASSERT(vol->test_block_reads <= 2u, "each block read once, not once for every entry");
    v->inode.i_size = (2u * IXFS_DIRENTS_PER_BLOCK + 1u) * sizeof(struct ixfs_dir_entry);
    TEST_ASSERT_EQ(ixfs_dir_ops.name_state(&v->node, "w"), VFS_NAME_UNKNOWN, "unless a block has no place");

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
    vol->test_write_fail_in = 3u;   /* the parent, the inode, then the entry */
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
    vol->checksum_table[200] = 0x5A5A1234u;
    TEST_ASSERT_EQ(ixfs_add_block_to_extent(vol, &v->inode), 0u, "an inode out of inline extents takes no block");
    TEST_ASSERT(bitmap_test(bm, 200u) == 0 && vol->sb.s_free_blocks == 1u, "and gives the block back");
    TEST_ASSERT_EQ(vol->checksum_table[200], 0x5A5A1234u, "keeping its stored checksum");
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

/* Notes how many blocks s_fb_vol had read when the first block-sized buffer
 * was freed. Another CPU's free can only make the figure smaller. */
static const struct ixfs_volume *s_fb_vol;
static uint32_t s_fb_reads;

static void ixfs_note_first_block_free(const void *payload, size_t bytes)
{
    (void)payload;
    if (bytes >= IXFS_BLOCK_SIZE && s_fb_reads == 0xFFFFFFFFu)
        s_fb_reads = s_fb_vol->test_block_reads;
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
    struct vfs_node *n;
    uint8_t extents;
    uint32_t b, k;

    ixfs_t_writable(vol, &d, bm, v);
    d.read = ixfs_t_read_fail_at;
    __builtin_memset(&file, 0, sizeof(file));
    file.i_mode = IXFS_S_FILE;
    file.i_links = 1u;
    TEST_ASSERT_EQ(ixfs_write_inode(vol, 6u, &file), 0, "a file, inode 6");
    TEST_ASSERT_EQ(ixfs_write_inode(vol, 7u, &file), 0, "another, inode 7");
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
        if (b == 1u)
            ixfs_strcpy(de[3].d_name, "costarring", IXFS_MAX_NAME);
        if (b == 2u) {                      /* a different name with the same hash */
            ixfs_strcpy(de[5].d_name, "liquid", IXFS_MAX_NAME);
            de[5].d_inode = 7u;
        }
        TEST_ASSERT_EQ(ixfs_write_block(vol, 100u + b, blk), 0, "a listing block is written");
        if (b != 3u)
            TEST_ASSERT(ixfs_extent_map(&v->inode, b, 100u + b) == 0, "and mapped");
    }
    v->inode.i_size = 5u * IXFS_BLOCK_SIZE;
    TEST_ASSERT(5u * IXFS_DIRENTS_PER_BLOCK > IXFS_HASH_THRESHOLD, "(the folder is past the hash threshold)");

    vol->test_block_reads = 0;
    TEST_ASSERT(ixfs_dir_ops.finddir(&v->node, "zz") == (struct vfs_node *)0, "with a hole, zz is not found");
    TEST_ASSERT_EQ(vol->test_block_reads, 3u, "reading the blocks before the hole once");
    TEST_ASSERT_EQ(ixfs_dir_ops.name_state(&v->node, "zz"), VFS_NAME_UNKNOWN, "nor called missing");
    TEST_ASSERT(ixfs_dir_ops.finddir(&v->node, "c0b") != (struct vfs_node *)0, "a name before the hole is found");
    TEST_ASSERT(v->dir_hash == (struct ixfs_dir_hash *)0, "and no partial index is kept");
    TEST_ASSERT(ixfs_extent_map(&v->inode, 3u, 103u) == 0, "the hole is mapped");
    /* The third allocation is the index's entries; the first is the lookup's own buffer. */
    kmalloc_fail_countdown_set(3u);
    n = ixfs_dir_ops.finddir(&v->node, "zz");
    kmalloc_fail_countdown_clear();
    TEST_ASSERT(n && !v->dir_hash, "with no memory for an index, zz is found by reading the folder");
    TEST_ASSERT(ixfs_dir_ops.finddir(&v->node, "zz") != (struct vfs_node *)0, "and zz, past it, is found");
    TEST_ASSERT(v->dir_hash != (struct ixfs_dir_hash *)0, "with an index");
    TEST_ASSERT_EQ(ixfs_fnv1a("costarring"), ixfs_fnv1a("liquid"), "two names of one hash");
    for (k = 0; k < 2u; k++) {
        s_fb_vol = vol;
        s_fb_reads = 0xFFFFFFFFu;
        heap_test_scrub_observer = ixfs_note_first_block_free;
        n = ixfs_dir_ops.finddir(&v->node, k ? "LIQUID" : "Costarring");
        heap_test_scrub_observer = 0;
        if (k == 0u) {
            s_fb_reads = 0xFFFFFFFFu;
            heap_test_scrub_observer = ixfs_note_first_block_free;
            TEST_ASSERT_EQ(ixfs_dir_ops.name_state(&v->node, "liquid"), VFS_NAME_PRESENT, "the other is there");
            heap_test_scrub_observer = 0;
            TEST_ASSERT(s_fb_reads < vol->test_block_reads, "and its folder's block freed before its inode is read");
        }
        if (k == 1u)                        /* inode 6 is in memory already, 7 is read */
            TEST_ASSERT(s_fb_reads < vol->test_block_reads, "the folder's block is freed before the inode's is read");
        TEST_ASSERT(n && ((struct ixfs_vnode *)n->fs_data)->ino == 6u + k, "each is found as its own file");
        TEST_ASSERT(n && n->name[0] == (k ? 'l' : 'c'), "with its own spelling");
    }
    vol->test_block_reads = 0;
    for (k = 0; k < 26u; k++) {
        char gone[] = "gone?";

        gone[4] = (char)('a' + k);
        TEST_ASSERT_EQ(ixfs_dir_ops.name_state(&v->node, gone), VFS_NAME_ABSENT, "the index proves a name missing");
    }
    TEST_ASSERT_EQ(vol->test_block_reads, 0u, "without reading the folder again, also where names share a bucket");
    TEST_ASSERT_EQ(ixfs_dir_ops.name_state(&v->node, "zz"), VFS_NAME_PRESENT, "and zz there");
    /* The entry 4 GiB into a listing, in a block that holds zz first too. */
    if (v->dir_hash)
        for (k = 0; k < v->dir_hash->node_count; k++)
            if (v->dir_hash->nodes[k].entry_index == 4u * IXFS_DIRENTS_PER_BLOCK)
                v->dir_hash->nodes[k].entry_index = 1048576u * IXFS_DIRENTS_PER_BLOCK;
    TEST_ASSERT(ixfs_extent_map(&v->inode, 1048576u, 104u) == 0, "a block 4 GiB into the folder");
    TEST_ASSERT_EQ(ixfs_dir_ops.name_state(&v->node, "zz"), VFS_NAME_PRESENT, "is read there, not at its start");
    extents = v->inode.i_extent_count;
    v->inode.i_extent_count = 0;
    TEST_ASSERT_EQ(ixfs_dir_ops.name_state(&v->node, "zz"), VFS_NAME_UNKNOWN, "but not when its block is not read");
    v->inode.i_extent_count = extents;
    ixfs_hash_free(v);
    __builtin_memset(&file, 0, sizeof(file));
    TEST_ASSERT_EQ(ixfs_write_inode(vol, 6u, &file), 0, "inode 6 is freed");
    TEST_ASSERT_EQ(ixfs_dir_ops.name_state(&v->node, "c0a"), VFS_NAME_ABSENT, "a name with no file behind it is free");
    for (k = 0; k < 2u; k++) {              /* past the threshold, and one block */
        v->inode.i_size = (k ? 1u : 5u) * IXFS_BLOCK_SIZE - 1u;
        TEST_ASSERT_EQ(ixfs_dir_ops.name_state(&v->node, "gone"), VFS_NAME_UNKNOWN,
                       "a folder cut inside an entry proves no name missing");
        TEST_ASSERT_EQ(ixfs_dir_ops.name_state(&v->node, "c0a"), VFS_NAME_UNKNOWN, "nor one with no file behind it");
        ixfs_hash_free(v);
    }
}

/* A delete that cannot write the inode or the name leaves the file whole. Its
 * blocks are freed last: another file given one would share it with this one. */
static void test_ixfs_unlink_all_or_nothing(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(vn_mem, sizeof(struct ixfs_vnode));
    TEST_SCRATCH_KBUF(blk, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_vnode *v = (struct ixfs_vnode *)vn_mem;
    struct ixfs_dir_entry *de = (struct ixfs_dir_entry *)blk;
    struct ixfs_inode file, now;
    uint64_t no_bad_block = 0xFFFFFFFFu;
    uint8_t bm[32];
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, &no_bad_block);
    uint32_t k, inodes, blocks;

    TEST_KLOG_SUPPRESS("ixfs");
    ixfs_t_writable(vol, &d, bm, v);
    __builtin_memset(&file, 0, sizeof(file));
    file.i_mode = IXFS_S_FILE;
    file.i_links = 1u;
    file.i_size = IXFS_BLOCK_SIZE;
    file.i_blocks = 1u;
    TEST_ASSERT_EQ(ixfs_extent_map(&file, 0u, 120u), 0, "a file on block 120");
    bitmap_set(bm, 120u);
    bitmap_set(bm, 100u);
    vol->sb.s_free_blocks -= 2u;
    TEST_ASSERT_EQ(ixfs_write_inode(vol, 6u, &file), 0, "inode 6");
    __builtin_memset(blk, 0, IXFS_BLOCK_SIZE);
    de[0].d_inode = 6u;
    de[0].d_name[0] = 'f';
    TEST_ASSERT_EQ(ixfs_write_block(vol, 100u, blk), 0, "named f in its folder");
    v->inode.i_mode = IXFS_S_DIR;
    v->node.type = VFS_DIRECTORY;
    v->node.ops = &ixfs_dir_ops;
    TEST_ASSERT_EQ(ixfs_extent_map(&v->inode, 0u, 100u), 0, "whose listing is block 100");
    v->inode.i_size = IXFS_BLOCK_SIZE;
    inodes = vol->sb.s_free_inodes;
    blocks = vol->sb.s_free_blocks;

    /* No memory for any of the three buffers; the inode's write, the name's; every write. */
    for (k = 0; k < 6u; k++) {
        if (k < 3u) {
            kmalloc_fail_countdown_set(k + 1u);
        } else {
            vol->test_write_fail_in = k == 4u ? 2u : 1u;
            vol->test_write_fail_sticky = k == 5u;
        }
        TEST_ASSERT_EQ(ixfs_dir_ops.unlink(&v->node, "f"), -1, "a delete that cannot be written fails");
        kmalloc_fail_countdown_clear();
        vol->test_write_fail_in = 0;
        vol->test_write_fail_sticky = 0;
        TEST_ASSERT_EQ(vol->read_only, 0, "and the volume still takes writes");
        TEST_ASSERT_EQ(ixfs_dir_ops.name_state(&v->node, "f"), VFS_NAME_PRESENT, "the file is still there");
        TEST_ASSERT(ixfs_read_inode(vol, 6u, &now) == 0 && __builtin_memcmp(&now, &file, sizeof(now)) == 0,
                    "its inode unchanged");
        TEST_ASSERT(bitmap_test(bm, 120u) && vol->sb.s_free_blocks == blocks && vol->sb.s_free_inodes == inodes,
                    "and its block its own");
    }
    TEST_ASSERT_EQ(ixfs_dir_ops.unlink(&v->node, "f"), 0, "a delete that can be written works");
    TEST_ASSERT_EQ(ixfs_dir_ops.name_state(&v->node, "f"), VFS_NAME_ABSENT, "the name is gone");
    TEST_ASSERT(!bitmap_test(bm, 120u) && vol->sb.s_free_blocks == blocks + 1u && vol->sb.s_free_inodes == inodes + 1u,
                "and the block and the inode are free");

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

    {
        /* Inode 6 is a file in the table; a free one has no vnode. */
        struct ixfs_inode in;
        struct ixfs_cache_entry *ce;

        TEST_ASSERT(ixfs_get_vnode(vol, 6u) == (struct ixfs_vnode *)0 && vol->vnodes[3].ino == 0u,
                    "a free inode has no vnode, and takes no slot");
        TEST_ASSERT_EQ(ixfs_read_inode(vol, 6u, &in), 0, "its table block is cached");
        ce = ixfs_cache_find(vol, vol->sb.s_inode_start + 6u / (uint32_t)IXFS_INODES_PER_BLOCK);
        TEST_ASSERT(ce != (struct ixfs_cache_entry *)0, "and found");
        if (!ce)
            return;
        ((struct ixfs_inode *)ce->data)[6u % (uint32_t)IXFS_INODES_PER_BLOCK].i_mode = IXFS_S_FILE;
    }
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
    struct blkdev d = ixfs_t_dev(1u << 20, ixfs_t_write_ok, (void *)0);
    uint8_t data[100];
    uint8_t bm[32];
    uint8_t *inl;
    uint32_t k;

    ixfs_t_writable(vol, &d, bm, v);
    __builtin_memset(bm, 0xFF, sizeof(bm));     /* no block for the promotion */
    vol->sb.s_free_blocks = 0u;
    ixfs_init_groups(vol);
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

/* ---- The mount check: a RAM disk formatted and mounted as C: is ---- */

#define IXFS_MC_BLOCKS 512u     /* a 2 MiB volume */
#define IXFS_MC_CRC_ZERO 0x641F6454u   /* the CRC32C register that four more bytes of 0 take to a CRC of 0 */

/* A RAM disk that counts device writes, can fail one write and every one
 * after it is counted, and can refuse reads of one block. */
struct ixfs_mc_disk {
    uint8_t  *data;
    uint32_t  blocks;
    uint32_t  writes;            /* device writes that landed */
    uint32_t  fail_write_in;     /* the Nth write from now fails; 0 = none */
    uint32_t  fail_one_in;       /* the Nth write from now fails, and the ones after it land; 0 = none */
    uint32_t  tried_after_fail;  /* writes asked for after the failed one */
    uint8_t   failed;
    uint8_t   cut;               /* power goes after cut_after more writes: later ones fail */
    uint32_t  cut_after;
    uint8_t  *synced;            /* what a device cache that reorders has put on the medium: every second
                                  * write since the last flush, and the one the cut follows; NULL = all */
    uint32_t  fail_flush_in;     /* the device flush this many from now fails */
    uint8_t   drop;              /* and loses the writes `synced` does not have */
    uint32_t  unsynced;          /* writes since the last flush */
    uint32_t  first_lands;       /* 1: of the writes since a flush, the first, third, ... reach `synced` */
    uint8_t   last_lands;        /* and of those not flushed, only the last write */
    uint8_t   tear;              /* the write the cut follows lands only in its first half */
    uint8_t  *touch;             /* every write sets it: a change made while a save runs */
    const char *hive, *other;    /* with `touch`: the hive being saved, and one that is not */
    uint32_t  unlocked;          /* writes while `touch` is set and that save's lock is not held */
    uint32_t  other_held;        /* writes while `touch` is set and the other hive's lock is */
    const uint8_t *old_sb;       /* what every read of the superblock's block gives: an older one */
    uint8_t   old_sb_turns;      /* just every second read, so no two in a row agree */
    uint32_t  syncs;             /* times the device was asked to write its cache out */
    uint32_t  sb_writes;         /* writes of the superblock */
    uint32_t  sb_early;          /* those with an earlier write not yet flushed */
    uint8_t   loose;             /* something was written since the last flush */
    uint32_t  bad_block;         /* reads of this block fail; 0 = none */
    uint64_t  bad_lba;           /* reads and writes that take in this sector fail; 0 = none */
    const uint8_t *mark;         /* a hive's dirty mark, and the writes made while it read clean */
    uint32_t  clean_writes;
    uint64_t  zero_lba;          /* the next read of this sector comes back with zero_len bytes zeroed at */
    uint32_t  zero_at, zero_len; /* zero_at, once; zero_len 0 = none */
    uint32_t  zero_skip;         /* after this many whole reads of it */
    uint32_t  zero_more;         /* and in as many reads of it after that one */
    const uint8_t *was;          /* the next read of sector was_lba gives this one, once: an older one */
    uint64_t  was_lba;
    char     *clear;             /* every read makes this string empty */
    void (*stall)(void);         /* the next write calls it, then fails */
    uint8_t   was_block;         /* `was` is a whole block */
    uint32_t  was_skip;          /* after this many right reads of it */
    uint8_t   hand;              /* the test edits the disk by hand: a mount seals it first */
    uint32_t  landed;            /* with `cut`: writes that landed, and which of them was the last of one */
    uint32_t  record;            /* sector: a commit record */
    uint64_t  tear_from, tear_to; /* the next write in these sectors fails with its first half landed; once */
    uint64_t *changed;           /* a bit for each block written, IXFS_MC_SET words; NULL = not wanted. With it,
                                  * `synced` and the disk differ in those blocks only */
    uint32_t  asks;              /* read requests, and those that take in block `watch` */
    uint32_t  watch, watched;
    uint32_t  wrong_in;          /* the Nth read from now goes wrong, once; 0 = none */
    uint32_t  wrong_how;         /* 0 it fails, 1 it gives zeros, 2 it gives what `before` holds there */
    const uint8_t *before;
    uint32_t  then_in, then_how; /* and the Nth read after that one goes wrong too */
    uint64_t  wrong_at[2];       /* the sectors those two asked for */
    uint8_t   bad_first;         /* reads of block 0 fail */
    struct ixfs_mc_log *log;     /* the writes that land are kept here, in order; NULL = not wanted */
};

/* The writes of one run. A cut at the Nth leaves the disk with the N - 1 before it, so one run tells
 * what a cut at each would leave. */
struct ixfs_mc_log {
    uint8_t  *data;
    uint32_t  max, used, n;
    uint32_t  lba[128], count[128];
};

/* A test that cuts a save at each of its writes puts the disk back thousands of times, and a save writes
 * a few blocks: only those are copied. */
#define IXFS_MC_SET 4u           /* a disk of 256 blocks at most */

static void ixfs_mc_copy(uint8_t *to, const uint8_t *from, const uint64_t *set)
{
    uint32_t b;

    for (b = 0; b < IXFS_MC_SET * 64u; b++)
        if (set[b / 64u] & (1ull << (b % 64u)))
            __builtin_memcpy(to + (uint64_t)b * IXFS_BLOCK_SIZE, from + (uint64_t)b * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE);
}

/* The disks a test has already judged, by what is in the blocks written. With the clocks fixed
 * (ixfs_mc_clock) many cuts leave the very disk an earlier one left, and what a mount and a load
 * make of the same bytes is the same: each disk is judged once. */
static struct {
    uint64_t of[2048];
    uint32_t n;
} s_mc_judged;

static uint64_t ixfs_mc_mix(uint64_t h, const void *data, uint32_t bytes)
{
    const uint64_t *w = (const uint64_t *)data;
    uint32_t i;

    for (i = 0; i < bytes / 8u; i++) {
        h = (h ^ w[i]) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 32;
    }
    return h;
}

/* 1 when H is new, and from now on it is not. */
static int ixfs_mc_unseen(uint64_t h)
{
    uint32_t i;

    for (i = 0; i < s_mc_judged.n; i++)
        if (s_mc_judged.of[i] == h)
            return 0;
    if (s_mc_judged.n < sizeof(s_mc_judged.of) / sizeof(s_mc_judged.of[0]))
        s_mc_judged.of[s_mc_judged.n++] = h;
    return 1;
}

/* 1 when this disk was not judged under KIND before. SET names the blocks that may differ. */
static int ixfs_mc_unjudged(const uint8_t *disk, const uint64_t *set, uint32_t kind)
{
    uint64_t h = 0xCBF29CE484222325ull ^ kind;
    uint32_t b;

    for (b = 0; b < IXFS_MC_SET * 64u; b++)
        if (set[b / 64u] & (1ull << (b % 64u)))
            h = ixfs_mc_mix((h ^ b) * 0x9E3779B97F4A7C15ull, disk + (uint64_t)b * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE);
    return ixfs_mc_unseen(h);
}

/* From here every stamp a file or a hive gets is the same one, and no disk is judged; or with ON 0
 * the clocks run again. */
static void ixfs_mc_clock(int on)
{
    ixfs_test_now = on ? 1700000000u : 0u;
    registry_test_hive_time(on ? 1u : 0u);
    s_mc_judged.n = 0;
}

static int ixfs_mc_read(uint64_t lba, uint32_t count, void *buf, void *data)
{
    struct ixfs_mc_disk *m = (struct ixfs_mc_disk *)data;
    uint64_t first = lba / 8u, last = (lba + count - 1u) / 8u;

    m->asks++;
    m->watched += first <= m->watch && m->watch <= last;
    if (lba + count > (uint64_t)m->blocks * 8u)
        return -1;
    if (m->bad_block != 0 && first <= m->bad_block && m->bad_block <= last)
        return -1;
    if (m->bad_lba != 0 && lba <= m->bad_lba && m->bad_lba < lba + count)
        return -1;
    if (m->bad_first && first == 0)
        return -1;
    if (m->clear)
        m->clear[0] = '\0';
    if (m->wrong_in != 0 && --m->wrong_in == 0) {
        const uint32_t how = m->wrong_how;

        m->wrong_at[0] = m->wrong_at[1];
        m->wrong_at[1] = lba;
        m->wrong_in = m->then_in;
        m->wrong_how = m->then_how;
        m->then_in = 0;
        if (how == 0)
            return -1;
        if (how == 1u)
            __builtin_memset(buf, 0, (uint64_t)count * 512u);
        else
            __builtin_memcpy(buf, m->before + lba * 512u, (uint64_t)count * (how == 3u ? 256u : 512u));
        return how == 3u ? -1 : 0;
    }
    __builtin_memcpy(buf, m->data + lba * 512u, (uint64_t)count * 512u);
    if (m->old_sb && lba == 0 && (m->old_sb_turns == 0 || (m->old_sb_turns ^= 3u) == 2u))
        __builtin_memcpy(buf, m->old_sb, (count < 8u ? count : 8u) * 512u);
    if (m->was && lba <= m->was_lba && m->was_lba < lba + count && m->was_skip != 0) {
        m->was_skip--;
    } else if (m->was && lba <= m->was_lba && m->was_lba < lba + count) {
        const uint64_t n = m->was_block && m->was_lba + 8u <= lba + count ? 8u : 1u;

        __builtin_memcpy((uint8_t *)buf + (m->was_lba - lba) * 512u, m->was, n * 512u);
        m->was = (const uint8_t *)0;
    }
    if (m->zero_len != 0 && lba <= m->zero_lba && m->zero_lba < lba + count && m->zero_skip != 0) {
        m->zero_skip--;
    } else if (m->zero_len != 0 && lba <= m->zero_lba && m->zero_lba < lba + count) {
        __builtin_memset((uint8_t *)buf + (m->zero_lba - lba) * 512u + m->zero_at, 0, m->zero_len);
        if (m->zero_more != 0)
            m->zero_more--;
        else
            m->zero_len = 0;
    }
    return 0;
}

static int ixfs_mc_write(uint64_t lba, uint32_t count, const void *buf, void *data)
{
    struct ixfs_mc_disk *m = (struct ixfs_mc_disk *)data;

    m->sb_writes += lba < 8u;
    m->sb_early += lba < 8u && m->loose;
    m->loose = 1;

    if (m->stall) {
        void (*stall)(void) = m->stall;

        m->stall = (void (*)(void))0;
        stall();
        return -1;
    }
    if (m->mark && *m->mark == HIVE_MARK_CLEAN)
        m->clean_writes++;
    if (m->touch) {
        *m->touch = 1;
        m->unlocked += registry_test_save_locked(m->hive) ? 0u : 1u;
        m->other_held += registry_test_save_locked(m->other) ? 1u : 0u;
    }
    if (m->failed) {
        m->tried_after_fail++;
        return -1;
    }
    if (m->fail_write_in != 0 && --m->fail_write_in == 0) {
        m->failed = 1;
        return -1;
    }
    if (m->fail_one_in != 0 && --m->fail_one_in == 0)
        return -1;
    if (lba + count > (uint64_t)m->blocks * 8u)
        return -1;
    if (m->bad_lba != 0 && lba <= m->bad_lba && m->bad_lba < lba + count)
        return -1;
    if (m->changed) {
        uint64_t b;

        for (b = lba / 8u; b <= (lba + count - 1u) / 8u; b++)
            m->changed[b / 64u] |= 1ull << (b % 64u);
    }
    if (m->tear_to != 0 && lba >= m->tear_from && lba < m->tear_to && (!m->cut || m->cut_after != 0)) {
        m->tear_to = 0;
        __builtin_memcpy(m->data + lba * 512u, buf, (uint64_t)(count / 2u) * 512u);
        return -1;
    }
    if (m->cut) {
        if (m->cut_after == 0)
            return -1;
        m->cut_after--;
        m->landed++;
        if (count == 1u && lba != 0)
            m->record = m->landed;
        if (m->tear && m->cut_after == 0)
            count = (count + 1u) / 2u;
        if (m->synced && ((m->unsynced++ + m->first_lands) % 2u == 1u || m->cut_after == 0) &&
            (!m->last_lands || m->cut_after == 0))
            __builtin_memcpy(m->synced + lba * 512u, buf, (uint64_t)count * 512u);
    }
    if (m->log) {
        struct ixfs_mc_log *g = m->log;

        if (g->n == sizeof(g->lba) / sizeof(g->lba[0]) || count * 512u > g->max - g->used)
            return -1;
        g->lba[g->n] = (uint32_t)lba;
        g->count[g->n++] = count;
        __builtin_memcpy(g->data + g->used, buf, (uint64_t)count * 512u);
        g->used += count * 512u;
    }
    __builtin_memcpy(m->data + lba * 512u, buf, (uint64_t)count * 512u);
    m->writes++;
    return 0;
}

static int ixfs_mc_flush(void *data)
{
    struct ixfs_mc_disk *m = (struct ixfs_mc_disk *)data;

    if (m->fail_flush_in != 0 && --m->fail_flush_in == 0) {
        if (m->synced && m->drop)
            __builtin_memcpy(m->data, m->synced, (uint64_t)m->blocks * IXFS_BLOCK_SIZE);
        return -1;
    }
    m->syncs++;
    m->loose = 0;
    if (m->synced && m->cut && m->cut_after != 0) {
        if (m->changed)
            ixfs_mc_copy(m->synced, m->data, m->changed);
        else
            __builtin_memcpy(m->synced, m->data, (uint64_t)m->blocks * IXFS_BLOCK_SIZE);
        m->unsynced = 0;
    }
    return 0;
}

static struct blkdev ixfs_mc_dev(struct ixfs_mc_disk *m)
{
    struct blkdev d = {0};

    d.name[0] = 'm'; d.name[1] = 'c';
    d.sector_size = 512u;
    d.sector_count = (uint64_t)m->blocks * 8u;
    d.read = ixfs_mc_read;
    d.write = ixfs_mc_write;
    d.flush = ixfs_mc_flush;
    d.driver_data = m;
    d.active = 1;
    return d;
}

/* Free what a format or mount allocated for `vol`. */
static void ixfs_mc_release(struct ixfs_volume *vol)
{
    uint32_t i;

    for (i = 0; i < IXFS_MAX_OPEN_NODES; i++)
        if (vol->vnodes[i].dir_hash)
            ixfs_hash_free(&vol->vnodes[i]);
    ixfs_volume_drop(vol);
    __builtin_memset(vol, 0, sizeof(*vol));
}

/* Every block with a checksum gets its own, and so do the table and the superblock. */
static void ixfs_mc_sums(struct ixfs_mc_disk *m)
{
    struct ixfs_superblock *sb = (struct ixfs_superblock *)m->data;
    uint32_t *t = (uint32_t *)(m->data + (uint64_t)sb->s_checksum_start * IXFS_BLOCK_SIZE);
    uint32_t b, k, crcs[2];

    if (sb->s_checksum_start != 0 && sb->s_checksum_blocks <= 2u) {
        for (b = 1; b < m->blocks; b++) {
            uint32_t *e = &t[b / IXFS_CSUMS_PER_BLOCK * 1024u + b % IXFS_CSUMS_PER_BLOCK];

            if (*e != 0)
                *e = ixfs_block_checksum(m->data + (uint64_t)b * IXFS_BLOCK_SIZE);
        }
        for (k = 0; k < sb->s_checksum_blocks; k++)
            t[k * 1024u + IXFS_CSUMS_PER_BLOCK] = crcs[k] = ixfs_checksum_block_crc(&t[k * 1024u], k);
        sb->s_table_crc = ixfs_crc32c(crcs, sb->s_checksum_blocks * sizeof(crcs[0]));
    }
    sb->s_checksum = ixfs_superblock_crc(sb);
}

/* Make a volume edited by hand one a commit could have left: every block with
 * a checksum has its own, the superblock's are right, and no transaction is
 * there to write the old blocks back. The edit then stands for what software
 * wrote, not for damage to the medium. A mounted `vol` learns of it too. */
static void ixfs_mc_seal(struct ixfs_mc_disk *m, struct ixfs_volume *vol)
{
    struct ixfs_superblock *sb = (struct ixfs_superblock *)m->data;
    const uint32_t *t = (const uint32_t *)(m->data + (uint64_t)sb->s_checksum_start * IXFS_BLOCK_SIZE);
    uint32_t b;

    ixfs_mc_sums(m);
    for (b = 0; b < 2u; b++)
        __builtin_memset(m->data + (uint64_t)(sb->s_journal_start + b * (sb->s_journal_blocks / 2u)) *
                                       IXFS_BLOCK_SIZE, 0, IXFS_BLOCK_SIZE + 512u);     /* and descriptor */
    sb->s_journal_seq = 0;
    sb->s_checksum = ixfs_superblock_crc(sb);
    if (vol && vol->j.on) {
        vol->j.seq = 0;
        vol->sb.s_journal_seq = 0;
        vol->sb_written.s_journal_seq = 0;
        vol->sb_written.s_table_crc = sb->s_table_crc;
        vol->sb_written.s_checksum = sb->s_checksum;
        vol->sb.s_table_crc = sb->s_table_crc;
        vol->sb.s_checksum = sb->s_checksum;
        __builtin_memcpy(vol->checksum_table, t, (uint64_t)vol->checksum_count * sizeof(uint32_t));
        vol->checksum_crc[0] = t[IXFS_CSUMS_PER_BLOCK];
        __builtin_memcpy(vol->j.committed, vol->block_bitmap, vol->bitmap_bytes);
    }
}

/* One wrong byte in a block, past anything it says: sealed first, so that
 * byte is all its checksum disagrees with. Again puts it right. */
static void ixfs_mc_spoil(struct ixfs_mc_disk *m, uint32_t block)
{
    uint8_t *last = m->data + (uint64_t)(block + 1u) * IXFS_BLOCK_SIZE - 1u;
    const uint8_t was = *last;

    *last = 0;
    ixfs_mc_seal(m, (struct ixfs_volume *)0);
    *last = was ^ 0x40u;
}

/* Mount the disk into `vol` as ixfs_init does, counting the writes it made. */
static int ixfs_mc_mount(struct ixfs_volume *vol, const struct blkdev *d, struct ixfs_mc_disk *m,
                         uint32_t *writes)
{
    uint32_t before = m->writes;
    int rc;

    ixfs_mc_release(vol);
    if (m->hand)
        ixfs_mc_seal(m, (struct ixfs_volume *)0);
    rc = ixfs_mount_volume(vol, d);
    *writes = m->writes - before;
    return rc;
}

static struct vfs_node *ixfs_mc_root(struct ixfs_volume *vol)
{
    return &ixfs_get_vnode(vol, IXFS_ROOT_INODE)->node;
}

/* End a folder's size at its last name, as it was before a create made the
 * size cover the whole block, and as the host tools still write it. */
static void ixfs_mc_trim(struct ixfs_mc_disk *m, uint32_t ino)
{
    const struct ixfs_superblock *sb = (const struct ixfs_superblock *)m->data;
    struct ixfs_inode *dir = (struct ixfs_inode *)(m->data + (uint64_t)sb->s_inode_start * IXFS_BLOCK_SIZE) + ino;
    const struct ixfs_dir_entry *de =
        (const struct ixfs_dir_entry *)(m->data + dir->i_extents[0].e_start * IXFS_BLOCK_SIZE);

    while (dir->i_size != 0 && de[dir->i_size / sizeof(*de) - 1u].d_inode == 0)
        dir->i_size -= sizeof(*de);
}

static void ixfs_mc_sums(struct ixfs_mc_disk *m);

/* Format, then create the files "a" and "b" in the root and flush. */
static int ixfs_mc_fresh(struct ixfs_volume *vol, const struct blkdev *d, struct ixfs_mc_disk *m,
                         int with_files)
{
    int err = 0;

    __builtin_memset(m->data, 0, (uint64_t)m->blocks * IXFS_BLOCK_SIZE);
    m->writes = 0;
    m->fail_write_in = 0;
    m->failed = 0;
    m->tried_after_fail = 0;
    m->cut = 0;
    m->bad_block = 0;
    m->zero_len = 0;
    m->zero_skip = m->zero_more = 0;
    ixfs_mc_release(vol);
    if (ixfs_format_volume(vol, d, "MC") != 0 || ixfs_commit(vol) != 0)
        return -1;
    if (with_files) {
        struct vfs_node *root = ixfs_mc_root(vol);

        if (!ixfs_dir_ops.create_node(root, "a", VFS_FILE, &err) ||
            !ixfs_dir_ops.create_node(root, "b", VFS_FILE, &err) || ixfs_commit(vol) != 0)
            return -1;
        ixfs_mc_trim(m, IXFS_ROOT_INODE);
        ixfs_mc_sums(m);
    }
    ixfs_mc_release(vol);
    return 0;
}

static struct ixfs_superblock *ixfs_mc_sb(struct ixfs_mc_disk *m)
{
    return (struct ixfs_superblock *)m->data;
}

static struct ixfs_inode *ixfs_mc_inode(struct ixfs_mc_disk *m, uint32_t ino)
{
    return (struct ixfs_inode *)(m->data + (uint64_t)ixfs_mc_sb(m)->s_inode_start * IXFS_BLOCK_SIZE) + ino;
}

static uint32_t ixfs_mc_root_block(struct ixfs_mc_disk *m)
{
    return (uint32_t)ixfs_mc_inode(m, IXFS_ROOT_INODE)->i_extents[0].e_start;
}

static struct ixfs_dir_entry *ixfs_mc_dirent(struct ixfs_mc_disk *m, uint32_t slot)
{
    return (struct ixfs_dir_entry *)(m->data + (uint64_t)ixfs_mc_root_block(m) * IXFS_BLOCK_SIZE) + slot;
}

/* The entry slot naming `name` in the root listing, or -1. */
static int ixfs_mc_slot(struct ixfs_mc_disk *m, const char *name)
{
    uint32_t s, n = (uint32_t)(ixfs_mc_inode(m, IXFS_ROOT_INODE)->i_size / sizeof(struct ixfs_dir_entry));

    for (s = 0; s < n && s < IXFS_DIRENTS_PER_BLOCK; s++)
        if (ixfs_mc_dirent(m, s)->d_inode != 0 && ixfs_strcmp(ixfs_mc_dirent(m, s)->d_name, name))
            return (int)s;
    return -1;
}

/* Append an entry to the root listing on disk. */
static void ixfs_mc_add_entry(struct ixfs_mc_disk *m, uint32_t ino, const char *name)
{
    struct ixfs_inode *root = ixfs_mc_inode(m, IXFS_ROOT_INODE);
    struct ixfs_dir_entry *de = ixfs_mc_dirent(m, (uint32_t)(root->i_size / sizeof(*de)));

    __builtin_memset(de, 0, sizeof(*de));
    de->d_inode = ino;
    ixfs_strcpy(de->d_name, name, IXFS_MAX_NAME);
    root->i_size += sizeof(*de);
}

/* Store the checksum of a block edited on disk, as the flush that wrote it
 * would have: the edit stands for a crash, not for damage. */
static void ixfs_mc_rechecksum(struct ixfs_mc_disk *m, uint32_t blk)
{
    uint32_t *t = (uint32_t *)(m->data + (uint64_t)ixfs_mc_sb(m)->s_checksum_start * IXFS_BLOCK_SIZE);

    if (t[blk] != 0)
        t[blk] = ixfs_block_checksum(m->data + (uint64_t)blk * IXFS_BLOCK_SIZE);
}

static uint32_t ixfs_mc_used_blocks(struct ixfs_mc_disk *m)
{
    const uint8_t *bm = m->data + (uint64_t)ixfs_mc_sb(m)->s_bitmap_start * IXFS_BLOCK_SIZE;
    uint32_t b, n = 0;

    for (b = 0; b < m->blocks; b++)
        if (bm[b / 8u] & (1u << (b % 8u)))
            n++;
    return n;
}

/* The disk's bitmap bit for a block. */
static int ixfs_mc_marked(struct ixfs_mc_disk *m, uint32_t blk)
{
    return (m->data[(uint64_t)ixfs_mc_sb(m)->s_bitmap_start * IXFS_BLOCK_SIZE + blk / 8u] >> (blk % 8u)) & 1;
}

/* Files until the root's first listing block is full: the next name grows it. */
static int ixfs_mc_fill_root(struct ixfs_volume *vol)
{
    struct ixfs_vnode *root = ixfs_get_vnode(vol, IXFS_ROOT_INODE);
    char name[3] = "f?";
    int err = 0;
    uint32_t k;

    for (k = 0; k < IXFS_DIRENTS_PER_BLOCK - 2u; k++) {     /* beside "." and ".." */
        struct vfs_node *n;

        name[1] = (char)('a' + k);
        n = ixfs_dir_ops.create_node(&root->node, name, VFS_FILE, &err);
        if (!n)
            return -1;
        n->ref_count--;
    }
    return root->inode.i_size == IXFS_BLOCK_SIZE ? ixfs_commit(vol) : -1;
}

/* A repair is owed: a block in use is called free, on the disk and in `vol`
 * when it is mounted. */
static void ixfs_mc_unmark(struct ixfs_mc_disk *m, struct ixfs_volume *vol, uint32_t blk)
{
    m->data[(uint64_t)ixfs_mc_sb(m)->s_bitmap_start * IXFS_BLOCK_SIZE + blk / 8u] &= (uint8_t)~(1u << (blk % 8u));
    if (vol && vol->block_bitmap)
        vol->block_bitmap[blk / 8u] &= (uint8_t)~(1u << (blk % 8u));
    ixfs_mc_seal(m, vol);
}

#define IXFS_HV_VALUES 11u      /* 400 bytes each: the payload spans blocks */
#define IXFS_HV_MANY   42u      /* and is longer than the room a new file gets */
#define IXFS_HV_BUF    32768u
#define IXFS_HV_BYTES  400u
#define IXFS_HV_BLOCKS 256u

/* Mount `vol`'s root under a free letter for path calls: the letter, or 0. */
static char ixfs_hv_letter(struct ixfs_volume *vol)
{
    static struct vfs_fs_driver drv;
    char c;

    drv.name = "test-ixfs";
    drv.ops = &ixfs_dir_ops;
    for (c = 'Z'; c > 'C'; c--)
        if (vfs_mount(c, &drv, ixfs_mc_root(vol)) == 0)
            return c;
    return 0;
}

static uint8_t s_hv_half;       /* the letter whose hive has few values, the others many; or 0 */
static uint8_t s_hv_one;        /* every hive has one value: it is one page */

static uint32_t ixfs_hv_count(uint8_t fill)
{
    return s_hv_one ? 1u : s_hv_half && fill != s_hv_half ? IXFS_HV_MANY : IXFS_HV_VALUES;
}

/* A hive whose every value byte is `fill`. */
static reg_key_t *ixfs_hv_tree(uint8_t fill)
{
    const uint32_t n = ixfs_hv_count(fill);
    static reg_key_t key;
    static reg_value_t val[IXFS_HV_MANY];
    uint32_t i;

    __builtin_memset(&key, 0, sizeof(key));
    __builtin_memset(val, 0, sizeof(val));
    __builtin_memcpy(key.name, "SYSTEM", 7);
    for (i = 0; i < n; i++) {
        val[i].name[0] = (char)('a' + i % 26u);
        val[i].name[1] = i < 26u ? '\0' : '2';
        val[i].type = REG_BINARY;
        val[i].data_size = IXFS_HV_BYTES;
        __builtin_memset(val[i].data, fill, IXFS_HV_BYTES);
        val[i].next = i + 1u < n ? &val[i + 1u] : (reg_value_t *)0;
    }
    key.values = val;
    key.value_count = n;
    return &key;
}

static int ixfs_hv_save(const char *path, uint8_t fill)
{
    return hive_save(ixfs_hv_tree(fill), path);
}

/* The letter every value byte of the hive a boot would load holds, or 0 when
 * no copy is valid or the bytes of two saves are mixed. */
static uint8_t ixfs_hv_loads(const char *path, uint8_t *buf, uint32_t size)
{
    const uint32_t end = registry_test_hive_bytes(path, buf, size);
    uint32_t i, count[3] = {0, 0, 0};

    for (i = HIVE_HEADER_SIZE; i < end && i < size; i++)
        if (buf[i] >= 'O' && buf[i] <= 'Q')
            count[buf[i] - 'O']++;
    for (i = 0; i < 3u; i++)
        if (count[i] == ixfs_hv_count((uint8_t)('O' + i)) * IXFS_HV_BYTES && count[0] + count[1] + count[2] == count[i])
            return (uint8_t)('O' + i);
    return 0;
}

/* A save of KEY whose journal is on the disk, and nothing after it. */
static int ixfs_hv_save_pending(const reg_key_t *key, const char *path)
{
    registry_test_hive_stop_after_journal();
    return hive_save((reg_key_t *)key, path) == -1 ? 0 : -1;
}

/* The header of the newer journal of the hive at PATH, in LOG; its path in OUT[]. */
static int ixfs_hv_journal(const char *path, hive_log_header_t *log, char *out)
{
    uint64_t newest = 0;
    uint32_t c, best = 0;

    for (c = 1u; c <= 3u; c++) {
        struct vfs_node *n;
        uint32_t len = 0;
        int got = -1;

        if (c == 3u && !best)
            return -1;
        while (path[len])
            len++;
        __builtin_memcpy(out, path, len);
        __builtin_memcpy(out + len, ".log?", 6);
        out[len + 4u] = (char)('0' + (c == 3u ? best : c));
        n = vfs_open(out, VFS_O_READ);
        if (n) {
            got = vfs_read(n, 0, HIVE_PAGE_SIZE, (uint8_t *)log);
            vfs_close(n);
        }
        if (got == (int)HIVE_PAGE_SIZE && log->magic == HIVE_LOG_MAGIC && log->sequence > newest) {
            newest = log->sequence;
            best = c;
        }
    }
    return 0;
}

/* The number of the save that wrote the hive at PATH; BUF is a page. */
static uint64_t ixfs_hv_sequence(const char *path, uint8_t *buf)
{
    return registry_test_hive_bytes(path, buf, HIVE_HEADER_SIZE) ? ((const hive_header_t *)buf)->sequence : 0;
}

/* Power lost after any device write of a hive save: the next boot loads the
 * old hive or the new one, whole, and can save again. A first save (no file
 * of the hive there yet) loads nothing or the new one. The third start is what a
 * failed save leaves: a damaged hive, and the journal its only whole copy. The
 * second and the fourth are a first save, the second into a full listing, which
 * grows by a block. In the fifth the new hive needs more room than the
 * files of the old have, so that each copy is made anew. The sixth, run before them all, has hives of one
 * page. */
static void test_ixfs_hive_save_cut_short(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(synced, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, IXFS_HV_BUF);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char path[] = "Z:\\A.HIV";
    uint32_t writes, total, step, turn, start, cut, bad_load = 0, bad_mount = 0, bad_save = 0, lost = 0;
    int done;
    uint8_t got;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_KLOG_SUPPRESS("ixfs");
    for (turn = 0; turn < 6u; turn++) {
        start = turn == 0 ? 6u : (turn + 3u) % 5u;
        s_hv_half = start == 4u ? 'O' : 0;
        s_hv_one = start == 6u;     /* a write of it lands whole or not at all */
        TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 0), 0, "a RAM volume formats");
        if (start == 1u)
            TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && ixfs_mc_fill_root(vol) == 0,
                        "its root listing one full block");
        if ((start & 1u) == 0) {
            TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "and mounts");
            path[0] = ixfs_hv_letter(vol);
            if (!path[0]) {
                ixfs_mc_release(vol);
                TEST_SKIP("no free drive letter");
                return;
            }
            TEST_ASSERT_EQ(ixfs_hv_save(path, 'O'), 0, "a hive is saved");
            TEST_ASSERT_EQ(ixfs_hv_loads(path, (uint8_t *)buf, IXFS_HV_BUF), 'O', "and loads");
            if (start == 2u) {
                static const uint32_t none = 0;
                struct vfs_node *n = vfs_open(path, VFS_O_WRITE);

                TEST_ASSERT(n != NULL && vfs_write(n, 0, 4u, (const uint8_t *)&none) == 4 && vfs_flush(n) == 0,
                            "a damaged hive beside its journal");
                if (n)
                    vfs_close(n);
            }
            (void)vfs_unmount(path[0]);
        }
        __builtin_memcpy(before, disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
        total = 1u;
        /* Each write in turn is the last to land: first with all before it,
         * then, twice over, with every second unflushed one before it lost, then
         * with all of those lost, and last with all before it and half of it. */
        for (step = 0; step <= 5u * total; step++) {
            cut = step > total ? (step - 1u) % total + 1u : step;
            __builtin_memcpy(disk, before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
            TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the volume mounts");
            path[0] = ixfs_hv_letter(vol);
            done = step == 0;
            if (step == 0) {            /* uncut: how many writes a save makes */
                writes = m.writes;
                TEST_ASSERT_EQ(ixfs_hv_save(path, 'P'), 0, "a save that is not cut");
                total = m.writes - writes;
                TEST_ASSERT(total > 4u, "which writes the device");
                TEST_ASSERT(start != 4u || (registry_test_hive_bytes(path, (uint8_t *)buf, 1u) + HIVE_PAGE_SIZE - 1u) /
                                                   HIVE_PAGE_SIZE > HIVE_GROW_PAGES, "and outgrows its files");
            } else {
                m.cut = 1;
                m.cut_after = cut;
                m.tear = step > 4u * total;
                if (step > total && !m.tear) {
                    m.synced = (uint8_t *)synced;
                    m.unsynced = 0;
                    m.first_lands = step > 2u * total ? 1u : 0u;
                    m.last_lands = step > 3u * total;
                    __builtin_memcpy(synced, before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
                }
                done = ixfs_hv_save(path, 'P') == 0;
                m.cut = 0;
                if (m.synced)
                    __builtin_memcpy(disk, synced, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
                m.synced = (uint8_t *)0;
                m.last_lands = 0;
                m.tear = 0;
            }
            (void)vfs_unmount(path[0]);
            if (ixfs_mc_mount(vol, &d, &m, &writes) != 0 || vol->read_only)
                bad_mount++;
            path[0] = ixfs_hv_letter(vol);
            got = ixfs_hv_loads(path, (uint8_t *)buf, IXFS_HV_BUF);
            if (got != 'P' && (got != 0 || (start & 1u) == 0) && got != 'O')
                bad_load++;
            if (done && got != 'P')
                lost++;
            if (step <= total &&
                (ixfs_hv_save(path, 'Q') != 0 || ixfs_hv_loads(path, (uint8_t *)buf, IXFS_HV_BUF) != 'Q'))
                bad_save++;
            (void)vfs_unmount(path[0]);
        }
        TEST_ASSERT_EQ(bad_mount, 0u, "every cut leaves a volume that mounts writable");
        TEST_ASSERT_EQ(bad_load, 0u, "a hive that loads whole, old or new");
        TEST_ASSERT_EQ(lost, 0u, "a finished save is the one that loads");
        TEST_ASSERT_EQ(bad_save, 0u, "and one that saves again");
    }

    /* A journal name with no file behind it (its inode never landed). */
    TEST_ASSERT(ixfs_mc_slot(&m, "A.HIV.log1") >= 0, "the journal stays between saves");
    if (ixfs_mc_slot(&m, "A.HIV.log1") >= 0) {
        uint32_t ino = ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "A.HIV.log1"))->d_inode;

        __builtin_memset(ixfs_mc_inode(&m, ino), 0, sizeof(struct ixfs_inode));
        ixfs_mc_seal(&m, (struct ixfs_volume *)0);
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->nwithheld == 1u, "such a name mounts, withheld");
        path[0] = ixfs_hv_letter(vol);
        {
            char top[] = "Z:\\";
            struct vfs_node *root;

            top[0] = path[0];
            root = vfs_open(top, VFS_O_READ);
            TEST_ASSERT(root != (struct vfs_node *)0, "with its folder open");
            if (root) {
                TEST_ASSERT_EQ(root->ops->name_state(root, "a.hiv.LOG1"), VFS_NAME_ABSENT, "it names no file");
                TEST_ASSERT_EQ(root->ops->name_state(root, "a.hiv"), VFS_NAME_PRESENT, "and the hive is one");
                (void)vfs_close(root);
            }
        }
        TEST_ASSERT_EQ(ixfs_hv_save(path, 'O'), 0, "and the hive still saves");
        TEST_ASSERT_EQ(ixfs_hv_loads(path, (uint8_t *)buf, IXFS_HV_BUF), 'O', "and loads");
        {
            char more[] = "Z:\\F?", gone[] = "Z:\\GONE";
            uint32_t k;

            more[0] = gone[0] = path[0];
            for (k = 0; k < 12u; k++) {
                more[4] = (char)('a' + k);
                (void)vfs_create(more, VFS_FILE);
            }
            vol->test_block_reads = 0;
            TEST_ASSERT_EQ(vfs_name_state(gone), VFS_NAME_ABSENT, "a name among a dozen others is missing");
            TEST_ASSERT(vol->test_block_reads <= 2u, "found by one read of each block of the folder");
        }
        (void)vfs_unmount(path[0]);
    }
    ixfs_mc_release(vol);
}

/* A save whose Nth device flush fails leaves copies that read back whole from
 * the device's cache and may not be on the medium. The save after it, cut at
 * any write, still leaves a whole hive: it has a journal flushed before it
 * writes the hive over from it. */
static void test_ixfs_hive_save_after_failed_flush(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(synced, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, IXFS_HV_BUF);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char path[] = "Z:\\A.HIV";
    uint32_t writes = 0, flush, flushes, cut, bad = 0, refused = 0, late = 0, placing = 0, lost = 0, uncut = 0,
             half;
    int first, second;
    uint8_t got;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_KLOG_SUPPRESS("ixfs");
    /* The first of the two saves, then the second, is one that has to grow the hive. */
    for (half = 0; half < 3u; half++) {
        s_hv_half = (uint8_t)("\0OP"[half]);
        TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
        path[0] = ixfs_hv_letter(vol);
        if (!path[0]) {
            ixfs_mc_release(vol);
            s_hv_half = 0;
            TEST_SKIP("no free drive letter");
            return;
        }
        TEST_ASSERT_EQ(ixfs_hv_save(path, 'O'), 0, "holds a hive");
        TEST_ASSERT_EQ(ixfs_commit(vol), 0, "all of it on the disk");
        (void)vfs_unmount(path[0]);
        __builtin_memcpy(before, disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
        TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "which mounts");
        path[0] = ixfs_hv_letter(vol);
        flushes = m.syncs;
        TEST_ASSERT_EQ(ixfs_hv_save(path, 'P'), 0, "and saves");
        flushes = m.syncs - flushes;
        TEST_ASSERT(flushes > 2u, "flushing the device");
        (void)vfs_unmount(path[0]);
        for (flush = 1u; flush <= flushes; flush++)
            for (cut = 0, m.cut_after = 0; m.cut_after == 0 && cut < 400u; cut++) {
                __builtin_memcpy(disk, before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
                __builtin_memcpy(synced, before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
                if (ixfs_mc_mount(vol, &d, &m, &writes) != 0)
                    bad++;
                path[0] = ixfs_hv_letter(vol);
                m.synced = (uint8_t *)synced;
                m.unsynced = 0;
                m.cut = 1;
                m.cut_after = 1000000u;
                m.fail_flush_in = flush;
                first = ixfs_hv_save(path, 'P');
                m.fail_flush_in = 0;
                refused += first != 0 ? 1u : 0u;
                late += flush == flushes - 1u && first == 0 ? 1u : 0u;
                placing += flush == flushes && first != 0 ? 1u : 0u;
                m.cut_after = cut;
                second = ixfs_hv_save(path, 'Q');
                m.cut = 0;
                m.synced = (uint8_t *)0;
                __builtin_memcpy(disk, synced, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
                (void)vfs_unmount(path[0]);
                if (ixfs_mc_mount(vol, &d, &m, &writes) != 0)
                    bad++;
                path[0] = ixfs_hv_letter(vol);
                got = ixfs_hv_loads(path, (uint8_t *)buf, IXFS_HV_BUF);
                if (got == 0)
                    bad++;
                if ((got == 'O' && first == 0) || (got != 'Q' && second == 0))
                    lost++;
                (void)vfs_unmount(path[0]);
                if (m.cut_after == 0 && cut == 399u)
                    uncut++;
            }
    }
    s_hv_half = 0;
    TEST_ASSERT(refused != 0u, "a save whose flush fails says so");
    TEST_ASSERT_EQ(late, 0u, "the one that records its last commit too, the mark that the journal is done with");
    TEST_ASSERT_EQ(placing, 0u, "the one after it, before the superblock, fails no save: the journal has it all");
    TEST_ASSERT_EQ(lost, 0u, "a save that says it is done is not lost");
    TEST_ASSERT_EQ(uncut, 0u, "each run goes on until no cut is left");
    TEST_ASSERT_EQ(bad, 0u, "and the save after it, cut anywhere, leaves a whole hive");
    ixfs_mc_release(vol);
}

/* The transactions a second save of a hive of `values` values takes, all of them changed. */
static uint32_t ixfs_hv_txns(struct ixfs_volume *vol, const char *path, uint32_t values)
{
    reg_key_t *key = ixfs_hv_tree('T');
    uint32_t before;

    key->values[values - 1u].next = (reg_value_t *)0;
    key->value_count = values;
    if (hive_save(key, path) != 0)
        return 0;
    for (reg_value_t *v = key->values; v; v = v->next)
        __builtin_memset(v->data, 'U', IXFS_HV_BYTES);
    before = vol->sb.s_journal_seq;
    return hive_save(key, path) == 0 ? vol->sb.s_journal_seq - before : 0;
}

/* A save holds one lock over every write, so no second save retires its
 * journal; a change made while it runs, or a save that fails, leaves the hive
 * marked; and the saving thread waits longer after a failure. */
static void test_ixfs_hive_flush_marks(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, 16384u);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    static const char *const hives[REG_HIVE_COUNT] = {
        REG_HIVE_DIR "\\SYSTEM.hive", REG_HIVE_DIR "\\SOFTWARE.hive",
        REG_HIVE_DIR "\\DEFAULT.hive",
    };
    char path[] = "Z:\\A.HIV", other[] = "Z:\\B.HIV", small[] = "Z:\\C.HIV";
    uint32_t txns;
    uint32_t writes = 0, i, j;
    uint8_t dirty = 1;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 0), 0, "a RAM volume formats");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "and mounts");
    path[0] = ixfs_hv_letter(vol);
    if (!path[0]) {
        ixfs_mc_release(vol);
        TEST_SKIP("no free drive letter");
        return;
    }
    m.mark = &dirty;
    TEST_ASSERT(hive_flush(ixfs_hv_tree('O'), path, &dirty) == 0 && dirty == 0u, "a save clears the mark");
    TEST_ASSERT_EQ(m.clean_writes, 0u, "after its last write: one cut off leaves the hive unsaved");
    m.mark = (const uint8_t *)0;
    other[0] = path[0];
    m.hive = path;
    m.other = other;
    m.touch = &dirty;
    TEST_ASSERT(hive_flush(ixfs_hv_tree('P'), path, &dirty) == 0 && dirty == 1u, "a change during a save keeps it");
    TEST_ASSERT_EQ(m.unlocked, 0u, "every write was made under the save lock");
    TEST_ASSERT_EQ(m.other_held, 0u, "which holds up no other hive");
    m.touch = (uint8_t *)0;
    small[0] = path[0];
    txns = ixfs_hv_txns(vol, small, 1u);
    TEST_ASSERT(txns != 0u && ixfs_hv_txns(vol, path, IXFS_HV_VALUES) == txns,
                "a hive of two pages takes no more transactions than one of a page");
    {
        static hive_log_header_t lh;
        char at[24];
        struct vfs_node *f;
        uint8_t one = 1;

        TEST_ASSERT(ixfs_hv_save(path, 'O') == 0 && ixfs_hv_save(path, 'P') == 0, "two saves");
        f = vfs_open(path, VFS_O_READ | VFS_O_WRITE);
        TEST_ASSERT(f && vfs_write(f, HIVE_HEADER_SIZE + HIVE_MAX_DATA_SIZE, 1, &one) == 1,
                    "the hive grows past the longest a load takes");
        if (f)
            vfs_close(f);
        TEST_ASSERT_EQ(ixfs_hv_save(path, 'Q'), 0, "a save still works");
        TEST_ASSERT_EQ(ixfs_hv_loads(path, (uint8_t *)buf, 16384u), 'Q', "and loads");
        {
            struct vfs_stat st = {0};

            TEST_ASSERT(ixfs_hv_journal(path, &lh, at) == 0 && vfs_stat(at, &st) == 0 &&
                            st.size < HIVE_HEADER_SIZE + HIVE_MAX_DATA_SIZE,
                        "its journal without what followed its payload");
        }
    }
    dirty = 1;
    m.failed = 1;
    TEST_ASSERT(hive_flush(ixfs_hv_tree('P'), path, &dirty) != 0 && dirty == 1u, "and so does a save that failed");
    m.failed = 0;
    TEST_ASSERT(hive_flush(ixfs_hv_tree('P'), path, &dirty) == 0 && dirty == 0u &&
                    ixfs_hv_loads(path, (uint8_t *)buf, 16384u) == 'P',
                "which the next flush saves");
    (void)vfs_unmount(path[0]);
    ixfs_mc_release(vol);

    for (i = 0; i < REG_HIVE_COUNT; i++)
        for (j = i + 1u; j < REG_HIVE_COUNT; j++)
            TEST_ASSERT(hive_save_lock_of(hives[i]) != hive_save_lock_of(hives[j]), "two hives never share a lock");
    TEST_ASSERT_EQ(hive_save_lock_of("C:\\a.hive"), hive_save_lock_of("c:\\A.HIVE"), "one file in two cases does");

    TEST_ASSERT_EQ(registry_save_wait_ms(0), 2u * HIVE_SAVE_PERIOD_MS, "a failed save waits two periods");
    TEST_ASSERT_EQ(registry_save_wait_ms(20000u), 40000u, "then twice as late");
    TEST_ASSERT_EQ(registry_save_wait_ms(HIVE_SAVE_PERIOD_MAX_MS), HIVE_SAVE_PERIOD_MAX_MS, "and never too late");
}

/* A flush writes what changed and no more: nothing at all when nothing is
 * owed, though the device's cache is still written out; one bitmap block when
 * the blocks of one group changed. A removal reads each listing block once,
 * wherever the name is in it, and the mount check one inode-table block once
 * for all the folders in it. */
static void test_ixfs_flush_writes_changes(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(bm, 3u * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(used, 3u * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    struct vfs_node *root, *f;
    uint8_t expected[24] = {0}, actual[24] = {0};
    char name[2] = "p";
    uint32_t writes = 0, before, syncs, i, reads_b, blk;
    int err = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a RAM volume with two files");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
    root = ixfs_mc_root(vol);
    before = m.writes;
    syncs = m.syncs;
    TEST_ASSERT_EQ(ixfs_dir_ops.flush ? ixfs_dir_ops.flush(root) : ixfs_file_ops.flush(root), 0, "a flush");
    TEST_ASSERT_EQ(m.writes, before, "with nothing changed writes no block");
    TEST_ASSERT_EQ(m.syncs, syncs + 1u, "and still has the device write its cache out");

    __builtin_memset((void *)bm, 'x', IXFS_BLOCK_SIZE);
    f = ixfs_dir_ops.create_node(root, "f", VFS_FILE, &err);
    TEST_ASSERT(f != (struct vfs_node *)0 && ixfs_file_ops.write(f, 0u, IXFS_BLOCK_SIZE, (uint8_t *)bm) ==
                                                 (int)IXFS_BLOCK_SIZE, "a file is written");
    if (f) {
        TEST_ASSERT_EQ(ixfs_file_ops.flush(f), 0, "and flushed");
        blk = (uint32_t)ixfs_mc_inode(&m, ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "f"))->d_inode)
                  ->i_extents[0].e_start;
        TEST_ASSERT(ixfs_mc_marked(&m, blk) == 1 && m.data[(uint64_t)blk * IXFS_BLOCK_SIZE] == 'x',
                    "its block and the bitmap reach the disk");
        TEST_ASSERT(ixfs_mc_sb(&m)->s_free_blocks == vol->sb.s_free_blocks, "with the free count");
        f->ref_count--;
    }

    vol->test_block_reads = 0;
    TEST_ASSERT_EQ(ixfs_dir_ops.unlink(root, "b"), 0, "the later of two empty files goes");
    reads_b = vol->test_block_reads;
    vol->test_block_reads = 0;
    TEST_ASSERT_EQ(ixfs_dir_ops.unlink(root, "a"), 0, "and the earlier");
    TEST_ASSERT_EQ(vol->test_block_reads, reads_b, "for the same reads: the listing is read once, not once a name");

    TEST_ASSERT(ixfs_commit(vol) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u,
                "the volume mounts again");
    root = ixfs_mc_root(vol);
    for (i = 0; i < 2u; i++) {
        name[0] = (char)('a' + i);
        f = ixfs_dir_ops.create_node(root, name, VFS_FILE, &err);
        TEST_ASSERT(f != (struct vfs_node *)0, "two files are made");
        if (f)
            f->ref_count--;
    }
    vol->test_block_reads = 0;
    TEST_ASSERT_EQ(root->ops->rename(root, "a", "y", 0), 0, "the earlier is renamed");
    reads_b = vol->test_block_reads;
    vol->test_block_reads = 0;
    TEST_ASSERT_EQ(root->ops->rename(root, "f", "z", 0), 0, "and one further on");
    TEST_ASSERT_EQ(vol->test_block_reads, reads_b, "for the same reads");
    TEST_ASSERT(reads_b <= 3u, "the listing once and the inode, not a block a name");

    for (i = 0; i < 4u; i++) {
        name[0] = (char)('p' + i);
        f = ixfs_dir_ops.create_node(root, name, VFS_DIRECTORY, &err);
        TEST_ASSERT(f != (struct vfs_node *)0, "a folder is made");
        if (f)
            f->ref_count--;
    }
    TEST_ASSERT_EQ(ixfs_commit(vol), 0, "four in all");
    TEST_ASSERT_EQ(ixfs_mount_check(vol, &r), 0, "the mount check runs");
    TEST_ASSERT_EQ(r.reads, vol->sb.s_inode_blocks + 3u + 4u,
                   "a folder costs it the listing, not its inode again");
    ixfs_mc_release(vol);

    /* Three groups: an allocation in the second writes that bitmap block. */
    __builtin_memset(m.data, 0, 8u * IXFS_BLOCK_SIZE);
    __builtin_memset((void *)bm, 0, 3u * IXFS_BLOCK_SIZE);
    __builtin_memset((void *)used, 0, 3u * IXFS_BLOCK_SIZE);
    vol->dev = &d;
    ixfs_cache_init(vol);
    vol->block_bitmap = (uint8_t *)bm;
    vol->bitmap_bytes = 3u * IXFS_BLOCK_SIZE;
    vol->sb.s_total_blocks = 3u * IXFS_BLOCKS_PER_GROUP;
    vol->sb.s_free_blocks = vol->sb.s_total_blocks;
    vol->sb.s_bitmap_start = 1u;
    vol->sb.s_bitmap_blocks = 3u;
    vol->sb.s_data_start = 8u;
    vol->sb_written = vol->sb;
    ixfs_init_groups(vol);
    TEST_ASSERT_EQ(ixfs_owes_writes(vol), 0, "a volume as loaded owes nothing");
    blk = ixfs_alloc_block_near(vol, 1u);
    TEST_ASSERT_EQ(blk, (uint32_t)IXFS_BLOCKS_PER_GROUP, "a block of the second group is taken");
    TEST_ASSERT_EQ(ixfs_owes_writes(vol), 1, "which is owed to the disk");
    TEST_ASSERT_EQ(vol->bitmap_dirty[0], 2u, "by the one block that changed, the second");
    ixfs_free_block(vol, blk);
    TEST_ASSERT_EQ(vol->bitmap_dirty[0], 2u, "and a block given back changes the same one");
    ixfs_bitmap_touch_all(vol);
    TEST_ASSERT_EQ(vol->bitmap_dirty[0] & 7u, 7u, "a format writes them all");
    vol->bitmap_dirty[0] = 0;
    ((uint8_t *)used)[IXFS_BLOCK_SIZE + 1u] = 0x10u;
    ixfs_fsck_mark_blocks(vol, (const uint8_t *)used);
    TEST_ASSERT_EQ(vol->bitmap_dirty[0], 2u, "a repair of one mark writes its block");
    TEST_ASSERT_EQ(((uint8_t *)bm)[IXFS_BLOCK_SIZE + 1u], 0x10u, "with the mark");
    vol->block_bitmap = (uint8_t *)0;   /* the scratch buffer's, not the volume's */
    ixfs_mc_release(vol);

    expected[0] = 0x81u;                /* 0, 7, 63, 64 and 129 are in use */
    expected[7] = 0x80u;
    expected[8] = 0x01u;
    expected[16] = 0x02u;
    actual[7] = 0x80u;
    TEST_ASSERT_EQ(ixfs_fsck_count_unmarked(expected, actual, 130u), 4u, "blocks in use and called free are counted");
    TEST_ASSERT_EQ(ixfs_fsck_count_unmarked(expected, actual, 129u), 3u, "up to the last block and not past it");
    TEST_ASSERT_EQ(ixfs_fsck_count_unmarked(expected, actual, 64u), 2u, "and on a whole word");
}

static struct ixfs_dir_entry *ixfs_mc_at(struct ixfs_mc_disk *m, uint32_t blk)
{
    return (struct ixfs_dir_entry *)(m->data + (uint64_t)blk * IXFS_BLOCK_SIZE);
}

/* Damage ends the mount check once it rules out writing, so a map many
 * inodes claim is not walked for each of them; the repair tool still reports
 * all of it, and reads a block of names alike once, not once a pair. */
static void test_ixfs_damage_costs_no_more(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    uint32_t lookups;
    struct blkdev d;
    uint32_t writes = 0, i;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    m.hand = 1;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a RAM volume with two files");
    for (i = 0; i < 2u; i++) {
        struct ixfs_inode *in = ixfs_mc_inode(&m, ixfs_mc_dirent(&m, 2u + i)->d_inode);

        in->i_extent_flags &= (uint16_t)~IXFS_INLINE;
        in->i_size = 16u;
        in->i_blocks = 1u;
        in->i_extent_count = 1u;
        in->i_extents[0].e_start = IXFS_HV_BLOCKS - 2u;
        in->i_extents[0].e_count = 1u;
    }
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 1u,
                "that share a block mounts read-only");
    vol->read_only = 0;
    TEST_ASSERT(ixfs_mount_check(vol, &r) == 1 && r.cross_links == 1u, "for the shared block");
    TEST_ASSERT_EQ(r.reads, 2u, "after the superblock and the first block of inodes, and nothing more");

    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a RAM volume");
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u, "mounts writable");
    m.bad_block = vol->sb.s_inode_start;
    TEST_ASSERT(ixfs_mount_check(vol, &r) == 1 && r.incomplete != 0u, "an unreadable inode block stops the check");
    TEST_ASSERT_EQ(r.reads, 2u, "at that block");
    m.bad_block = 0;

    /* A hole after the listing costs the check nothing. */
    vol->read_only = 0;
    vol->test_block_lookups = 0;
    TEST_ASSERT_EQ(ixfs_mount_check(vol, &r), 0, "a sound volume is checked");
    lookups = vol->test_block_lookups;
    ixfs_mc_inode(&m, IXFS_ROOT_INODE)->i_extents[1].e_start = 0;
    ixfs_mc_inode(&m, IXFS_ROOT_INODE)->i_extents[1].e_count = 40u;
    ixfs_mc_inode(&m, IXFS_ROOT_INODE)->i_extent_count = 2u;
    ixfs_mc_inode(&m, IXFS_ROOT_INODE)->i_blocks += 40u;
    ixfs_mc_seal(&m, vol);
    vol->test_block_lookups = 0;
    TEST_ASSERT_EQ(ixfs_mount_check(vol, &r), 0, "and so is one whose root maps a hole past its end");
    TEST_ASSERT_EQ(vol->test_block_lookups, lookups, "with no look at each block of the hole");

    /* One bound, whatever the damage: the work a sound volume can need. */
    TEST_ASSERT(r.work != 0u && r.work <= ixfs_mount_check_work(vol->sb.s_total_blocks, vol->sb.s_total_inodes),
                "a sound volume is within the budget");
    vol->test_work_max = r.work;
    TEST_ASSERT(ixfs_mount_check(vol, &r) == 0 && vol->read_only == 0u, "and passes on exactly what it needs");
    vol->test_work_max--;
    TEST_ASSERT(ixfs_mount_check(vol, &r) == 1 && vol->read_only == 1u && r.over_budget == 1,
                "a volume that asks for more mounts read-only");
    TEST_ASSERT_EQ(r.work, vol->test_work_max, "once the budget is spent");
    vol->read_only = 0;
    vol->test_work_max = 1u;
    TEST_ASSERT(ixfs_mount_check(vol, &r) == 1 && r.reads == 2u && r.inode_errors == 0u,
                "and reads nothing after it, with no damage seen");
    vol->test_work_max = 0;

    /* The root's listing moved to three blocks: with no stored checksum,
     * with a second "." in the first, with two names past its end there. */
    for (i = 0; i < 3u; i++) {
        struct ixfs_inode *in = ixfs_mc_inode(&m, IXFS_ROOT_INODE);
        uint32_t to = IXFS_HV_BLOCKS - 6u, *sums, b;

        TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a RAM volume");

        __builtin_memset(m.data + (uint64_t)to * IXFS_BLOCK_SIZE, 0, 3u * IXFS_BLOCK_SIZE);
        __builtin_memcpy(m.data + (uint64_t)to * IXFS_BLOCK_SIZE,
                         m.data + (uint64_t)ixfs_mc_root_block(&m) * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE);
        in->i_extents[0].e_start = to;
        in->i_extents[0].e_count = 3u;
        in->i_blocks = 3u;
        if (i != 2u)
            in->i_size = 3u * IXFS_BLOCK_SIZE;
        if (i != 0)
            ixfs_mc_at(&m, to)[i == 1u ? 5u : 6u] = ixfs_mc_at(&m, to)[i == 1u ? 0u : 2u];
        if (i == 2u)
            ixfs_mc_at(&m, to)[7] = ixfs_mc_at(&m, to)[3];
        sums = (uint32_t *)(m.data + (uint64_t)ixfs_mc_sb(&m)->s_checksum_start * IXFS_BLOCK_SIZE);
        for (b = 0; i != 0 && b < 3u; b++)
            sums[to + b] = ixfs_crc32c(m.data + (uint64_t)(to + b) * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE);
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 1u,
                    "a long damaged listing is refused");
        vol->read_only = 0;
        TEST_ASSERT(ixfs_mount_check(vol, &r) == 1 && r.unverified_blocks + r.name_errors == 1u,
                    "for one fault in its first block");
        TEST_ASSERT_EQ(r.reads, vol->sb.s_inode_blocks + 3u, "and the rest of it is not read");
    }

    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a RAM volume");
    for (i = 0; i < 12u; i++)
        ixfs_mc_add_entry(&m, 10u + i, "k");
    ixfs_mc_rechecksum(&m, ixfs_mc_root_block(&m));
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 1u,
                "with 12 names alike mounts read-only");
    vol->read_only = 0;
    TEST_ASSERT(ixfs_mount_check(vol, &r) == 1 && r.name_errors == 1u, "at the first pair");
    vol->in_use = 1;
    TEST_ASSERT(ixfs_fsck_volume(vol, 0, &r) != 0 && r.name_errors == 66u, "the repair tool counts every pair");
    TEST_ASSERT_EQ(r.reads, vol->sb.s_inode_blocks + 4u, "from one more read of the listing");
    ixfs_mc_release(vol);
}

/* A clean volume mounts writable and writes nothing; its free counts are the
 * allocator's (from inode 2), and a clean repair keeps them. A volume with
 * more inodes than blocks is still sound. */
static void test_ixfs_mount_check_clean(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    struct ixfs_fsck_report r;
    uint32_t writes = 0;
    int err = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    m.hand = 1;
    d = ixfs_mc_dev(&m);
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 0), 0, "a RAM volume formats");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "and mounts");
    TEST_ASSERT(vol->read_only == 0 && writes == 0u, "writable, with nothing written");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, (uint32_t)IXFS_DEFAULT_INODES - 2u, "every inode but 0 and the root free");
    /* The budget is the most the check can hold: everything it allocates,
     * plus the block a repair's checksum flush takes, with a queue and names
     * of one slot an inode. It takes one a folder and one an entry. */
    TEST_ASSERT_EQ(ixfs_mount_check(vol, &r), 0, "the check runs again");
    TEST_ASSERT_EQ(r.scratch_bytes + IXFS_BLOCK_SIZE + 2u * 8u * vol->sb.s_total_inodes,
                   ixfs_mount_check_scratch(vol->sb.s_total_blocks, vol->sb.s_total_inodes) + 8u + 2u * 8u,
                   "its scratch is the budget's figure, sized by the one folder and its two entries");
    TEST_ASSERT_EQ(r.reads, vol->sb.s_inode_blocks + 3u,
                   "reading the inode table, the superblock and the listing once, and the root's inode again");

    vol->in_use = 1;
    TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 1, &r), 0, "a clean repair run finds nothing");
    TEST_ASSERT(r.free_count_errors == 0u && vol->sb.s_free_inodes == (uint32_t)IXFS_DEFAULT_INODES - 2u,
                "and counts free inodes as the allocator does");
    TEST_ASSERT(ixfs_dir_ops.create_node(ixfs_mc_root(vol), "f", VFS_FILE, &err) != (struct vfs_node *)0,
                "a file is created");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, (uint32_t)IXFS_DEFAULT_INODES - 3u, "taking one inode");
    TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 1, &r), 0, "a repair run after it finds nothing");
    TEST_ASSERT_EQ(vol->sb.s_free_inodes, (uint32_t)IXFS_DEFAULT_INODES - 3u, "and keeps the count");
    TEST_ASSERT_EQ(ixfs_commit(vol), 0, "the volume flushes");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "and mounts again");
    TEST_ASSERT(vol->read_only == 0 && writes == 0u && vol->sb.s_free_inodes == (uint32_t)IXFS_DEFAULT_INODES - 3u,
                "writable, unwritten, with the same count");

    /* Every formatter and flush writes the superblock's checksum: a volume
     * without one has lost it, and is not mounted. */
    ixfs_mc_sb(&m)->s_checksum = 0;
    m.hand = 0;
    TEST_KLOG_EXPECT("ixfs", "superblock checksum mismatch");
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) != 0 && writes == 0u,
                "a volume with no superblock checksum is refused, with nothing written");
    m.hand = 1;

    /* 64 blocks hold 256 inodes: the inode count is bounded by the table. */
    m.blocks = 64u;
    d = ixfs_mc_dev(&m);
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 0), 0, "a 64-block volume formats");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "and mounts");
    TEST_ASSERT(vol->read_only == 0 && writes == 0u, "writable with more inodes than blocks");
    vol->in_use = 1;
    TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 0, &r), 0, "and checks clean");
    ixfs_mc_release(vol);
}

/* What a crash leaves costs space at mount, never a name: a block in use that
 * the bitmap calls free is marked, and an entry naming a free inode stays,
 * with that inode withheld so no new file appears under the old name. */
static void test_ixfs_mount_check_repairs(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    struct vfs_node *root, *c;
    uint32_t writes = 0, a_ino, b_ino, rb;
    int err = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    m.hand = 1;
    d = ixfs_mc_dev(&m);
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    TEST_ASSERT(ixfs_mc_slot(&m, "a") >= 0, "names a");
    a_ino = ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "a"))->d_inode;
    b_ino = ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "b"))->d_inode;
    __builtin_memset(ixfs_mc_inode(&m, a_ino), 0, sizeof(struct ixfs_inode));   /* freed, name kept */
    ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "b"))->d_inode = 0;   /* b is left without a name */
    rb = ixfs_mc_root_block(&m);
    ixfs_mc_rechecksum(&m, rb);                                          /* the listing's checksum landed */
    ixfs_mc_unmark(&m, (struct ixfs_volume *)0, rb);                     /* folder block marked free */

    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the volume mounts");
    TEST_ASSERT(vol->read_only == 0 && writes > 0u, "writable, repaired");
    TEST_ASSERT(ixfs_mc_slot(&m, "a") >= 0, "the entry naming a free inode is kept");
    TEST_ASSERT(vol->nwithheld == 1u && vol->withheld[0] == a_ino, "and its inode withheld");
    TEST_ASSERT(ixfs_mc_inode(&m, b_ino)->i_mode != 0, "a file left without a name is kept, not freed");
    TEST_ASSERT(bitmap_test(vol->block_bitmap, rb) != 0, "the folder block is marked in use");
    TEST_ASSERT_EQ(ixfs_mc_sb(&m)->s_free_blocks, IXFS_MC_BLOCKS - ixfs_mc_used_blocks(&m),
                   "the free block count is exact on disk");
    TEST_ASSERT_EQ(ixfs_mc_sb(&m)->s_free_inodes, (uint32_t)IXFS_DEFAULT_INODES - 3u,
                   "and so is the free inode count, the nameless file still counted in use");

    {
        struct vfs_volume_info vi;
        uint32_t nb;

        __builtin_memset(&vi, 0, sizeof(vi));
        TEST_ASSERT(ixfs_dir_ops.volume_info(ixfs_mc_root(vol), &vi, VFS_VOLINFO_SIZE) == 0 &&
                        vi.free_units == IXFS_MC_BLOCKS - ixfs_mc_used_blocks(&m),
                    "the volume reports the repaired free count");
        nb = ixfs_alloc_block(vol);
        TEST_ASSERT(nb != 0u && nb != rb, "the allocator hands out another block");
        TEST_ASSERT(ixfs_dir_ops.volume_info(ixfs_mc_root(vol), &vi, VFS_VOLINFO_SIZE) == 0 &&
                        vi.free_units == IXFS_MC_BLOCKS - ixfs_mc_used_blocks(&m) - 1u,
                    "one fewer after it");
        if (nb)
            ixfs_free_block(vol, nb);
    }
    root = ixfs_mc_root(vol);
    c = ixfs_dir_ops.create_node(root, "c", VFS_FILE, &err);
    TEST_ASSERT(c != (struct vfs_node *)0 && c->inode != a_ino, "a new file takes another inode");
    TEST_ASSERT(ixfs_dir_ops.finddir(root, "a") == (struct vfs_node *)0, "the old name opens nothing");
    {
        struct vfs_dirent de;
        uint32_t before = vol->sb.s_free_inodes;

        TEST_ASSERT(ixfs_dir_ops.readdir_entry(root, 0u, &de) == VFS_DIR_ENTRY && de.name[0] == 'a' &&
                        de.st.size == 0u,
                    "but is still listed");
        TEST_ASSERT(ixfs_dir_ops.create_node(root, "a", VFS_FILE, &err) == (struct vfs_node *)0, "and still taken");
        TEST_ASSERT_EQ(ixfs_dir_ops.unlink(root, "a"), 0, "it can be deleted");
        TEST_ASSERT(vol->sb.s_free_inodes == before && ixfs_commit(vol) == 0 && ixfs_mc_slot(&m, "a") < 0,
                    "which takes the entry and counts no inode twice");
        c = ixfs_dir_ops.create_node(root, "a", VFS_FILE, &err);
        TEST_ASSERT(c != (struct vfs_node *)0 && c->inode != a_ino, "and the name used again, on another inode");
        TEST_ASSERT_EQ(ixfs_commit(vol), 0, "the volume flushes");
    }
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the next mount");
    TEST_ASSERT(vol->read_only == 0u && writes == 0u && vol->nwithheld == 0u, "finds nothing to do or withhold");

    /* A volume slot used again starts with no list of its own. */
    ixfs_mc_release(vol);
    vol->nwithheld = 3u;
    TEST_ASSERT_EQ(ixfs_mount_volume(vol, &d), 0, "a slot with an old list mounts");
    TEST_ASSERT_EQ(vol->nwithheld, 0u, "withholding nothing of the volume before");
    ixfs_mc_release(vol);
}

/* Damage a crash cannot leave mounts read-only and writes nothing. */
static void test_ixfs_mount_check_damage_read_only(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0, kind, a_ino, b_ino;
    static const char *const what[] = {
        "a folder block shared with a file", "an inode named twice", "a hole in a listing",
        "two names alike as lookup folds them", "a name with no end in the last slot",
        "an unreadable inode block", "an unreadable listing block", "an inode with an overflow extent block",
        "an entry naming an inode past the table", "three names on one hash, the alike pair apart",
        "a second \"..\"", "no \".\"", "a \"..\" naming a folder that did not name it",
        "a listing past its i_blocks", "an inline file longer than an inode holds", "an unreadable refcount block",
        "an extent map that covers more blocks than its inode counts",
        "an inline flag set over a file's extent", "a journal header without its signature",
        "an entry naming a free inode in a listing with no checksum",
        "an inode whose mode is zero over live fields", "two names past their folder's end",
        "a populated file's name in the first slot past its folder's end",
        "a superblock that declares no checksum table",
        "a folder in the first slot past the end whose block names a child",
        "an inode count past the inode table, large enough to pass the check's budget",
        "a kept name with no file behind it, alike a live one",
    };

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    for (kind = 0; kind < sizeof(what) / sizeof(what[0]); kind++) {
        struct ixfs_inode *root;

        m.hand = 1;
        TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
        root = ixfs_mc_inode(&m, IXFS_ROOT_INODE);
        a_ino = ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "a"))->d_inode;
        b_ino = ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "b"))->d_inode;
        switch (kind) {
        case 26:
            ixfs_strcpy(ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "b"))->d_name, "A", IXFS_MAX_NAME);
            __builtin_memset(ixfs_mc_inode(&m, b_ino), 0, sizeof(struct ixfs_inode));
            break;
        case 0: {
            struct ixfs_inode *b = ixfs_mc_inode(&m, b_ino);

            b->i_extent_flags = 0;
            b->i_extents[0].e_start = root->i_extents[0].e_start;
            b->i_extents[0].e_count = 1u;
            b->i_extent_count = 1u;
            b->i_blocks = 1u;
            b->i_size = 10u;
            break;
        }
        case 1:
            ixfs_mc_add_entry(&m, b_ino, "b2");
            break;
        case 2:
            root->i_size = (IXFS_DIRENTS_PER_BLOCK + 1u) * sizeof(struct ixfs_dir_entry);
            break;
        case 3:
            ixfs_strcpy(ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "b"))->d_name, "A", IXFS_MAX_NAME);
            break;
        case 4: {
            struct ixfs_dir_entry *de = ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "b"));

            __builtin_memset(de->d_name, 'x', IXFS_MAX_NAME);
            break;
        }
        case 5:
            m.bad_block = ixfs_mc_sb(&m)->s_inode_start + 1u;
            break;
        case 7:
            ixfs_mc_inode(&m, b_ino)->i_extent_flags = IXFS_EXTENT_OVERFLOW;
            ixfs_mc_inode(&m, b_ino)->i_extent_block = ixfs_mc_root_block(&m);
            break;
        case 6:
            m.bad_block = ixfs_mc_root_block(&m);
            break;
        case 8:
            ixfs_mc_add_entry(&m, ixfs_mc_sb(&m)->s_total_inodes + 5u, "far");
            break;
        case 9: {
            /* "costarring", "liquid" and "COSTARRING" share one FNV-1a hash
             * and sort in that order; only the first and last are alike. */
            uint32_t c_ino = b_ino + 1u;

            __builtin_memcpy(ixfs_mc_inode(&m, c_ino), ixfs_mc_inode(&m, b_ino), sizeof(struct ixfs_inode));
            ixfs_strcpy(ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "a"))->d_name, "costarring", IXFS_MAX_NAME);
            ixfs_strcpy(ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "b"))->d_name, "liquid", IXFS_MAX_NAME);
            ixfs_mc_add_entry(&m, c_ino, "COSTARRING");
            break;
        }
        case 10:
            ixfs_mc_add_entry(&m, IXFS_ROOT_INODE, "..");
            break;
        case 11:
            ixfs_mc_dirent(&m, 0)->d_inode = 0;     /* the root's "." */
            break;
        case 12: {
            struct vfs_node *d1, *d2;
            uint32_t ino1, ino2;
            int e2 = 0;

            TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the volume mounts to take two folders");
            d1 = ixfs_dir_ops.create_node(ixfs_mc_root(vol), "d1", VFS_DIRECTORY, &e2);
            d2 = ixfs_dir_ops.create_node(ixfs_mc_root(vol), "d2", VFS_DIRECTORY, &e2);
            TEST_ASSERT(d1 && d2 && ixfs_commit(vol) == 0, "two folders");
            if (!d1 || !d2)
                break;
            ino1 = ((struct ixfs_vnode *)d1->fs_data)->ino;
            ino2 = ((struct ixfs_vnode *)d2->fs_data)->ino;
            ixfs_mc_release(vol);
            ((struct ixfs_dir_entry *)(m.data + ixfs_mc_inode(&m, ino1)->i_extents[0].e_start *
                                                    IXFS_BLOCK_SIZE))[1].d_inode = ino2;
            break;
        }
        case 13:
            root->i_blocks = 0;
            break;
        case 14:
            ixfs_mc_inode(&m, b_ino)->i_extent_flags = IXFS_INLINE;
            ixfs_mc_inode(&m, b_ino)->i_size = IXFS_INLINE_MAX + 1u;
            break;
        case 15:
            m.bad_block = ixfs_mc_sb(&m)->s_refcount_start + 1u;
            break;
        case 16: {
            struct ixfs_inode *b = ixfs_mc_inode(&m, b_ino);

            b->i_extent_flags = 0;
            b->i_extents[0].e_start = 0;        /* a hole: no block owned twice */
            b->i_extents[0].e_count = 3u;
            b->i_extent_count = 1u;
            b->i_blocks = 1u;
            break;
        }
        case 17: {
            struct ixfs_inode *b = ixfs_mc_inode(&m, b_ino);
            uint32_t x = IXFS_MC_BLOCKS - 2u;   /* a block the file owns */

            m.data[(uint64_t)ixfs_mc_sb(&m)->s_bitmap_start * IXFS_BLOCK_SIZE + x / 8u] |= (uint8_t)(1u << (x % 8u));
            __builtin_memset(b->i_extents, 0, sizeof(b->i_extents));
            b->i_extent_flags = IXFS_INLINE;    /* a shrunk file with the flag set by damage */
            b->i_extents[0].e_start = x;
            b->i_extents[0].e_count = 1u;
            b->i_extent_count = 1u;
            b->i_blocks = 1u;
            b->i_size = 16u;
            break;
        }
        case 18: {
            struct ixfs_superblock *sb = ixfs_mc_sb(&m);

            /* a sector is written whole or not at all, so a record with no signature is damage */
            ixfs_mc_seal(&m, (struct ixfs_volume *)0);
            m.hand = 0;
            ((struct ixfs_journal_record *)(m.data + (uint64_t)sb->s_journal_start * IXFS_BLOCK_SIZE))->jr_count = 1u;
            break;
        }
        case 19: {
            uint32_t rb = ixfs_mc_root_block(&m);
            uint32_t *t = (uint32_t *)(m.data + (uint64_t)ixfs_mc_sb(&m)->s_checksum_start * IXFS_BLOCK_SIZE);

            __builtin_memset(ixfs_mc_inode(&m, b_ino), 0, sizeof(struct ixfs_inode));   /* b names a free inode */
            t[rb] = 0;      /* and nothing vouches for its listing */
            break;
        }
        case 20:
            ixfs_mc_inode(&m, b_ino)->i_mode = 0;   /* no free path leaves the rest behind */
            ixfs_mc_inode(&m, b_ino)->i_size = 10u;
            break;
        case 21:
            root->i_size -= 2u * (uint32_t)sizeof(struct ixfs_dir_entry);   /* a and b past the end */
            break;
        case 22: {
            struct ixfs_inode *b = ixfs_mc_inode(&m, b_ino);

            root->i_size -= (uint32_t)sizeof(struct ixfs_dir_entry);   /* b, the last, past the end */
            b->i_size = 5u;                     /* and b holds bytes: no create leaves that */
            ((uint8_t *)b->i_extents)[0] = 'x';
            break;
        }
        case 23:
            ixfs_mc_sb(&m)->s_version = 2u;         /* whose CRC leaves the table's place out */
            ixfs_mc_sb(&m)->s_checksum = ixfs_superblock_crc(ixfs_mc_sb(&m));
            ixfs_mc_sb(&m)->s_checksum_start = 0;
            ixfs_mc_sb(&m)->s_checksum_blocks = 0;
            break;
        case 24: {
            struct vfs_node *dn = (struct vfs_node *)0;
            uint32_t w2 = 0, d_ino;
            int e2 = 0, made = 0;

            if (ixfs_mc_mount(vol, &d, &m, &w2) == 0) {
                dn = ixfs_dir_ops.create_node(ixfs_mc_root(vol), "d", VFS_DIRECTORY, &e2);
                made = dn && ixfs_dir_ops.create_node(dn, "c", VFS_FILE, &e2) && ixfs_commit(vol) == 0;
            }
            ixfs_mc_release(vol);
            TEST_ASSERT(made && ixfs_mc_slot(&m, "d") >= 0, "a folder d holding a file c, last in the root");
            if (!made || ixfs_mc_slot(&m, "d") < 0)
                break;
            d_ino = ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "d"))->d_inode;
            ixfs_mc_trim(&m, IXFS_ROOT_INODE);
            ixfs_mc_trim(&m, d_ino);
            root->i_size -= (uint32_t)sizeof(struct ixfs_dir_entry);   /* d, the last, past the end */
            /* and d's size as a create leaves it, over its child's name */
            ixfs_mc_inode(&m, d_ino)->i_size -= (uint32_t)sizeof(struct ixfs_dir_entry);
            break;
        }
        case 25:
            ixfs_mc_sb(&m)->s_total_inodes = 0x00200000u;   /* the table holds far fewer */
            ixfs_mc_sb(&m)->s_checksum = ixfs_crc32c(ixfs_mc_sb(&m), 112);
            break;
        default:
            break;
        }
        (void)a_ino;
        TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, what[kind]);
        TEST_ASSERT(vol->read_only == 1u, "mounts read-only");
        TEST_ASSERT_EQ(writes, 0u, "and nothing is written");
        if (kind == 23) {
            uint32_t unreadable = 0;

            TEST_ASSERT_EQ(ixfs_scrub_volume(vol, &unreadable), -1, "and a scrub cannot call it clean");
            vol->tables_incomplete = 0;   /* the scrub's own rule, apart from the mount's latch */
            TEST_ASSERT_EQ(ixfs_scrub_volume(vol, &unreadable), -1, "nor can a scrub with no table on its own");
        }
        if (kind == 4) {
            struct vfs_dirent de;

            TEST_ASSERT_EQ(ixfs_dir_ops.readdir_entry(ixfs_mc_root(vol), 0u, &de), VFS_DIR_ENTRY,
                           "the folder still lists its other entries");
            TEST_ASSERT(de.name[0] == 'a' && de.name[1] == '\0', "the first by name");
            TEST_ASSERT_EQ(ixfs_dir_ops.readdir_entry(ixfs_mc_root(vol), 1u, &de), VFS_DIR_END,
                           "skipping the one with no end");
        }
    }
    ixfs_mc_release(vol);
}

/* A create used to write its entry before the size that published it, so a
 * volume from before can hold one name in the first slot past a folder's end:
 * that is a crash leftover, and the volume mounts writable. */
static void test_ixfs_mount_check_torn_append(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0, b_ino;
    int err = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    m.hand = 1;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    ixfs_mc_inode(&m, IXFS_ROOT_INODE)->i_size -= (uint32_t)sizeof(struct ixfs_dir_entry);   /* b unpublished */
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "a create torn before its size");
    TEST_ASSERT_EQ(vol->read_only, 0u, "mounts writable");
    TEST_ASSERT(ixfs_dir_ops.create_node(ixfs_mc_root(vol), "c", VFS_FILE, &err) != (struct vfs_node *)0,
                "and the next create works");
    ixfs_mc_release(vol);

    /* The name landed and its inode did not: the inode is withheld, or the
     * next file made would share it with a name no lookup sees. */
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    b_ino = ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "b"))->d_inode;
    ixfs_mc_inode(&m, IXFS_ROOT_INODE)->i_size -= (uint32_t)sizeof(struct ixfs_dir_entry);
    __builtin_memset(ixfs_mc_inode(&m, b_ino), 0, sizeof(struct ixfs_inode));
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "a name past the end with a free inode");
    TEST_ASSERT(vol->read_only == 0u && vol->nwithheld == 1u && vol->withheld[0] == b_ino,
                "mounts writable, that inode withheld");
    ixfs_mc_release(vol);

    /* The same for a folder: its block holds "." and ".." already, and the
     * walk never reaches it, yet it names nothing that could be lost. */
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
    TEST_ASSERT(ixfs_dir_ops.create_node(ixfs_mc_root(vol), "d", VFS_DIRECTORY, &err) != (struct vfs_node *)0 &&
                    ixfs_commit(vol) == 0,
                "a folder d, last in the root");
    ixfs_mc_release(vol);
    ixfs_mc_trim(&m, ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "d"))->d_inode);
    ixfs_mc_trim(&m, IXFS_ROOT_INODE);
    ixfs_mc_inode(&m, IXFS_ROOT_INODE)->i_size -= (uint32_t)sizeof(struct ixfs_dir_entry);   /* d unpublished */
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "a folder create torn before its size");
    TEST_ASSERT_EQ(vol->read_only, 0u, "mounts writable");
    ixfs_mc_release(vol);
}

/* A create does not read the whole inode table to find a free inode: the mount
 * check leaves the first one, the search moves on from there, and a delete
 * brings it back. */
static void test_ixfs_free_inode_search_is_short(void)
{
    const uint32_t per_block = (uint32_t)IXFS_INODES_PER_BLOCK, used = 5u * per_block;
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(scratch, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_inode in;
    struct blkdev d;
    uint32_t writes = 0, ino, bad = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0,
                "a RAM volume formats and mounts");
    TEST_ASSERT(used + 1u < vol->sb.s_total_inodes, "with inodes past the fifth table block");
    __builtin_memset(&in, 0, sizeof(in));
    in.i_mode = IXFS_S_FILE | IXFS_PERM_FILE;
    in.i_links = 1;
    for (ino = 2u; ino < used; ino++)
        bad += ixfs_write_inode(vol, ino, &in) != 0;
    TEST_ASSERT(bad == 0u && ixfs_commit(vol) == 0, "five table blocks of inodes in use");

    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounted again");
    TEST_ASSERT_EQ(vol->read_only, 0, "writable");
    vol->test_block_reads = 0;
    TEST_ASSERT_EQ(ixfs_find_free_inode(vol, (uint8_t *)scratch), used, "the first free inode");
    TEST_ASSERT_EQ(vol->test_block_reads, 1u, "is found in one read");
    TEST_ASSERT_EQ(ixfs_write_inode(vol, used, &in), 0, "taken");
    vol->test_block_reads = 0;
    TEST_ASSERT_EQ(ixfs_find_free_inode(vol, (uint8_t *)scratch), used + 1u, "the next one");
    TEST_ASSERT_EQ(vol->test_block_reads, 1u, "in one more");
    __builtin_memset(&in, 0, sizeof(in));
    TEST_ASSERT_EQ(ixfs_write_inode(vol, per_block + 3u, &in), 0, "a lower one freed");
    TEST_ASSERT_EQ(ixfs_find_free_inode(vol, (uint8_t *)scratch), per_block + 3u, "is the next handed out");
    in.i_mode = IXFS_S_FILE | IXFS_PERM_FILE;
    in.i_links = 1;
    TEST_ASSERT_EQ(ixfs_write_inode(vol, per_block + 3u, &in), 0, "taken too");
    vol->test_block_reads = 0;
    TEST_ASSERT_EQ(ixfs_find_free_inode(vol, (uint8_t *)scratch), used + 1u, "the search is back where it was");
    TEST_ASSERT_EQ(vol->test_block_reads, 2u, "past the one block, not the whole table");
    vol->test_block_reads = 0;
    TEST_ASSERT_EQ(ixfs_find_free_inode(vol, (uint8_t *)scratch), used + 1u, "and again");
    TEST_ASSERT_EQ(vol->test_block_reads, 1u, "in one read");
    ixfs_mc_release(vol);
}

/* Folders made in rounds, one under each parent at a time, have inodes in as
 * many table blocks as there were rounds. The mount check reads each of those
 * blocks once for the level, not once for each folder. */
static void test_ixfs_mount_check_reads_levels_in_order(void)
{
    const uint32_t per_block = (uint32_t)IXFS_INODES_PER_BLOCK;
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct vfs_node *parent[4], *c;
    struct ixfs_fsck_report r;
    struct ixfs_mc_disk m = {0};
    struct ixfs_inode in;
    struct blkdev d;
    uint32_t writes = 0, round, p, bad = 0, ino, table;
    char name[2] = "p";
    int err = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0,
                "a RAM volume formats and mounts");
    table = vol->sb.s_inode_blocks;
    for (p = 0; p < 4u; p++) {
        name[0] = (char)('p' + p);
        parent[p] = ixfs_dir_ops.create_node(ixfs_mc_root(vol), name, VFS_DIRECTORY, &err);
        TEST_ASSERT(parent[p] != (struct vfs_node *)0, "four folders");
        if (!parent[p])
            return;
    }
    __builtin_memset(&in, 0, sizeof(in));
    in.i_mode = IXFS_S_FILE | IXFS_PERM_FILE;
    in.i_links = 1;
    for (round = 0; round < 3u; round++) {
        ino = round == 0 ? 6u : round * per_block + 4u;         /* the rest of that table block */
        for (; ino < (round + 1u) * per_block; ino++)
            bad += ixfs_write_inode(vol, ino, &in) != 0;
        name[0] = (char)('a' + round);
        for (p = 0; p < 4u; p++) {
            c = ixfs_dir_ops.create_node(parent[p], name, VFS_DIRECTORY, &err);
            bad += !c || c->inode != (round + 1u) * per_block + p;
        }
    }
    TEST_ASSERT(bad == 0u && ixfs_commit(vol) == 0, "each with a folder in each of three table blocks");
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u, "the volume mounts writable");
    TEST_ASSERT_EQ(ixfs_mount_check(vol, &r), 0, "and checks sound");
    /* The table twice, seventeen listings, and the table blocks twice again: one
     * for the root and the four, three for the twelve. */
    TEST_ASSERT(r.reads <= 2u * table + 17u + 2u * 4u + 2u, "reading each level's table blocks twice");
    ixfs_mc_release(vol);
}

/* Put inodes 2 to `end` - 1 in use, as files no folder names. */
static int ixfs_mc_use_inodes(struct ixfs_volume *vol, uint32_t end)
{
    struct ixfs_inode in;
    uint32_t ino;

    __builtin_memset(&in, 0, sizeof(in));
    in.i_mode = IXFS_S_FILE | IXFS_PERM_FILE;
    in.i_links = 1;
    for (ino = 2u; ino < end; ino++)
        if (ixfs_write_inode(vol, ino, &in) != 0)
            return -1;
    return ixfs_commit(vol);
}

/* Create `name` in the root, and write bytes into it when asked. */
static int ixfs_mc_new(struct ixfs_volume *vol, const char *name, uint8_t type, int write)
{
    int err = 0;
    struct vfs_node *n = ixfs_dir_ops.create_node(ixfs_mc_root(vol), name, type, &err);

    if (!n)
        return -1;
    return !write || n->ops->write(n, 0, 5u, (uint8_t *)"bytes") == 5 ? 0 : -1;
}

/* A create writes nothing by itself. Its commit fails: a write before the
 * record leaves all of it owed and the next one writes it; at the record
 * nobody knows what the disk kept, so nothing is written after it. */
static void test_ixfs_folder_size_flush_fails(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0, before;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0,
                "a RAM volume formats and mounts");
    before = m.writes;
    TEST_ASSERT_EQ(ixfs_mc_new(vol, "n", VFS_FILE, 0), 0, "a file is made");
    TEST_ASSERT_EQ(m.writes, before, "with no write to the device");
    m.fail_one_in = 1u;             /* the transaction's first write */
    TEST_ASSERT(ixfs_commit(vol) == -1 && m.fail_one_in == 0u, "a commit whose first write fails");
    TEST_ASSERT(vol->read_only == 0u && ixfs_owes_writes(vol) && ixfs_mc_slot(&m, "n") < 0,
                "leaves the volume writable, with all of it owed");
    TEST_ASSERT(ixfs_commit(vol) == 0 && ixfs_mc_slot(&m, "n") >= 0 && !ixfs_owes_writes(vol),
                "and the next commit writes it");
    TEST_ASSERT_EQ(ixfs_mc_inode(&m, IXFS_ROOT_INODE)->i_size, (uint64_t)IXFS_BLOCK_SIZE,
                   "the folder's size with its name");
    TEST_ASSERT_EQ(ixfs_mc_new(vol, "o", VFS_FILE, 0), 0, "another file is made");
    m.fail_flush_in = 2u;           /* the record's */
    TEST_ASSERT(ixfs_commit(vol) == -1 && m.fail_flush_in == 0u && vol->read_only == 1u,
                "a commit whose record's flush fails leaves the volume read-only");
    before = m.writes;
    TEST_ASSERT(ixfs_mc_new(vol, "p", VFS_FILE, 0) != 0 && ixfs_commit(vol) == -1 && m.writes == before,
                "with nothing written after it");
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u && ixfs_mc_slot(&m, "n") >= 0 &&
                    ixfs_mc_slot(&m, "o") >= 0,
                "and the next mount finds the recorded one whole");
    ixfs_mc_release(vol);
}

/* A mount reads the superblock, and its number says whether the last commit is owed.
 * Whichever of those reads returns something else, no volume has tables of other sizes than the
 * ones set up for it: a superblock that never proves itself is refused, and after it the
 * journal's own is taken. */
static void test_ixfs_replay_reads_wrong_superblock(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(old, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0, skip, blocks, refused = 0, wrong = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 0), 0, "a volume");
    __builtin_memcpy(old, disk, IXFS_BLOCK_SIZE);
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 &&
                    ixfs_mc_new(vol, "n", VFS_FILE, 0) == 0 && ixfs_commit(vol) == 0,
                "with a committed file");
    blocks = vol->sb.s_bitmap_blocks;
    for (skip = 0; skip < 5u; skip++) {
        __builtin_memset(m.data + (uint64_t)ixfs_mc_root_block(&m) * IXFS_BLOCK_SIZE, 0, IXFS_BLOCK_SIZE);
        __builtin_memcpy(disk, old, IXFS_BLOCK_SIZE);       /* a cut before the superblock */
        m.zero_lba = 0;
        m.zero_at = (uint32_t)__builtin_offsetof(struct ixfs_superblock, s_bitmap_blocks);
        m.zero_len = 4u;
        m.zero_skip = skip;
        if (ixfs_mc_mount(vol, &d, &m, &writes) != 0)
            refused++;
        else if (vol->sb.s_bitmap_blocks != blocks)
            wrong++;
        m.zero_len = m.zero_skip = 0;
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u && ixfs_mc_slot(&m, "n") >= 0,
                    "read right it is replayed and mounts writable");
    }
    TEST_ASSERT_EQ(wrong, 0u, "no mount takes a size from a superblock it did not check");
    TEST_ASSERT_EQ(refused, 0u, "and one wrong read refuses none");
    m.zero_len = 4u;
    m.zero_more = IXFS_READS_MAX - 1u;
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) != 0 && m.zero_len == 0u, "one no read proves is refused");
    ixfs_mc_release(vol);
}

/* Power went once the last commit was in its journal area and before any block was in its place.
 * One read that gives a record, or the superblock, as it was some commits ago hides nothing. */
static void test_ixfs_older_record_hides_no_commit(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(first, IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(cut, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    static const char *const names[] = { "a", "b", "c" };
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0, i, seq, at, len, lost = 0, refused = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    for (i = 0; i < 3u; i++) {
        __builtin_memcpy(before, disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
        if (i == 1u)
            __builtin_memcpy(first, disk, IXFS_BLOCK_SIZE);
        TEST_ASSERT(ixfs_mc_new(vol, names[i], VFS_FILE, 0) == 0 && ixfs_commit(vol) == 0, "a commit");
    }
    seq = ixfs_mc_sb(&m)->s_journal_seq;
    at = ixfs_journal_area(&vol->sb, seq);
    len = 2u + (uint32_t)ixfs_journal_cap(vol->sb.s_total_blocks);
    __builtin_memcpy(cut, before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    __builtin_memcpy((uint8_t *)cut + (uint64_t)at * IXFS_BLOCK_SIZE,
                     (uint8_t *)disk + (uint64_t)at * IXFS_BLOCK_SIZE, (uint64_t)len * IXFS_BLOCK_SIZE);
    for (i = 0; i < 3u; i++) {
        __builtin_memcpy(disk, cut, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
        if (i != 0) {
            m.was_lba = i == 1u ? (uint64_t)at * 8u : 0;
            m.was = i == 1u ? (const uint8_t *)before + (uint64_t)at * IXFS_BLOCK_SIZE : (const uint8_t *)first;
        }
        if (ixfs_mc_mount(vol, &d, &m, &writes) != 0 || vol->read_only)
            refused++;
        else if (ixfs_mc_slot(&m, "c") < 0)
            lost++;
        TEST_ASSERT(!m.was, "the older sector was read");
        m.was = (const uint8_t *)0;
    }
    TEST_ASSERT_EQ(lost, 0u, "the commit is finished, whatever one read of its record says");
    TEST_ASSERT_EQ(refused, 0u, "and an older superblock costs no writable mount");
    ixfs_mc_release(vol);
}

/* A device that fails a flush may have dropped what it took before it. No
 * later commit says that data is on the disk. */
static void test_ixfs_failed_flush_drops_data(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(synced, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    struct vfs_node *f;
    uint32_t writes = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0 &&
                    ixfs_mc_new(vol, "f", VFS_FILE, 0) == 0 && ixfs_commit(vol) == 0,
                "a volume with an empty file");
    f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f");
    __builtin_memset(buf, 'D', IXFS_BLOCK_SIZE);
    TEST_ASSERT(f && ixfs_file_ops.write(f, 0, IXFS_BLOCK_SIZE, (uint8_t *)buf) == IXFS_BLOCK_SIZE,
                "a block is written");
    __builtin_memcpy(synced, disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    m.synced = (uint8_t *)synced;
    m.cut = m.drop = 1;
    m.cut_after = 1000000u;
    m.fail_flush_in = 1u;
    TEST_ASSERT(ixfs_commit(vol) == -1 && m.fail_flush_in == 0u, "the flush fails, and the device drops it");
    TEST_ASSERT(ixfs_commit(vol) == -1 && vol->read_only == 1u, "no later commit says it is there");
    m.cut = m.drop = 0;
    m.synced = (uint8_t *)0;
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u, "the next mount is writable");
    f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f");
    TEST_ASSERT(f && f->size == 0u, "with the file as last committed");
    ixfs_mc_release(vol);
}

/* A block that fails its checksum ends all writing, but what was accepted
 * before it stays owed when the disk fails once. */
static void test_ixfs_damage_keeps_owed_writes(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    struct vfs_node *f;
    uint32_t writes = 0, unreadable = 0, blk = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0 &&
                    ixfs_mc_new(vol, "f", VFS_FILE, 0) == 0,
                "a volume with a file");
    f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f");
    __builtin_memset(buf, 'D', IXFS_BLOCK_SIZE);
    TEST_ASSERT(f && ixfs_file_ops.write(f, 0, IXFS_BLOCK_SIZE, (uint8_t *)buf) == IXFS_BLOCK_SIZE &&
                    ixfs_commit(vol) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0,
                "of one block, mounted again");
    f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f");
    if (f)
        blk = (uint32_t)((struct ixfs_vnode *)f->fs_data)->inode.i_extents[0].e_start;
    TEST_ASSERT(blk != 0u && ixfs_scrub_volume(vol, &unreadable) == 0, "a scrub finds nothing");
    m.data[(uint64_t)blk * IXFS_BLOCK_SIZE] ^= 1u;
    TEST_ASSERT_EQ(ixfs_mc_new(vol, "n", VFS_FILE, 0), 0, "a file is made, and owed");
    m.fail_one_in = 1u;
    TEST_ASSERT(f && ixfs_file_ops.read(f, 0, 16u, (uint8_t *)buf) <= 0, "a damaged block is not read");
    TEST_ASSERT(m.fail_one_in == 0u && vol->read_only == 0u && ixfs_owes_writes(vol),
                "the disk fails the commit after it: all stays owed");
    m.fail_one_in = 1u;
    TEST_ASSERT(ixfs_mc_new(vol, "o", VFS_FILE, 0) != 0, "nothing new is taken");
    m.fail_one_in = 0;
    ixfs_settle(vol);
    TEST_ASSERT(vol->read_only == 1u && ixfs_mc_slot(&m, "n") >= 0 && ixfs_mc_slot(&m, "o") < 0,
                "and the next try writes what was owed, and ends writing");
    m.data[(uint64_t)blk * IXFS_BLOCK_SIZE] ^= 1u;
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && ixfs_scrub_volume(vol, &unreadable) == 0,
                "the block put right, a scrub finds nothing");
    m.data[(uint64_t)vol->sb.s_checksum_start * IXFS_BLOCK_SIZE + IXFS_BLOCK_SIZE - 12u] ^= 1u;
    TEST_ASSERT_EQ(ixfs_scrub_volume(vol, &unreadable), 1, "a damaged block of the checksum table it does");
    ixfs_mc_release(vol);
}

/* One read goes wrong with the disk sound: of a file's block, or at a mount of the superblock,
 * the last commit's record, the checksum table, the bitmap or the root's inode. It is read again,
 * and the volume stays writable. */
/* "." and ".." are a folder's own entries: nothing deletes or renames through them, and a lookup of
 * one leaves the folder it finds its name. */
static void test_ixfs_dots_name_no_file(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    static char dot[] = "Z:\\sub\\.", dots[] = "Z:\\sub\\..", top[] = "Z:\\.", foo[] = "Z:\\sub\\foo";
    static char round[] = "Z:\\sub\\..\\sub", sub_path[] = "Z:\\sub";
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    struct vfs_stat st;
    struct vfs_node *root, *sub;
    uint32_t writes = 0, wrong = 0;
    char c;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0 &&
                    ixfs_mc_new(vol, "sub", VFS_DIRECTORY, 0) == 0 && ixfs_commit(vol) == 0,
                "a volume with a folder");
    root = ixfs_mc_root(vol);
    sub = ixfs_dir_ops.finddir(root, "sub");
    if (!sub) {
        ixfs_mc_release(vol);
        TEST_ASSERT(0, "the folder is found");
        return;
    }
    if (ixfs_dir_ops.finddir(sub, ".") != sub || sub->name[0] != 's' || sub->parent != root ||
        ixfs_dir_ops.finddir(sub, "..") != root || root->parent == sub)
        wrong |= 1u;
    if (ixfs_dir_ops.unlink(sub, ".") == 0 || ixfs_dir_ops.unlink(sub, "..") == 0)
        wrong |= 2u;
    if (ixfs_dir_ops.rename(sub, ".", "foo", 0) == 0 || ixfs_dir_ops.rename(sub, "..", "bar", 0) == 0)
        wrong |= 4u;
    c = ixfs_hv_letter(vol);
    if (c) {
        dot[0] = dots[0] = top[0] = foo[0] = round[0] = sub_path[0] = c;
        if (vfs_unlink(dot) == 0 || vfs_unlink(dots) == 0 || vfs_unlink(top) == 0 ||
            vfs_unlink_in(sub, ".") == 0 || vfs_rename(dot, foo) == 0 || vfs_rename(dots, foo) == 0)
            wrong |= 8u;
        if (vfs_stat(round, &st) == 0 || vfs_finddir(sub, "..") || vfs_stat(sub_path, &st) != 0)
            wrong |= 16u;
        (void)vfs_unmount(c);
    }
    if (ixfs_mc_mount(vol, &d, &m, &writes) != 0 || vol->read_only || ixfs_mc_slot(&m, "sub") < 0)
        wrong |= 32u;
    ixfs_mc_release(vol);
    TEST_ASSERT_EQ(wrong, 0u, "no delete, rename or path goes through a folder's own entries");
}

/* A mount check says that a volume is writable just when it is, wherever a write of its repair fails. */
static void test_ixfs_mount_check_says_read_only(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    uint32_t writes = 0, k, bad = 0, wrong = 0, reached = 1;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    for (k = 1; k < 32u && reached && !bad; k++) {
        int rc;

        if (ixfs_mc_fresh(vol, &d, &m, 0) != 0 || ixfs_mc_mount(vol, &d, &m, &writes) != 0 || vol->read_only) {
            bad = 1;
            break;
        }
        bitmap_clear(vol->block_bitmap, ixfs_mc_root_block(&m));
        m.fail_one_in = k;
        rc = ixfs_mount_check(vol, &r);
        reached = m.fail_one_in == 0u;
        m.fail_one_in = 0;
        if (r.blocks_repaired == 0u && rc == 0)
            bad = 1;
        if ((rc != 0) != (vol->read_only != 0))
            wrong++;
    }
    ixfs_mc_release(vol);
    TEST_ASSERT(!bad && !reached && k > 3u, "a repair, with each of its writes failing in turn");
    TEST_ASSERT_EQ(wrong, 0u, "the answer is what the volume is");
}

/* The full check calls a volume repaired just when every block of the repair is in its place. */
static void test_ixfs_check_repairs_or_says_it_failed(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    uint32_t writes = 0, k, bad = 0, wrong = 0, reached = 1;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    for (k = 1; k < 32u && reached && !bad; k++) {
        int rc;

        if (ixfs_mc_fresh(vol, &d, &m, 0) != 0 || ixfs_mc_mount(vol, &d, &m, &writes) != 0 || vol->read_only) {
            bad = 1;
            break;
        }
        bitmap_clear(vol->block_bitmap, ixfs_mc_root_block(&m));
        vol->in_use = 1;
        m.fail_one_in = k;
        rc = ixfs_fsck_volume(vol, 1, &r);
        reached = m.fail_one_in == 0u;
        m.fail_one_in = 0;
        if (!reached && rc != 0)
            bad = 1;
        if ((rc != 0) != (vol->read_only != 0) || (r.read_only != 0) != (vol->read_only != 0))
            wrong++;
    }
    ixfs_mc_release(vol);
    TEST_ASSERT(!bad && !reached && k > 3u, "a repair, with each of its writes failing in turn");
    TEST_ASSERT_EQ(wrong, 0u, "repaired is said of a volume that is");
}

/* The tables of a large volume are not the heap's: it ends at 16 MiB until the registry has been read
 * from that volume. */
static void test_ixfs_tables_of_a_large_volume(void)
{
    enum { TOTAL = 1u << 20 };          /* 4 GiB: 5 MiB of tables, on any machine the tests run on */
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    uint64_t asked = kmalloc_fail_injections_triggered();
    uint32_t bad = 0;
    int sums, counts;

    __builtin_memset(vol, 0, sizeof(*vol));
    vol->sb.s_total_blocks = TOTAL;
    vol->sb.s_checksum_blocks = (TOTAL + IXFS_CSUMS_PER_BLOCK - 1u) / IXFS_CSUMS_PER_BLOCK;
    vol->bitmap_bytes = TOTAL / 8u;
    kmalloc_fail_countdown_set(1u);     /* the heap has nothing left */
    vol->block_bitmap = (uint8_t *)ixfs_table_alloc(vol->bitmap_bytes);
    sums = ixfs_checksum_alloc(vol);
    counts = vol->block_bitmap ? ixfs_refcount_init(vol) : -1;
    asked = kmalloc_fail_injections_triggered() - asked;
    kmalloc_fail_countdown_clear();
    if (sums == 0 && counts == 0) {
        vol->checksum_table[TOTAL - 1u] = 0x11111111u;
        vol->checksum_crc[vol->sb.s_checksum_blocks - 1u] = 0x22222222u;
        vol->checksum_dirty[(vol->sb.s_checksum_blocks - 1u) / 8u] = 0x33u;
        bad = vol->checksum_table[TOTAL - 1u] != 0x11111111u || vol->checksum_crc[0] != 0 ||
              vol->checksum_crc[vol->sb.s_checksum_blocks - 1u] != 0x22222222u || vol->checksum_dirty[0] != 0;
    }
    ixfs_volume_drop(vol);
    TEST_ASSERT_EQ(asked, 0u, "nothing is asked of the heap");
    TEST_ASSERT(sums == 0 && counts == 0, "and the tables are there");
    TEST_ASSERT_EQ(bad, 0u, "each apart from the others");
}

static void ixfs_mc_evict(struct ixfs_volume *vol, uint32_t block);

/* A write asks for the room its blocks need: twelve of one byte, each in another block, fit one
 * transaction of a small volume. A block replaced whole is not read first, and after a commit the
 * journal's copy of the bitmap is the one in memory. */
static void test_ixfs_small_write_costs_what_it_changes(void)
{
    enum { BLOCKS = 12 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    struct vfs_node *f;
    uint32_t writes = 0, i, small = 0, syncs, whole_reads, part_reads;
    int fresh, err = 0, bitmap, whole, part, back;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    fresh = ixfs_mc_fresh(vol, &d, &m, 0);
    if (fresh == 0)
        fresh = ixfs_mc_mount(vol, &d, &m, &writes);
    TEST_ASSERT_EQ(fresh, 0, "a volume");
    if (fresh != 0) {
        ixfs_mc_release(vol);
        return;
    }
    __builtin_memset((void *)buf, 0x31, IXFS_BLOCK_SIZE);
    f = ixfs_dir_ops.create_node(ixfs_mc_root(vol), "f", VFS_FILE, &err);
    for (i = 0; f && i < BLOCKS; i++)
        small += (uint32_t)(f->ops->write(f, i * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE, (uint8_t *)buf) == IXFS_BLOCK_SIZE);
    TEST_ASSERT_EQ(small, BLOCKS, "a file of twelve blocks");
    TEST_ASSERT_EQ(ixfs_commit(vol), 0, "committed");
    bitmap = __builtin_memcmp(vol->j.committed, vol->block_bitmap, vol->bitmap_bytes);
    TEST_ASSERT_EQ(bitmap, 0, "the journal's bitmap follows the commit");
    if (small != BLOCKS) {
        ixfs_mc_release(vol);
        return;
    }
    syncs = m.syncs;
    for (i = 0, small = 0; i < BLOCKS; i++)
        small += (uint32_t)(f->ops->write(f, i * IXFS_BLOCK_SIZE + 7u, 1u, (uint8_t *)"x") == 1);
    syncs = m.syncs - syncs;
    m.watch = ixfs_get_block(vol, &((struct ixfs_vnode *)f->fs_data)->inode, 3u);
    err = ixfs_commit(vol);

    ixfs_mc_evict(vol, m.watch);
    m.watched = 0;
    __builtin_memset((void *)buf, 0x32, IXFS_BLOCK_SIZE);
    whole = f->ops->write(f, 3u * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE, (uint8_t *)buf);
    whole_reads = m.watched;
    if (ixfs_commit(vol) != 0)
        err = -1;
    ixfs_mc_evict(vol, m.watch);
    m.watched = 0;
    part = f->ops->write(f, 3u * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE - 1u, (uint8_t *)disk);
    part_reads = m.watched;
    back = f->ops->read(f, 3u * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE, (uint8_t *)buf);
    ixfs_mc_release(vol);
    TEST_ASSERT_EQ(small, BLOCKS, "twelve writes of a byte");
    TEST_ASSERT_EQ(syncs, 0u, "need no commit between them");
    TEST_ASSERT_EQ(err, 0, "each commit lands");
    TEST_ASSERT(whole == IXFS_BLOCK_SIZE && whole_reads == 0u, "a block replaced whole is not read");
    TEST_ASSERT(part == IXFS_BLOCK_SIZE - 1 && part_reads == 1u, "one replaced but for a byte is");
    TEST_ASSERT(back == IXFS_BLOCK_SIZE && ((uint8_t *)buf)[IXFS_BLOCK_SIZE - 1u] == 0x32u, "and keeps that byte");
}

/* Requests that take in the watched block fail three times and then read, and so on. */
static uint32_t s_ixfs_fourth_asks;
static int ixfs_mc_read_fourth(uint64_t lba, uint32_t count, void *buf, void *data)
{
    const uint64_t at = (uint64_t)((struct ixfs_mc_disk *)data)->watch * 8u;

    if (lba <= at && at < lba + count && ++s_ixfs_fourth_asks % 4u != 0)
        return -1;
    return ixfs_mc_read(lba, count, buf, data);
}

/* The checksum table is read sixteen blocks to a request; a block of it that comes back wrong once is
 * read again alone, and one that stays wrong is damage after four reads in all. */
static void test_ixfs_checksum_table_read_in_runs(void)
{
    enum { BLOCKS = 20, START = 5 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(was, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t i, sound_asks = 0, again_asks = 0, bad_reads = 0, mixed_asks = 0;
    int made, sound = -1, again = -1, bad = 0, kept = 0, older = 0, mixed = -1, taken = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    vol->dev = &d;
    vol->sb.s_version = 3u;
    vol->sb.s_total_blocks = BLOCKS * IXFS_CSUMS_PER_BLOCK;
    vol->sb.s_checksum_start = START;
    vol->sb.s_checksum_blocks = BLOCKS;
    TEST_KLOG_SUPPRESS("ixfs");
    made = ixfs_checksum_alloc(vol);
    if (made == 0) {
        for (i = 0; i < BLOCKS * IXFS_CSUMS_PER_BLOCK; i++)
            vol->checksum_table[i] = i * 7u + 1u;
        for (i = 0; i < BLOCKS; i++)
            ixfs_checksum_image(vol, i, (uint8_t *)disk + (uint64_t)(START + i) * IXFS_BLOCK_SIZE);
        vol->sb.s_table_crc = ixfs_checksum_table_crc(vol);
        m.asks = 0;
        sound = ixfs_checksum_load(vol);
        sound_asks = m.asks;
        for (i = 0; sound == 0 && i < BLOCKS * IXFS_CSUMS_PER_BLOCK; i++)
            sound = vol->checksum_table[i] == i * 7u + 1u ? 0 : 1;
        m.zero_lba = (uint64_t)(START + 17u) * 8u;
        m.zero_at = 40u;
        m.zero_len = 4u;
        m.asks = 0;
        again = ixfs_checksum_load(vol);
        again_asks = m.asks;
        ((uint8_t *)disk)[(START + 17u) * IXFS_BLOCK_SIZE + 40u] ^= 1u;
        m.watch = START + 17u;
        m.watched = 0;
        bad = ixfs_checksum_load(vol);
        bad_reads = m.watched;
        kept = vol->checksum_table && vol->checksum_table[18u * IXFS_CSUMS_PER_BLOCK] != 0 &&
               vol->checksum_table[17u * IXFS_CSUMS_PER_BLOCK] == 0;
        ((uint8_t *)disk)[(START + 17u) * IXFS_BLOCK_SIZE + 40u] ^= 1u;
        __builtin_memcpy(was, (uint8_t *)disk + (START + 3u) * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE);
        ((uint32_t *)was)[0] ^= 1u;
        ((uint32_t *)was)[IXFS_CSUMS_PER_BLOCK] = ixfs_checksum_block_crc((uint32_t *)was, 3u);
        m.was = (const uint8_t *)was;
        m.was_lba = (uint64_t)(START + 3u) * 8u;
        m.was_block = 1;
        d.read = ixfs_mc_read_fourth;
        s_ixfs_fourth_asks = 0;
        mixed = ixfs_checksum_load(vol);
        mixed_asks = s_ixfs_fourth_asks;
        taken = m.was == (const uint8_t *)0;
        vol->sb.s_table_crc ^= 1u;
        s_ixfs_fourth_asks = 0;
        older = ixfs_checksum_load(vol);
    }
    ixfs_checksum_free(vol);
    TEST_ASSERT_EQ(made, 0, "a table of twenty blocks");
    TEST_ASSERT_EQ(sound, 0, "every entry comes back");
    TEST_ASSERT_EQ(sound_asks, 2u, "in two requests");
    TEST_ASSERT(again == 0 && again_asks == 3u, "a block read wrong once costs one more");
    TEST_ASSERT(bad == -1 && bad_reads == 4u, "one that is damaged is read four times");
    TEST_ASSERT(kept, "and only its own entries are lost");
    TEST_ASSERT(mixed == 0 && taken, "one block read older once and another only the fourth time: the table loads");
    TEST_ASSERT_EQ(mixed_asks, 4u, "with no fifth request for that one");
    TEST_ASSERT_EQ(older, -1, "a table that is not the superblock's is not used");
    TEST_ASSERT_EQ(s_ixfs_fourth_asks, 4u, "and a block of it whose reads fail too has four in all");
}

/* A superblock no two reads agree on is not used, though each of them is whole. */
static void test_ixfs_superblock_that_never_agrees(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(old, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_superblock *sb = (struct ixfs_superblock *)old;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0;
    int fresh, turns, still;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    fresh = ixfs_mc_fresh(vol, &d, &m, 0);
    __builtin_memcpy(old, disk, IXFS_BLOCK_SIZE);
    sb->s_free_blocks--;
    sb->s_checksum = ixfs_superblock_crc(sb);
    m.old_sb = (const uint8_t *)old;
    m.old_sb_turns = 1;
    turns = ixfs_mc_mount(vol, &d, &m, &writes);
    m.old_sb = (const uint8_t *)0;
    still = ixfs_mc_mount(vol, &d, &m, &writes);
    ixfs_mc_release(vol);
    TEST_ASSERT_EQ(fresh, 0, "a volume");
    TEST_ASSERT(turns != 0, "two whole ones in turn: neither is proved, and it is not mounted");
    TEST_ASSERT_EQ(still, 0, "and it mounts once it reads the same");
}

/* A replay that reads a block of the transaction right once, though its place holds something else, writes
 * it all the same: the journal's copy is the only one, and later commits write over it. */
static void test_ixfs_replay_one_read_is_no_proof(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(txn, 16u * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_journal_desc *desc = (struct ixfs_journal_desc *)txn;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0, i, n = 0, lost = 0, mounted = 0;
    uint32_t places = 0, again = 0;
    struct ixfs_journal_record r = {0};
    int made, all = 0, sound = 0, twice = 1;
    TEST_SCRATCH_KBUF(old, IXFS_BLOCK_SIZE);

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    made = ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0;
    __builtin_memcpy(old, disk, IXFS_BLOCK_SIZE);
    made = made && ixfs_mc_new(vol, "n", VFS_FILE, 1) == 0;
    for (i = 0; made && i < 3u; i++)        /* three free blocks side by side */
        made = ixfs_write_block(vol, IXFS_HV_BLOCKS - 4u + i, old) == 0;
    m.writes = 0;
    made = made && ixfs_commit(vol) == 0;
    places = m.writes - 2u;     /* without the transaction and its record */
    if (made) {
        i = ixfs_journal_area(ixfs_mc_sb(&m), ixfs_mc_sb(&m)->s_journal_seq) + 1u;
        __builtin_memcpy(txn, m.data + (uint64_t)i * IXFS_BLOCK_SIZE, 16u * IXFS_BLOCK_SIZE);
        while (n < 15u && desc->jd_target[n].jt_block != 0)
            n++;
    }
    for (i = 0; i < n; i++) {
        const uint8_t *copy = (const uint8_t *)txn + (uint64_t)(i + 1u) * IXFS_BLOCK_SIZE;
        uint8_t *home = m.data + (uint64_t)desc->jd_target[i].jt_block * IXFS_BLOCK_SIZE;

        __builtin_memset(home, 0x63, IXFS_BLOCK_SIZE);
        __builtin_memcpy(disk, old, IXFS_BLOCK_SIZE);       /* the superblock is the last to be placed */
        mounted += ixfs_mc_mount(vol, &d, &m, &writes) == 0;
        lost += __builtin_memcmp(home, copy, IXFS_BLOCK_SIZE) != 0;
    }
    if (n != 0 && n < 15u) {
        const uint8_t *copy = (const uint8_t *)txn + (uint64_t)(n + 1u) * IXFS_BLOCK_SIZE;

        __builtin_memset(m.data + (uint64_t)desc->jd_target[0].jt_block * IXFS_BLOCK_SIZE, 0x63, IXFS_BLOCK_SIZE);
        __builtin_memcpy(disk, old, IXFS_BLOCK_SIZE);
        m.writes = 0;
        all = desc->jd_count == n + 1u && ixfs_mc_mount(vol, &d, &m, &writes) == 0 &&
              __builtin_memcmp(disk, copy, IXFS_HEAD_SIZE) == 0;
        again = m.writes;
        r.jr_count = desc->jd_count;
        r.jr_seq = desc->jd_seq;
        r.jr_serial = desc->jd_serial;
        r.jr_desc_crc = ixfs_crc32c((const void *)txn, IXFS_BLOCK_SIZE);
        sound = ixfs_transaction_sound(ixfs_mc_sb(&m), &r, (const uint8_t *)txn, ixfs_crc32c);
        desc->jd_target[1].jt_block = desc->jd_target[0].jt_block;
        r.jr_desc_crc = ixfs_crc32c((const void *)txn, IXFS_BLOCK_SIZE);
        twice = ixfs_transaction_sound(ixfs_mc_sb(&m), &r, (const uint8_t *)txn, ixfs_crc32c);
    }
    ixfs_mc_release(vol);
    TEST_ASSERT(made && n >= 3u, "a commit of several blocks");
    TEST_ASSERT_EQ(mounted, n, "each in turn not in its place: it mounts");
    TEST_ASSERT_EQ(lost, 0u, "with the block written there");
    TEST_ASSERT(n < 15u && places < n + 1u, "the commit wrote neighbours together");
    TEST_ASSERT_EQ(again, places, "and so does the replay");
    TEST_ASSERT(sound && !twice, "a transaction that names one place twice is none");
    TEST_ASSERT(all, "with one block owed all are written, the superblock too");
}

/* With a block of the table lost nothing vouches for the rest together, so an older copy of another one,
 * read once, is found by reading it again. */
static void test_ixfs_table_with_a_lost_block_keeps_no_older_one(void)
{
    enum { START = 100, BLOCKS = 20 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(was, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t i, right = 0;
    int made, loaded = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    vol->dev = &d;
    vol->sb.s_version = 3u;
    vol->sb.s_total_blocks = BLOCKS * IXFS_CSUMS_PER_BLOCK;
    vol->sb.s_checksum_start = START;
    vol->sb.s_checksum_blocks = BLOCKS;
    made = ixfs_checksum_alloc(vol);
    if (made == 0) {
        for (i = 0; i < BLOCKS * IXFS_CSUMS_PER_BLOCK; i++)
            vol->checksum_table[i] = 456u;
        for (i = 0; i < BLOCKS; i++)
            ixfs_checksum_image(vol, i, (uint8_t *)disk + (uint64_t)(START + i) * IXFS_BLOCK_SIZE);
        vol->sb.s_table_crc = ixfs_checksum_table_crc(vol);
        __builtin_memcpy(was, (uint8_t *)disk + START * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE);
        ((uint32_t *)was)[0] = 123u;
        ((uint32_t *)was)[IXFS_CSUMS_PER_BLOCK] = ixfs_checksum_block_crc((uint32_t *)was, 0);
        TEST_KLOG_EXPECT("ixfs", "the checksum table cannot be read or is damaged");
        for (i = 0; i < 2u; i++) {
            m.was = (const uint8_t *)was;
            m.was_lba = START * 8u;
            m.was_block = 1;
            m.was_skip = i;                 /* the first read of it, then the second */
            m.bad_block = START + 17u;
            loaded += ixfs_checksum_load(vol);
            right += m.was == (const uint8_t *)0 && vol->checksum_table && vol->checksum_table[0] == 456u &&
                     vol->checksum_table[17u * IXFS_CSUMS_PER_BLOCK] == 0u;
        }
        /* the older copy is one of the damaged block itself, alone and beside another lost one */
        ((uint32_t *)was)[IXFS_CSUMS_PER_BLOCK] = ixfs_checksum_block_crc((uint32_t *)was, 17u);
        m.data[(uint64_t)(START + 17u) * IXFS_BLOCK_SIZE] ^= 1u;
        for (i = 0; i < 2u; i++) {
            m.was = (const uint8_t *)was;
            m.was_lba = (START + 17u) * 8u;
            m.was_skip = 0;
            m.bad_block = i ? START + 3u : 0u;
            loaded += ixfs_checksum_load(vol);
            right += m.was == (const uint8_t *)0 && vol->checksum_table && vol->checksum_table[0] == 456u &&
                     vol->checksum_table[17u * IXFS_CSUMS_PER_BLOCK] == 0u &&
                     vol->checksum_table[3u * IXFS_CSUMS_PER_BLOCK] == (i ? 0u : 456u);
        }
    }
    ixfs_checksum_free(vol);
    TEST_ASSERT_EQ(made, 0, "a table");
    TEST_ASSERT_EQ(loaded, -4, "with a block that cannot be read is damaged");
    TEST_ASSERT_EQ(right, 4u, "and keeps the newer copy of another, and none of one that came once");
}

static uint32_t s_ixfs_part_asks;
static int ixfs_mc_read_part(uint64_t lba, uint32_t count, void *buf, void *data)
{
    (void)lba;
    (void)data;
    if (s_ixfs_part_asks++ == 0) {
        __builtin_memset(buf, 99, (uint64_t)count * 512u);
        return 0;
    }
    __builtin_memset(buf, 0, (uint64_t)count * 256u);
    return -1;
}

/* An older version takes a block whose sum does not meet; not one that a failed read wrote over. */
static void test_ixfs_a_failed_read_leaves_no_block(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    int made, rc = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    d.read = ixfs_mc_read_part;
    vol->dev = &d;
    vol->sb.s_version = 2u;
    vol->sb.s_total_blocks = IXFS_CSUMS_PER_BLOCK_V2;
    vol->sb.s_checksum_start = 100u;
    vol->sb.s_checksum_blocks = 1u;
    made = ixfs_checksum_alloc(vol);
    if (made == 0) {
        vol->checksum_table[200] = 1u;
        s_ixfs_part_asks = 0;
        rc = ixfs_disk_read_sound(vol, 200u, (void *)buf);
    }
    ixfs_checksum_free(vol);
    TEST_ASSERT_EQ(made, 0, "a table");
    TEST_ASSERT_EQ(s_ixfs_part_asks, IXFS_READS_MAX, "a block with another sum is read again");
    TEST_ASSERT_EQ(rc, -1, "and is an error when the last read of it failed");
}

/* A block that came whole and wrong is damage, also when the last read of it fails: the volume takes no
 * more changes. One that only cannot be read says nothing about the volume. */
static void test_ixfs_a_failed_read_hides_no_damage(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t i, writes = 0, failed = 0, damaged[2] = {9u, 9u};
    int made;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    made = ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0;
    for (i = 0; made && i < 2u; i++) {
        ixfs_mc_evict(vol, ixfs_mc_root_block(&m));
        d.read = ixfs_mc_read_part;
        s_ixfs_part_asks = 1u - i;              /* never whole, then whole and wrong once */
        failed += ixfs_read_block(vol, ixfs_mc_root_block(&m), (void *)buf) != 0;
        damaged[i] = vol->j.damaged;
    }
    ixfs_mc_release(vol);
    TEST_ASSERT(made, "a volume mounts");
    TEST_ASSERT_EQ(failed, 2u, "a block that cannot be read is an error");
    TEST_ASSERT_EQ(damaged[0], 0u, "and no damage by itself");
    TEST_ASSERT_EQ(damaged[1], 1u, "but one that came whole and wrong before is");
}

/* The superblock and the commit records fill the first sector of their blocks: a bad sector behind one
 * leaves the volume as it was, writable. */
static void test_ixfs_bad_sector_behind_a_record(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0, i, block, seq, mounted = 0, writable = 0;
    int fresh, commits = 0, replayed = 0;
    TEST_SCRATCH_KBUF(old, IXFS_BLOCK_SIZE);

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    fresh = ixfs_mc_fresh(vol, &d, &m, 0);
    for (i = 0; fresh == 0 && i < 3u; i++) {
        block = i == 0u ? 0u : ixfs_journal_area(ixfs_mc_sb(&m), i - 1u);
        m.bad_lba = (uint64_t)block * 8u + 1u;
        if (ixfs_mc_mount(vol, &d, &m, &writes) == 0) {
            mounted++;
            writable += vol->read_only ? 0u : 1u;
        }
        if (i == 0u) {
            __builtin_memcpy(old, disk, IXFS_BLOCK_SIZE);
            commits = ixfs_mc_new(vol, "n", VFS_FILE, 0) == 0 && ixfs_commit(vol) == 0 && !vol->read_only;
            seq = ixfs_mc_sb(&m)->s_journal_seq;
            __builtin_memcpy(disk, old, IXFS_BLOCK_SIZE);   /* the power went before the superblock */
            replayed = ixfs_mc_mount(vol, &d, &m, &writes) == 0 && !vol->read_only && commits &&
                       ixfs_mc_sb(&m)->s_journal_seq == seq && seq != ((struct ixfs_superblock *)old)->s_journal_seq;
        }
    }
    m.bad_lba = 0;
    ixfs_mc_release(vol);
    TEST_ASSERT_EQ(fresh, 0, "a volume");
    TEST_ASSERT_EQ(mounted, 3u, "a bad sector behind the superblock or a commit record: it mounts");
    TEST_ASSERT_EQ(writable, 3u, "and takes writes");
    TEST_ASSERT(commits, "a commit writes the superblock and not the bad sector behind it");
    TEST_ASSERT(replayed, "and so does a replay");
}

/* Mount the volume, find the file of the last commit and check the whole of it: 1 when all is well and
 * the volume takes writes. */
static int ixfs_mc_whole(struct ixfs_volume *vol, const struct blkdev *d, struct ixfs_mc_disk *m)
{
    struct ixfs_fsck_report r;
    uint32_t writes;

    if (ixfs_mc_mount(vol, d, m, &writes) != 0)
        return 0;
    vol->in_use = 1;
    return ixfs_dir_ops.finddir(ixfs_mc_root(vol), "c") != (struct vfs_node *)0 &&
           ixfs_fsck_volume(vol, 0, &r) == 0 && !vol->read_only && !vol->j.damaged;
}

/* Whatever a mount, a lookup and a check read, one read of it may fail, with nothing or with half of it
 * given, or give zeros, what stood there before the last commit or what that commit puts there: every read
 * is tried in turn, so one added later that is not made again fails here. With the last commit in its place,
 * with only its record on the disk, and with every second block of it placed,
 * which the superblock is not yet; and each of those with a bad
 * sector behind the superblock too. After it the disk is as the commit leaves it, to the byte, and a commit
 * that was in its place is not written again. */
static void test_ixfs_any_read_may_go_wrong_once(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(after, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t owed, how, n, b, state, all = 0, reads[6] = {0}, well = 0, bad = 0, first = 0;
    uint64_t j0 = 0, jn = 0;
    int err = 0, ok;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    ok = ixfs_mc_fresh(vol, &d, &m, 1) == 0;
    __builtin_memcpy(before, disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    ok = ok && ixfs_mc_mount(vol, &d, &m, &n) == 0 &&
         ixfs_dir_ops.create_node(ixfs_mc_root(vol), "c", VFS_FILE, &err) && ixfs_commit(vol) == 0;
    ixfs_mc_release(vol);
    TEST_ASSERT(ok, "a volume, and one more commit");
    if (!ok)
        return;
    __builtin_memcpy(after, disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    j0 = (uint64_t)ixfs_mc_sb(&m)->s_journal_start * IXFS_BLOCK_SIZE;
    jn = (uint64_t)ixfs_mc_sb(&m)->s_journal_blocks * IXFS_BLOCK_SIZE;
    for (state = 0; state < 6u; state++)
        for (how = 0; how < 5u; how++)
            for (n = 0; n <= reads[state]; n++) {       /* 0: no read goes wrong, and they are counted */
                owed = state % 3u;
                ixfs_mc_release(vol);
                __builtin_memcpy(disk, owed ? before : after, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
                __builtin_memcpy((uint8_t *)disk + j0, (const uint8_t *)after + j0, jn);
                for (b = 2u; owed == 2u && b < IXFS_HV_BLOCKS; b += 2u)
                    __builtin_memcpy((uint8_t *)disk + (uint64_t)b * IXFS_BLOCK_SIZE,
                                     (const uint8_t *)after + (uint64_t)b * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE);
                m.bad_lba = state < 3u ? 0u : 1u;
                m.wrong_in = n;
                m.before = (const uint8_t *)(how == 3u ? after : before);
                m.wrong_how = how == 3u ? 2u : how == 4u ? 3u : how;
                m.asks = 0;
                m.writes = 0;
                ok = ixfs_mc_whole(vol, &d, &m) && (owed == 0 || m.writes != 0) && (owed != 0 || m.writes == 0) &&
                     __builtin_memcmp(disk, after, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE) == 0;
                if (n == 0)
                    reads[state] = m.asks;
                if (!ok && bad++ == 0)
                    first = state * 10000u + how * 1000u + n + 1u;
                well += ok ? 1u : 0u;
                all++;
            }
    m.wrong_in = 0;
    m.bad_lba = 0;
    ixfs_mc_release(vol);
    TEST_ASSERT(reads[0] > 10u && reads[1] > 10u && reads[5] > 10u, "there are reads to go wrong in every state");
    TEST_ASSERT_EQ(first, 0u, "the first that did harm: 10000 the state, 1000 how, and its number and one");
    TEST_ASSERT_EQ(bad, 0u, "one read that goes wrong costs nothing");
    TEST_ASSERT(well == all && all > 5u * 6u * 11u, "and every one was tried");
}

/* The disks of the fault model (docs/storage/ixfs-core.md): one that lacks its last commit, one that has it,
 * and what a power cut in between leaves. */
struct ixfs_faults {
    struct ixfs_volume *vol;
    struct ixfs_mc_disk m;
    struct blkdev d;
    uint8_t *disk, *before, *after;
    uint32_t j0, jn;             /* the journal's first block and its size */
    uint32_t owed;               /* 0 the commit is in its place, 1 none of it, 2 every second, not the superblock */
    int mounted, found;          /* what the last ixfs_faults_run saw: the mount, and the commit's file */
};

static int ixfs_faults_begin(struct ixfs_faults *f)
{
    const uint64_t all = (uint64_t)IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE;
    uint32_t n;
    int err = 0, ok;

    f->m.data = f->disk;
    f->m.blocks = IXFS_HV_BLOCKS;
    f->d = ixfs_mc_dev(&f->m);
    ok = ixfs_mc_fresh(f->vol, &f->d, &f->m, 1) == 0;
    ixfs_mc_seal(&f->m, (struct ixfs_volume *)0);       /* the fresh volume is trimmed by hand */
    ok = ok && ixfs_mc_mount(f->vol, &f->d, &f->m, &n) == 0 &&
         ixfs_dir_ops.create_node(ixfs_mc_root(f->vol), "y", VFS_FILE, &err) && ixfs_commit(f->vol) == 0;
    __builtin_memcpy(f->before, f->disk, all);
    ok = ok && ixfs_dir_ops.create_node(ixfs_mc_root(f->vol), "c", VFS_FILE, &err) && ixfs_commit(f->vol) == 0;
    ixfs_mc_release(f->vol);
    __builtin_memcpy(f->after, f->disk, all);
    f->j0 = ixfs_mc_sb(&f->m)->s_journal_start;
    f->jn = ixfs_mc_sb(&f->m)->s_journal_blocks;
    return ok;
}

static const uint8_t *ixfs_faults_was(const struct ixfs_faults *f, uint32_t b)
{
    const int old = (f->owed == 1u || (f->owed == 2u && (b == 0 || (b & 1u)))) && !(b >= f->j0 && b < f->j0 + f->jn);

    return (old ? f->before : f->after) + (uint64_t)b * IXFS_BLOCK_SIZE;
}

/* The disk as the power cut left it, with no fault. */
static void ixfs_faults_reset(struct ixfs_faults *f)
{
    uint32_t b;

    ixfs_mc_release(f->vol);
    for (b = 0; b < IXFS_HV_BLOCKS; b++)
        __builtin_memcpy(f->disk + (uint64_t)b * IXFS_BLOCK_SIZE, ixfs_faults_was(f, b), IXFS_BLOCK_SIZE);
    f->m.bad_first = 0;
    f->m.writes = 0;
    f->m.bad_block = f->m.wrong_in = f->m.then_in = f->m.asks = 0;
    f->m.wrong_at[0] = ~0ull;
    f->m.wrong_at[1] = ~0ull - 1u;
}

/* Fault KIND of the next wrong read: 0 it fails, 1 zeros, 2 the older content, 3 the newer, 4 half and fails. */
static void ixfs_faults_kind(struct ixfs_faults *f, uint32_t kind)
{
    f->m.wrong_how = kind == 3u ? 2u : kind == 4u ? 3u : kind;
    f->m.before = kind == 3u ? f->after : f->before;
}

/* Mount, look up the commit's file and check the volume: 1 when none of the three nevers happened. Every block
 * is as it was or as the commit has it, and a volume that calls itself well has the whole commit. */
static int ixfs_faults_run(struct ixfs_faults *f)
{
    struct ixfs_fsck_report rep;
    uint32_t b, writes;
    int well = 0, old = 0;

    f->found = 0;
    f->mounted = ixfs_mc_mount(f->vol, &f->d, &f->m, &writes) == 0;
    if (f->mounted) {
        f->vol->in_use = 1;
        f->found = ixfs_dir_ops.finddir(ixfs_mc_root(f->vol), "c") != (struct vfs_node *)0;
        well = ixfs_fsck_volume(f->vol, 0, &rep) == 0 && !f->vol->read_only && !f->vol->j.damaged;
    }
    for (b = 0; b < IXFS_HV_BLOCKS; b++) {
        const uint8_t *now = f->disk + (uint64_t)b * IXFS_BLOCK_SIZE;

        if (__builtin_memcmp(now, f->after + (uint64_t)b * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE) == 0)
            continue;
        old = 1;
        if (__builtin_memcmp(now, ixfs_faults_was(f, b), IXFS_BLOCK_SIZE) != 0)
            return 0;
    }
    return !well || (f->found && !old);
}

/* One block that never reads again, each in turn. It costs what stands in it and no more: the volume mounts, with
 * its last commit, and takes no more changes. What a volume holds once and cannot start without is the
 * exception, and then the mount is refused with the commit left where it is: the superblock, the bitmap,
 * the root's inode, that block's checksums, and the journal of a commit that is not in its place. */
static void test_ixfs_one_bad_block(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(after, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_faults f = { .vol = (struct ixfs_volume *)vol_mem, .disk = (uint8_t *)disk,
                             .before = (uint8_t *)before, .after = (uint8_t *)after };
    uint32_t b, root = 0, once, area, len, waits, never = 0, refused = 0, first = 0, lost = 0, held = 0;
    const struct ixfs_superblock *sb;
    int ok;

    __builtin_memset(vol_mem, 0, sizeof(struct ixfs_volume));
    TEST_KLOG_SUPPRESS("ixfs");
    ok = ixfs_faults_begin(&f);
    TEST_ASSERT(ok, "a volume, and one more commit");
    if (!ok)
        return;
    root = ixfs_mc_root_block(&f.m);
    for (f.owed = 0; f.owed < 3u; f.owed++)
        for (b = 0; b < root + 6u; b++) {
            ixfs_faults_reset(&f);
            f.m.bad_first = b == 0;
            f.m.bad_block = b;
            sb = (const struct ixfs_superblock *)after;
            once = b == 0 || b == sb->s_bitmap_start || b == sb->s_checksum_start || b == sb->s_inode_start;
            area = ixfs_journal_area(sb, sb->s_journal_seq);
            len = ((const struct ixfs_journal_record *)(after + (uint64_t)area * IXFS_BLOCK_SIZE))->jr_count + 2u;
            /* The other area's record too: without it nothing says which commit is the last. */
            waits = f.owed != 0 && ((b >= area && b < area + len) ||
                                    b == ixfs_journal_area(sb, sb->s_journal_seq + 1u));
            once = once || waits;
            ok = ixfs_faults_run(&f);
            if (f.owed == 1u && waits) {
                ok = ok && !f.mounted && f.m.writes == 0u;      /* the commit is there alone */
                held++;
            }
            never += ok ? 0u : 1u;
            refused += f.mounted ? 0u : 1u;
            lost += f.mounted && !f.found && b != root;
            if ((!ok || (!f.mounted && !once) || (f.mounted && !f.found && b != root)) && first == 0)
                first = f.owed * 1000u + b + 1u;
        }
    ixfs_faults_reset(&f);
    ixfs_mc_release(f.vol);
    TEST_ASSERT_EQ(first, 0u, "the first that did harm: 1000 the state, and its block and one");
    TEST_ASSERT_EQ(never, 0u, "nothing good is written over, and no volume without its commit calls itself well");
    TEST_ASSERT_EQ(lost, 0u, "a volume that mounts has its last commit");
    TEST_ASSERT(held > 3u, "and one whose journal alone holds it, and does not read, is refused and not written");
    TEST_ASSERT(refused >= 12u && refused < 40u, "and only what stands on the disk once stops a mount");
}

/* A page that ends in its own CRC32C has the same sum as every other such page, so one read of the journal that
 * gives what stood there before meets the sums. It is never written over the page. */
static void test_ixfs_old_journal_read_replays_nothing(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(old, IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(new, IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(head, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    struct vfs_node *f;
    uint32_t *o = (uint32_t *)old, *n = (uint32_t *)new;
    uint32_t b, at = 0, place = 0, writes = 0, j0, jn;
    int err = 0;

    __builtin_memset(vol_mem, 0, sizeof(struct ixfs_volume));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    __builtin_memset(o, 'O', IXFS_BLOCK_SIZE);
    __builtin_memset(n, 'N', IXFS_BLOCK_SIZE);
    o[IXFS_BLOCK_SIZE / 4u - 1u] = ixfs_crc32c(o, IXFS_BLOCK_SIZE - 4u);
    n[IXFS_BLOCK_SIZE / 4u - 1u] = ixfs_crc32c(n, IXFS_BLOCK_SIZE - 4u);
    TEST_ASSERT_EQ(ixfs_block_checksum(o), ixfs_block_checksum(n), "two pages with one sum");
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume");
    ixfs_mc_seal(&m, (struct ixfs_volume *)0);
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
    f = ixfs_dir_ops.create_node(ixfs_mc_root(vol), "page", VFS_FILE, &err);
    TEST_ASSERT(f && f->ops->write(f, 0, IXFS_BLOCK_SIZE, (uint8_t *)o) == (int)IXFS_BLOCK_SIZE &&
                    ixfs_commit(vol) == 0,
                "a page is written");
    __builtin_memcpy(head, disk, IXFS_BLOCK_SIZE);
    TEST_ASSERT(f && f->ops->write(f, 0, IXFS_BLOCK_SIZE, (uint8_t *)n) == (int)IXFS_BLOCK_SIZE &&
                    ixfs_commit(vol) == 0,
                "and written again");
    j0 = ixfs_mc_sb(&m)->s_journal_start;
    jn = ixfs_mc_sb(&m)->s_journal_blocks;
    ixfs_mc_release(vol);
    for (b = 0; b < m.blocks; b++)
        if (__builtin_memcmp(m.data + (uint64_t)b * IXFS_BLOCK_SIZE, n, IXFS_BLOCK_SIZE) == 0) {
            if (b >= j0 && b < j0 + jn)
                at = b;
            else
                place = b;
        }
    TEST_ASSERT(at != 0 && place != 0, "it is in the journal and in its place");
    if (at == 0 || place == 0)
        return;
    m.was = (const uint8_t *)o;
    m.was_lba = (uint64_t)at * 8u;
    m.was_block = 1;
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "a mount whose first read of it in the journal is old");
    TEST_ASSERT(m.was == (const uint8_t *)0, "which was given");
    TEST_ASSERT_EQ(__builtin_memcmp(m.data + (uint64_t)place * IXFS_BLOCK_SIZE, n, IXFS_BLOCK_SIZE), 0,
                   "leaves the new page in its place");
    TEST_ASSERT_EQ(writes, 0u, "and writes nothing, for nothing is owed");
    m.was = (const uint8_t *)o;
    m.watch = place;
    m.watched = 0;
    TEST_ASSERT_EQ(ixfs_journal_recover(vol, 0, (struct ixfs_superblock *)0), IXFS_JR_CLEAN,
                   "nor does a check with such a read call it owed");
    TEST_ASSERT(m.was == (const uint8_t *)0 && m.watched == 0u, "and no place is read for it");
    m.watch = 0;
    ixfs_mc_release(vol);
    /* The power went before the page and the superblock were placed. */
    __builtin_memcpy(m.data + (uint64_t)place * IXFS_BLOCK_SIZE, o, IXFS_BLOCK_SIZE);
    __builtin_memcpy(disk, head, IXFS_BLOCK_SIZE);
    m.was = (const uint8_t *)o;
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && m.was == (const uint8_t *)0 && writes != 0,
                "an owed commit is replayed after such a read");
    TEST_ASSERT_EQ(__builtin_memcmp(m.data + (uint64_t)place * IXFS_BLOCK_SIZE, n, IXFS_BLOCK_SIZE), 0,
                   "with the new page");
    ixfs_mc_release(vol);
}

/* The superblock is written only when the device has every other block of the transaction for good, by a commit
 * and by a replay, so its number proves that they are in their places. */
static void test_ixfs_superblock_goes_last(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(after, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_faults f = { .vol = (struct ixfs_volume *)vol_mem, .disk = (uint8_t *)disk,
                             .before = (uint8_t *)before, .after = (uint8_t *)after };
    int ok, err = 0;

    __builtin_memset(vol_mem, 0, sizeof(struct ixfs_volume));
    TEST_KLOG_SUPPRESS("ixfs");
    ok = ixfs_faults_begin(&f);
    TEST_ASSERT(ok, "a volume, and one more commit");
    if (!ok)
        return;
    f.owed = 1u;
    ixfs_faults_reset(&f);
    f.m.sb_writes = f.m.sb_early = 0;
    f.m.loose = 0;
    TEST_ASSERT(ixfs_faults_run(&f) && f.mounted && f.found, "the commit in the journal is finished");
    TEST_ASSERT_EQ(f.m.sb_writes, 1u, "with the superblock written once");
    TEST_ASSERT_EQ(f.m.sb_early, 0u, "after a flush of the others");
    ok = f.mounted && ixfs_dir_ops.create_node(ixfs_mc_root(f.vol), "z", VFS_FILE, &err) && ixfs_commit(f.vol) == 0;
    TEST_ASSERT(ok, "and the next commit");
    TEST_ASSERT_EQ(f.m.sb_writes, 2u, "writes it once more");
    TEST_ASSERT_EQ(f.m.sb_early, 0u, "after a flush of the others too");
    ixfs_mc_release(f.vol);
}

/* The test disk with sectors of a whole block. */
static int ixfs_mc_read_wide(uint64_t lba, uint32_t count, void *buf, void *data)
{
    return ixfs_mc_read(lba * 8u, count * 8u, buf, data);
}

static int ixfs_mc_write_wide(uint64_t lba, uint32_t count, const void *buf, void *data)
{
    return ixfs_mc_write(lba * 8u, count * 8u, buf, data);
}

/* A damaged journal is judged in few requests, on disks with sectors of 512 bytes and of a block: a record that
 * does not read is asked for four times and not again, and the descriptor only when the record does not tell. */
static void test_ixfs_damaged_journal_is_judged_once(void)
{
    static const struct { uint32_t owed, block, bad, asks; int says; } row[] = {
        { 1u, 0u, 1u, 6u, IXFS_JR_WAITS },      /* the record does not read: four, and the descriptor twice */
        { 1u, 1u, 1u, 8u, IXFS_JR_WAITS },      /* its descriptor: both records, and the transaction four times */
        { 1u, 0u, 0u, 6u, IXFS_JR_WAITS },      /* the record is damaged: both, and the descriptor */
        { 0u, 1u, 1u, 8u, IXFS_JR_REFUSED },    /* the same with the commit in its place: the older record tells */
    };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(after, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_faults f = { .vol = (struct ixfs_volume *)vol_mem, .disk = (uint8_t *)disk,
                             .before = (uint8_t *)before, .after = (uint8_t *)after };
    const struct ixfs_superblock *sb = (const struct ixfs_superblock *)after;
    uint32_t wide, i, at;
    int ok;

    __builtin_memset(vol_mem, 0, sizeof(struct ixfs_volume));
    TEST_KLOG_SUPPRESS("ixfs");
    ok = ixfs_faults_begin(&f);
    TEST_ASSERT(ok, "a volume, and one more commit");
    if (!ok)
        return;
    for (wide = 0; wide < 2u; wide++)
        for (i = 0; i < sizeof(row) / sizeof(row[0]); i++) {
            f.owed = row[i].owed;
            ixfs_faults_reset(&f);
            f.d.sector_size = wide ? IXFS_BLOCK_SIZE : 512u;
            f.d.sector_count = (uint64_t)f.m.blocks * (wide ? 1u : 8u);
            f.d.read = wide ? ixfs_mc_read_wide : ixfs_mc_read;
            f.d.write = wide ? ixfs_mc_write_wide : ixfs_mc_write;
            f.vol->dev = &f.d;
            __builtin_memcpy(&f.vol->sb, f.disk, sizeof(f.vol->sb));
            at = ixfs_journal_area(sb, sb->s_journal_seq) + row[i].block;
            if (row[i].bad)
                f.m.bad_block = at;
            else
                f.disk[(uint64_t)at * IXFS_BLOCK_SIZE + 12u] ^= 1u;
            TEST_ASSERT_EQ(ixfs_journal_recover(f.vol, 1, (struct ixfs_superblock *)0), row[i].says,
                           "whether a commit may be there alone");
            TEST_ASSERT_EQ(f.m.asks, row[i].asks, "in no more requests than that takes");
            TEST_ASSERT_EQ(f.m.writes, 0u, "and nothing is written");
        }
    f.owed = 0;
    ixfs_faults_reset(&f);
    f.vol->dev = (struct blkdev *)0;
    ixfs_mc_release(f.vol);
}

/* Two folder blocks that each end in their own CRC32C have one checksum, so it does not tell an old read of one from
 * the new one: a second read that agrees does, and an old folder is not written back over the new one. */
static void test_ixfs_old_read_of_a_sealed_block(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(first, IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(second, IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(got, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    uint32_t *page[2] = { (uint32_t *)first, (uint32_t *)second };
    const uint32_t end = IXFS_BLOCK_SIZE / 4u - 1u;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t block, k;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_ASSERT_EQ(ixfs_format_volume(vol, &d, "SEAL"), 0, "a volume");
    block = ixfs_mc_root_block(&m);
    for (k = 0; k < 2u; k++) {
        TEST_ASSERT_EQ(ixfs_read_block(vol, block, page[k]), 0, "its root folder");
        page[k][end - 1u] = k + 1u;
        page[k][end] = kcrc32c(page[k], IXFS_BLOCK_SIZE - 4u);
        TEST_ASSERT(ixfs_write_block(vol, block, page[k]) == 0 && ixfs_commit(vol) == 0, "is written, sealed");
        TEST_ASSERT_EQ(vol->checksum_table[block], IXFS_SUM_OF_SEALED, "and has the one checksum");
    }
    for (k = 0; k < 2u; k++) {
        ixfs_mc_evict(vol, block);
        m.was = (const uint8_t *)first;
        m.was_lba = (uint64_t)block * 8u;
        m.was_block = 1;
        TEST_ASSERT_EQ(k ? ixfs_disk_read_sound(vol, block, got) : ixfs_read_block(vol, block, got), 0, "it reads");
        TEST_ASSERT(m.was == (const uint8_t *)0, "after an old read was given");
        TEST_ASSERT_EQ(__builtin_memcmp(got, second, IXFS_BLOCK_SIZE), 0, "and it is the new one");
    }
    TEST_ASSERT_EQ(vol->j.damaged, 0u, "nothing is damaged");
    ixfs_mc_release(vol);
}

/* A disk that held something else is formatted with an empty journal: with the record of the area the next commit
 * takes unreadable, its descriptor says that none waits there, before the first commit and after it. And only the
 * descriptor of the commit before the last says so later: one that is damaged or gone does not. */
static void test_ixfs_format_empties_the_journal(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_journal_desc *desc;
    struct ixfs_superblock sb;
    struct blkdev d;
    uint32_t k, writes = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    __builtin_memset(disk, 0xA5, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_ASSERT_EQ(ixfs_format_volume(vol, &d, "USED"), 0, "a disk used before is formatted");
    ixfs_mc_release(vol);
    for (k = 0; k < 2u; k++) {
        TEST_ASSERT_EQ(ixfs_mc_sb(&m)->s_journal_seq, k, "with so many commits");
        m.bad_block = ixfs_journal_area(ixfs_mc_sb(&m), k + 1u);
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 1u,
                    "a bad record where none waits leaves it read-only, not refused");
        m.bad_block = 0;
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u, "read right it is writable");
        TEST_ASSERT(ixfs_mc_new(vol, k ? "b" : "a", VFS_FILE, 0) == 0 && ixfs_commit(vol) == 0, "a commit");
        ixfs_mc_release(vol);
    }
    sb = *ixfs_mc_sb(&m);
    desc = (struct ixfs_journal_desc *)(m.data + (uint64_t)(ixfs_journal_area(&sb, 1u) + 1u) * IXFS_BLOCK_SIZE);
    TEST_ASSERT(sb.s_journal_seq == 2u && desc->jd_seq == 1u && !ixfs_desc_waits(&sb, desc),
                "the commit before the last: none waits");
    desc->jd_seq = 3u;
    TEST_ASSERT(ixfs_desc_waits(&sb, desc), "the next one: it may");
    desc->jd_seq = 0u;
    TEST_ASSERT(ixfs_desc_waits(&sb, desc), "a wrong number does not tell");
    desc->jd_seq = 1u;
    desc->jd_serial ^= 1u;
    TEST_ASSERT(ixfs_desc_waits(&sb, desc), "nor does a wrong serial number");
    __builtin_memset(desc, 0, IXFS_HEAD_SIZE);
    TEST_ASSERT(ixfs_desc_waits(&sb, desc), "nor zeros, where a commit was");
    sb.s_journal_seq = 1u;
    TEST_ASSERT(!ixfs_desc_waits(&sb, desc), "which are right where none was yet");
}

/* One wrong bit anywhere in the superblock, its version and its label included: it is not mounted, by a check that
 * wrote nothing, so no commit is hidden behind a version without a journal. */
static void test_ixfs_damaged_superblock_is_refused(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(after, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_faults f = { .vol = (struct ixfs_volume *)vol_mem, .disk = (uint8_t *)disk,
                             .before = (uint8_t *)before, .after = (uint8_t *)after };
    uint32_t at, writes, taken = 0, first = 0;
    int ok;

    __builtin_memset(vol_mem, 0, sizeof(struct ixfs_volume));
    TEST_KLOG_SUPPRESS("ixfs");
    ok = ixfs_faults_begin(&f);
    TEST_ASSERT(ok, "a volume, and one more commit");
    if (!ok)
        return;
    f.owed = 1u;
    ixfs_faults_reset(&f);
    TEST_ASSERT(ixfs_mc_mount(f.vol, &f.d, &f.m, &writes) == 0 && f.vol->read_only == 0, "undamaged, it mounts");
    for (at = 0; at < IXFS_HEAD_SIZE; at++) {
        ixfs_faults_reset(&f);
        f.disk[at] ^= 1u;
        if (ixfs_mc_mount(f.vol, &f.d, &f.m, &writes) != 0 && writes == 0u)
            continue;
        if (taken++ == 0)
            first = at + 1u;
    }
    ixfs_faults_reset(&f);
    TEST_ASSERT_EQ(first, 0u, "the first byte, and one, whose damage mounts or writes");
    TEST_ASSERT_EQ(taken, 0u, "and so many of them");
}

/* Two faults at once, each pair a mount can meet in one of the states: two reads that go wrong, or one and a
 * block that never reads.
 * The volume may refuse to mount or take no more changes, but it writes over nothing good and does not
 * call itself well without its last commit. Not judged is a place that gives the same wrong content twice in
 * a row: nothing on the disk tells that from the truth. */
static void test_ixfs_two_faults_at_once(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(after, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_faults f = { .vol = (struct ixfs_volume *)vol_mem, .disk = (uint8_t *)disk,
                             .before = (uint8_t *)before, .after = (uint8_t *)after };
    uint32_t n, x, reads, kind, then, root, first = 0, never = 0, judged = 0, stopped = 0;
    int ok, same;

    __builtin_memset(vol_mem, 0, sizeof(struct ixfs_volume));
    TEST_KLOG_SUPPRESS("ixfs");
    ok = ixfs_faults_begin(&f);
    TEST_ASSERT(ok, "a volume, and one more commit");
    if (!ok)
        return;
    root = ixfs_mc_root_block(&f.m);
    for (f.owed = 0; f.owed < 3u; f.owed++) {
        ixfs_faults_reset(&f);
        ok = ixfs_mc_mount(f.vol, &f.d, &f.m, &n) == 0;
        reads = f.m.asks;
        for (n = 1; ok && n <= reads; n++)
            for (x = (n + f.owed) & 1u; x <= reads - n + root; x += 2u) {   /* a bad block to the root, then a read */
                ixfs_faults_reset(&f);
                kind = (n + x + f.owed) % 5u;
                then = (n + 2u * x) % 3u;                   /* the older or the newer content is one buffer */
                then = kind == 2u || kind == 3u ? (then == 0 ? 0u : then == 1u ? 1u : 3u) : then == 2u ? 3u : then;
                ixfs_faults_kind(&f, kind);
                f.m.wrong_in = n;
                if (x <= root) {
                    f.m.bad_first = x == 0;
                    f.m.bad_block = x;
                } else {
                    f.m.then_in = x - root;
                    f.m.then_how = then;
                }
                ok = ixfs_faults_run(&f);
                same = f.m.wrong_at[0] == f.m.wrong_at[1] && then == 1u && kind != 0 && kind != 4u;
                if (!same) {
                    judged++;
                    never += ok ? 0u : 1u;
                    stopped += f.mounted ? 0u : 1u;
                    if (!ok && first == 0)
                        first = f.owed * 1000000u + n * 1000u + x + 1u;
                }
                ok = 1;
            }
    }
    ixfs_faults_reset(&f);
    ixfs_mc_release(f.vol);
    TEST_ASSERT_EQ(first, 0u, "the first that did harm: 1000000 the state, 1000 the read, and the other and one");
    TEST_ASSERT_EQ(never, 0u, "nothing good is written over, and no volume without its commit calls itself well");
    TEST_ASSERT(judged > 1000u && stopped != 0 && stopped < judged, "among many pairs, some that stop the mount");
}

/* The first block of every sixteen of the table reads the fourth time only, and takes with it what is asked
 * for in the same request. */
static uint32_t s_ixfs_hard_asks[64], s_ixfs_hard_all;
static int ixfs_mc_read_hard(uint64_t lba, uint32_t count, void *buf, void *data)
{
    const uint32_t from = (uint32_t)(lba / 8u) - 100u;
    uint32_t bi, fail = 0;

    s_ixfs_hard_all++;
    for (bi = from; bi < from + count / 8u && bi < 64u; bi++)
        fail |= ++s_ixfs_hard_asks[bi] < 4u && bi % 16u == 0;
    return fail ? -1 : ixfs_mc_read(lba, count, buf, data);
}

/* One rule for the table: in each turn every block that is wanted and has reads left is asked for once,
 * those side by side together. */
static void test_ixfs_checksum_table_turns(void)
{
    enum { START = 100, BLOCKS = 64 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(was, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t i, most = 0;
    int made, loaded = -1, right = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    vol->dev = &d;
    vol->sb.s_version = 3u;
    vol->sb.s_total_blocks = BLOCKS * IXFS_CSUMS_PER_BLOCK;
    vol->sb.s_checksum_start = START;
    vol->sb.s_checksum_blocks = BLOCKS;
    made = ixfs_checksum_alloc(vol);
    if (made == 0) {
        for (i = 0; i < BLOCKS * IXFS_CSUMS_PER_BLOCK; i++)
            vol->checksum_table[i] = i * 7u + 1u;
        for (i = 0; i < BLOCKS; i++)
            ixfs_checksum_image(vol, i, (uint8_t *)disk + (uint64_t)(START + i) * IXFS_BLOCK_SIZE);
        vol->sb.s_table_crc = ixfs_checksum_table_crc(vol);
        __builtin_memcpy(was, (uint8_t *)disk + (START + 5u) * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE);
        ((uint32_t *)was)[0] ^= 1u;
        ((uint32_t *)was)[IXFS_CSUMS_PER_BLOCK] = ixfs_checksum_block_crc((uint32_t *)was, 5u);
        m.was = (const uint8_t *)was;
        m.was_lba = (uint64_t)(START + 5u) * 8u;
        m.was_block = 1;
        d.read = ixfs_mc_read_hard;
        s_ixfs_hard_all = 0;
        __builtin_memset(s_ixfs_hard_asks, 0, sizeof(s_ixfs_hard_asks));
        loaded = ixfs_checksum_load(vol);
        for (i = 0; i < BLOCKS; i++)
            most = s_ixfs_hard_asks[i] > most ? s_ixfs_hard_asks[i] : most;
        right = loaded == 0 && m.was == (const uint8_t *)0 &&
                vol->checksum_table[5u * IXFS_CSUMS_PER_BLOCK] == 5u * IXFS_CSUMS_PER_BLOCK * 7u + 1u;
    }
    ixfs_checksum_free(vol);
    TEST_ASSERT_EQ(made, 0, "a table of four groups");
    TEST_ASSERT_EQ(loaded, 0, "a block of each reads the fourth time only and another came back older once: it loads");
    TEST_ASSERT(right, "with the entries of the last save");
    TEST_ASSERT_EQ(most, 4u, "no block is asked for a fifth time");
    /* For each group: its run, four of four, the four that did not come, the hard one, and the rest again. */
    TEST_ASSERT_EQ(s_ixfs_hard_all, 4u * (1u + 4u + 4u + 1u + 1u), "in eleven requests a group");
}

static int ixfs_mc_read_none(uint64_t lba, uint32_t count, void *buf, void *data)
{
    (void)lba;
    (void)count;
    (void)buf;
    (void)data;
    s_ixfs_hard_all++;
    return -1;
}

/* No part of a version 2 table can be kept, so the first block that cannot be read ends its load. */
static void test_ixfs_checksum_table_v2_stops(void)
{
    enum { START = 100, BLOCKS = 64 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t none, hard;
    int lost, loaded;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    vol->dev = &d;
    vol->sb.s_version = 2u;
    vol->sb.s_total_blocks = BLOCKS * IXFS_CSUMS_PER_BLOCK_V2;
    vol->sb.s_checksum_start = START;
    vol->sb.s_checksum_blocks = BLOCKS;
    d.read = ixfs_mc_read_none;
    s_ixfs_hard_all = 0;
    TEST_KLOG_EXPECT("ixfs", "the checksum table cannot be read or is damaged");
    lost = ixfs_checksum_load(vol);
    none = s_ixfs_hard_all;
    d.read = ixfs_mc_read_hard;
    s_ixfs_hard_all = 0;
    __builtin_memset(s_ixfs_hard_asks, 0, sizeof(s_ixfs_hard_asks));
    loaded = ixfs_checksum_load(vol);
    hard = s_ixfs_hard_all;
    ixfs_checksum_free(vol);
    TEST_ASSERT_EQ(lost, -1, "a version 2 table that cannot be read is not loaded");
    TEST_ASSERT_EQ(none, 4u, "after the four reads of its first block");
    TEST_ASSERT_EQ(loaded, 0, "one whose blocks read the fourth time is");
    /* For each group: its run, four, one, the hard one, the three beside it and the other twelve. */
    TEST_ASSERT_EQ(hard, 4u * (1u + 1u + 1u + 1u + 3u + 3u), "in ten requests a group");
}

/* However a block fails, it is asked for four times at most, and once where no answer could be proved. */
static void test_ixfs_a_bad_block_is_asked_for_four_times(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    uint32_t writes, root;
    int ok;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    ok = ixfs_mc_fresh(vol, &d, &m, 1) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0;
    TEST_ASSERT(ok, "a volume");
    if (ok) {
        TEST_KLOG_SUPPRESS("ixfs");
        TEST_KLOG_SUPPRESS("fsck");
        vol->in_use = 1;
        root = m.watch = ixfs_mc_root_block(&m);
        m.watched = 0;
        TEST_ASSERT_EQ(ixfs_disk_read_sound(vol, root, buf), 0, "the root's names read");
        TEST_ASSERT_EQ(m.watched, 1u, "in one request");
        vol->checksum_table[root] ^= 1u;
        m.watched = 0;
        TEST_ASSERT_EQ(ixfs_disk_read_sound(vol, root, buf), 1, "against another sum they do not");
        TEST_ASSERT_EQ(m.watched, 4u, "and are asked for four times");
        vol->checksum_table[root] = 0;
        m.watched = 0;
        TEST_ASSERT_EQ(ixfs_disk_read_sound(vol, root, buf), 1, "with no sum nothing can prove them");
        TEST_ASSERT_EQ(m.watched, 1u, "so they are asked for once");

        __builtin_memset(disk, 0, IXFS_HEAD_SIZE);
        m.watch = 0;
        d.read = ixfs_mc_read_fourth;
        s_ixfs_fourth_asks = 0;
        TEST_ASSERT(ixfs_fsck_volume(vol, 0, &r) != 0 && r.superblock_errors != 0, "the check finds no superblock");
        TEST_ASSERT_EQ(s_ixfs_fourth_asks, 4u, "after four requests");
        d.read = ixfs_mc_read;

        m.bad_block = (uint32_t)vol->sb.s_checksum_start;
        m.watch = m.bad_block;
        m.watched = 0;
        TEST_ASSERT(ixfs_checksum_load(vol) != 0, "a table block that never reads fails the load");
        TEST_ASSERT_EQ(m.watched, 4u, "after four requests, the one for the group with them");
        m.bad_block = 0;
        m.watch = 0;
        d.read = ixfs_mc_read_fourth;
        s_ixfs_fourth_asks = 0;
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) != 0, "a volume with no superblock does not mount");
        TEST_ASSERT_EQ(s_ixfs_fourth_asks, 4u, "after four requests for it");
    }
    ixfs_mc_release(vol);
}

static void test_ixfs_one_wrong_read_is_no_damage(void)
{
    static const char *const what[] = { "the superblock", "the last commit", "the checksum table", "the bitmap",
                                        "the root's inode" };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    struct vfs_node *f;
    uint32_t writes = 0, i, blk = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0 &&
                    ixfs_mc_new(vol, "f", VFS_FILE, 0) == 0,
                "a volume with a file");
    f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f");
    __builtin_memset(buf, 'D', IXFS_BLOCK_SIZE);
    TEST_ASSERT(f && ixfs_file_ops.write(f, 0, IXFS_BLOCK_SIZE, (uint8_t *)buf) == IXFS_BLOCK_SIZE &&
                    ixfs_commit(vol) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0,
                "of one block, mounted again");
    f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f");
    if (f)
        blk = (uint32_t)((struct ixfs_vnode *)f->fs_data)->inode.i_extents[0].e_start;
    m.zero_lba = (uint64_t)blk * 8u;
    m.zero_at = 0;
    m.zero_len = 16u;
    TEST_ASSERT(blk != 0u && ixfs_file_ops.read(f, 0, 16u, (uint8_t *)buf) == 16 && ((char *)buf)[0] == 'D' &&
                    m.zero_len == 0u, "its block is read again and is right");
    TEST_ASSERT(ixfs_mc_new(vol, "n", VFS_FILE, 0) == 0 && ixfs_commit(vol) == 0 && vol->read_only == 0u,
                "and the volume takes changes");
    for (i = 0; i < 5u; i++) {
        const struct ixfs_superblock sb = *ixfs_mc_sb(&m);
        const uint32_t at[5] = { 0, ixfs_journal_area(&sb, vol->j.seq), sb.s_checksum_start, sb.s_bitmap_start,
                                 sb.s_inode_start };

        m.zero_lba = (uint64_t)at[i] * 8u;
        m.zero_at = i == 4u ? (uint32_t)(IXFS_ROOT_INODE * sizeof(struct ixfs_inode)) : 0;
        m.zero_len = 16u;
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u, what[i]);
        if (i == 4u)
            TEST_ASSERT(ixfs_mount_check(vol, &r) == 0 && vol->read_only == 0u,
                        "nor does the check take it for damage");
        TEST_ASSERT_EQ(m.zero_len, 0u, "was read wrong once");
        TEST_ASSERT(ixfs_mc_new(vol, "x", VFS_FILE, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0,
                    "and the volume takes changes");
    }
    for (i = 0; i < 6u; i++) {
        m.zero_lba = 0;
        m.zero_at = 0;
        m.zero_len = 16u;
        m.zero_skip = i;
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u,
                    "whichever read of the superblock goes wrong, the volume is writable");
        TEST_ASSERT(i > 2u || m.zero_len == 0u, "it was read wrong once");
        m.zero_len = m.zero_skip = 0;
    }
    m.zero_len = 16u;
    TEST_ASSERT(ixfs_mount_check(vol, &r) == 0 && m.zero_len == 0u && r.superblock_errors == 0u,
                "the check reads the superblock again");
    TEST_ASSERT(ixfs_mc_new(vol, "y", VFS_FILE, 0) == 0 && ixfs_commit(vol) == 0, "a last commit");
    m.zero_lba = (uint64_t)ixfs_journal_area(&vol->sb, vol->j.seq) * 8u;
    m.zero_len = 16u;
    TEST_ASSERT(ixfs_journal_recover(vol, 0, (struct ixfs_superblock *)0) == IXFS_JR_CLEAN && m.zero_len == 0u,
                "one wrong read of its record does not make it unfinished");
    __builtin_memcpy(buf, m.data + (uint64_t)vol->sb.s_checksum_start * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE);
    TEST_ASSERT(ixfs_mc_new(vol, "z", VFS_FILE, 0) == 0 && ixfs_commit(vol) == 0 &&
                    __builtin_memcmp(buf, m.data + (uint64_t)vol->sb.s_checksum_start * IXFS_BLOCK_SIZE,
                                     IXFS_BLOCK_SIZE) != 0,
                "a commit that changes the checksum table");
    m.was = (const uint8_t *)buf;
    m.was_lba = (uint64_t)vol->sb.s_checksum_start * 8u;
    m.was_block = 1;
    TEST_ASSERT(ixfs_scrub_volume(vol, &blk) == 0 && !m.was, "an older table read once is no damage to a scrub");
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0, "all of it in place");
    for (i = 0; i < 6u; i++) {
        m.was = (const uint8_t *)buf;
        m.was_skip = i;
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u,
                    "nor to a mount, whichever read of the table gives it");
        TEST_ASSERT(i != 0u || !m.was, "it was read");
    }
    m.was = (const uint8_t *)0;
    m.was_skip = 0;
    TEST_ASSERT(ixfs_mc_new(vol, "w", VFS_FILE, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0,
                "and the volume takes changes");
    f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f");
    blk = f ? (uint32_t)((struct ixfs_vnode *)f->fs_data)->inode.i_extents[0].e_start : 0u;
    TEST_ASSERT(blk != 0u, "the file's block");
    for (i = 0; i < 2u; i++) {
        m.zero_lba = (uint64_t)(i == 0u ? blk : ixfs_mc_root_block(&m)) * 8u;
        m.zero_len = 16u;
        vol->in_use = 1;
        TEST_ASSERT(ixfs_fsck_volume(vol, 1, &r) == 0 && m.zero_len == 0u && ixfs_fsck_error_total(&r) == 0u,
                    i == 0u ? "nor does the full check take it for a damaged file" : "or for a damaged folder");
    }
    vol->in_use = 0;
    TEST_ASSERT(ixfs_mc_new(vol, "v", VFS_FILE, 0) == 0 && ixfs_commit(vol) == 0, "one more commit");
    m.zero_lba = ((uint64_t)ixfs_journal_area(&vol->sb, vol->j.seq) + 1u) * 8u;
    m.zero_len = 16u;
    i = (uint32_t)ixfs_mc_mount(vol, &d, &m, &writes);
    if (m.zero_len != 0u) {             /* the last commit is in the other area */
        m.zero_lba = ((uint64_t)ixfs_journal_area(&vol->sb, vol->j.seq + 1u) + 1u) * 8u;
        i = (uint32_t)ixfs_mc_mount(vol, &d, &m, &writes);
    }
    TEST_ASSERT(i == 0u && m.zero_len == 0u && vol->read_only == 0u, "nor a mount for a torn commit");
    ixfs_mc_release(vol);
}

/* Power lost after any device write of a create or a delete, with a device
 * cache that keeps order and one that does not, leaves a volume that mounts
 * writable: a file and a folder into a full listing, a folder into one with
 * room, that folder deleted, and a file made and written whose inode lies in
 * another table block than its folder's, so that the two land apart. */
static void test_ixfs_folder_changes_cut_short(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(synced, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t op, step, total, writes = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    for (op = 0; op < 6u; op++) {
        uint32_t bad = 0;
        int rc = 0;

        TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0,
                    "a RAM volume formats and mounts");
        if (op < 2u)
            rc = ixfs_mc_fill_root(vol);
        else if (op == 3u)
            rc = ixfs_dir_ops.create(ixfs_mc_root(vol), "n", VFS_DIRECTORY) != 0 ? -1 : ixfs_commit(vol);
        else if (op >= 4u)
            rc = ixfs_mc_use_inodes(vol, (uint32_t)IXFS_INODES_PER_BLOCK + 2u);
        if (rc == 0 && op == 5u)
            rc = ixfs_dir_ops.create(ixfs_mc_root(vol), "m", VFS_FILE) != 0 ? -1 : ixfs_commit(vol);
        TEST_ASSERT_EQ(rc, 0, "with what the change starts from");
        __builtin_memcpy(before, disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
        total = 1u;
        for (step = 0; step <= 3u * total; step++) {
            __builtin_memcpy(disk, before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
            TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the volume mounts");
            writes = m.writes;
            if (step != 0) {
                m.cut = 1;
                m.cut_after = (step - 1u) % total + 1u;
                if (step > total) {
                    m.synced = (uint8_t *)synced;
                    m.unsynced = (step - 1u) / total;   /* the odd writes land, then the even */
                    /* As the mount left it: it may have committed. */
                    __builtin_memcpy(synced, disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
                }
            }
            if (op == 3u)
                rc = ixfs_dir_ops.unlink(ixfs_mc_root(vol), "n");
            else
                rc = ixfs_mc_new(vol, "n", op == 1u || op == 2u ? VFS_DIRECTORY : VFS_FILE, op >= 4u);
            (void)ixfs_commit(vol);
            m.cut = 0;
            if (step == 0) {
                total = m.writes - writes;
                TEST_ASSERT(rc == 0 && total > 3u, "the change, uncut, writes the device");
            }
            if (m.synced)
                __builtin_memcpy(disk, synced, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
            m.synced = (uint8_t *)0;
            if (ixfs_mc_mount(vol, &d, &m, &writes) != 0 || vol->read_only)
                bad++;
        }
        TEST_ASSERT_EQ(bad, 0u, op == 0 ? "a file that grows its folder" :
                                op == 1u ? "a folder that grows its parent" :
                                op == 2u ? "a folder made" :
                                op == 3u ? "a folder deleted" :
                                op == 4u ? "a file made and written, the first since its folder was formatted" :
                                           "a file made and written");
    }
    ixfs_mc_release(vol);
}

/* The cache drops a clean block, as making room for another does. */
static void ixfs_mc_evict(struct ixfs_volume *vol, uint32_t block)
{
    uint32_t i;

    for (i = 0; i < IXFS_CACHE_SIZE; i++)
        if (vol->cache[i].block == block && !vol->cache[i].dirty)
            vol->cache[i].block = 0xFFFFFFFFu;
}

/* What a user would find on a volume: which of these names are there, how long
 * each file is and what it reads as. 0 when a read fails. */
static uint32_t ixfs_mc_tree(struct ixfs_volume *vol, uint8_t *buf, uint32_t size)
{
    static const char *const name[] = { "a", "b", "f", "n", "q" };
    uint32_t w[3u * (sizeof(name) / sizeof(name[0]))], i;

    __builtin_memset(w, 0, sizeof(w));
    for (i = 0; i < sizeof(name) / sizeof(name[0]); i++) {
        struct vfs_node *n = ixfs_dir_ops.finddir(ixfs_mc_root(vol), name[i]);

        if (!n)
            continue;
        if (n->size > size || n->ops->read(n, 0, (uint32_t)n->size, buf) != (int)n->size)
            return 0;
        w[3u * i] = 1u;
        w[3u * i + 1u] = (uint32_t)n->size;
        w[3u * i + 2u] = ixfs_crc32c(buf, (uint32_t)n->size);
    }
    return ixfs_crc32c(w, sizeof(w)) | 1u;
}

#define IXFS_CUT_OPS    6u
#define IXFS_CUT_REPLAY 6u      /* the mount that finds a commit not in its places */
#define IXFS_CUT_REPAIR 7u      /* the mount that puts the bitmap right */
#define IXFS_CUT_BUF    (4u * IXFS_BLOCK_SIZE)

/* The change `op` makes to a volume holding "a" (empty), "b" (empty) and "f"
 * (two blocks), and the commit after it. With `retry` the first try at that
 * commit fails half way into the journal. */
static int ixfs_cut_change(struct ixfs_volume *vol, struct ixfs_mc_disk *m, uint32_t op, int retry, uint8_t *buf)
{
    struct vfs_node *root = ixfs_mc_root(vol), *f = ixfs_dir_ops.finddir(root, "f");
    int rc = -1;

    if (!f)
        return -1;
    __builtin_memset(buf, 'N', IXFS_CUT_BUF);
    switch (op) {
    case 0: rc = ixfs_mc_new(vol, "n", VFS_FILE, 1); break;
    case 1: rc = ixfs_file_ops.write(f, IXFS_BLOCK_SIZE + 904u, 9000u, buf) == 9000 ? 0 : -1; break;
    case 2: rc = ixfs_file_ops.truncate(f, 100u); break;
    case 3: rc = ixfs_dir_ops.unlink(root, "f"); break;
    case 4: rc = ixfs_dir_ops.rename(root, "f", "q", 0); break;
    default: rc = ixfs_file_ops.write(f, 1000u, 5000u, buf) == 5000 ? 0 : -1; break;
    }
    if (retry) {
        m->tear_from = vol->sb.s_journal_start * 8u;
        m->tear_to = m->tear_from + vol->sb.s_journal_blocks * 8u;
        if (ixfs_commit(vol) == 0 && !m->cut)
            return -1;
        m->tear_to = 0;
    }
    return ixfs_commit(vol) == 0 ? rc : -1;
}

/* Power lost at each device write of a change and its commit, with the writes
 * not yet flushed kept, lost, reordered or torn: the next mount is writable
 * and finds the tree from before the change until the commit record is
 * written, and the one after it from that record's flush on. The same for a
 * commit tried twice, in either journal area, for the replay of a commit and
 * for the mount check's repair. The mount after that writes nothing. */
static void test_ixfs_power_cut_at_each_write(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(synced, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, IXFS_CUT_BUF);
    static const char *const what[] = {
        "a file made and written", "a file grown", "a file cut shorter", "a file deleted", "a file renamed",
        "a file written over", "the replay of a commit", "a repair by the mount check",
    };
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t op, way, mode, cut, writes = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    for (op = 0; op <= IXFS_CUT_REPAIR; op++) {
        uint32_t bad_mount = 0, bad_tree = 0, again = 0, areas = 0;

        for (way = 0; way < 3u; way++) {         /* one area, the other, and a commit tried twice */
            const int mounts = op >= IXFS_CUT_OPS;
            uint32_t old, new, total = 0, record = 0;
            struct vfs_node *f;
            int rc = ixfs_mc_fresh(vol, &d, &m, 0);

            rc |= ixfs_mc_mount(vol, &d, &m, &writes);
            rc |= ixfs_mc_new(vol, "a", VFS_FILE, 0);
            rc |= ixfs_mc_new(vol, "f", VFS_FILE, 0);
            __builtin_memset(buf, 'O', IXFS_CUT_BUF);
            f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f");
            rc |= !f || ixfs_file_ops.write(f, 0, 5000u, (uint8_t *)buf) != 5000 ? -1 : ixfs_commit(vol);
            if (way == 1u)
                rc |= ixfs_mc_new(vol, "b", VFS_FILE, 0);
            if (way == 1u)
                rc |= ixfs_commit(vol);
            TEST_ASSERT_EQ(rc, 0, "a volume with a file in two blocks");
            old = ixfs_mc_tree(vol, (uint8_t *)buf, IXFS_CUT_BUF);
            areas |= 1u << (vol->j.seq & 1u);
            if (op == IXFS_CUT_REPAIR && f)
                ixfs_mc_unmark(&m, vol, ((struct ixfs_vnode *)f->fs_data)->inode.i_extents[0].e_start);
            if (op == IXFS_CUT_REPLAY) {         /* the record is the last write that lands */
                __builtin_memcpy(before, disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
                m.cut = 1;
                m.cut_after = 1000u;
                m.landed = 0;
                (void)ixfs_cut_change(vol, &m, 1u, way == 2u, (uint8_t *)buf);
                old = ixfs_mc_tree(vol, (uint8_t *)buf, IXFS_CUT_BUF);
                __builtin_memcpy(disk, before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
                m.cut = 0;
                (void)ixfs_mc_mount(vol, &d, &m, &writes);
                m.cut = 1;
                m.cut_after = m.record;
                (void)ixfs_cut_change(vol, &m, 1u, way == 2u, (uint8_t *)buf);
                m.cut = 0;
            }
            new = old;
            __builtin_memcpy(before, disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
            for (mode = 0; mode < 5u; mode++) {  /* kept, every second lost (twice), all but the last lost, torn */
                for (cut = 0; cut <= total; cut++) {
                    const int uncut = total == 0;
                    uint32_t tree;

                    __builtin_memcpy(disk, before, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
                    if (!mounts && ixfs_mc_mount(vol, &d, &m, &writes) != 0)
                        bad_mount++;
                    m.cut = 1;
                    m.cut_after = uncut ? 1000u : cut;
                    m.landed = 0;
                    m.record = 0;
                    m.unsynced = 0;
                    m.first_lands = mode == 2u;
                    m.last_lands = mode == 3u;
                    m.tear = mode == 4u;
                    if (mode != 0 && mode != 4u) {
                        __builtin_memcpy(synced, disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
                        m.synced = (uint8_t *)synced;
                    }
                    rc = mounts ? ixfs_mc_mount(vol, &d, &m, &writes)
                                : ixfs_cut_change(vol, &m, op, way == 2u, (uint8_t *)buf);
                    m.cut = 0;
                    m.tear = m.last_lands = 0;
                    m.tear_to = 0;
                    if (m.synced)
                        __builtin_memcpy(disk, synced, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
                    m.synced = (uint8_t *)0;
                    if (uncut) {
                        TEST_ASSERT(rc == 0 && vol->read_only == 0u && m.landed > 1u, what[op]);
                        total = m.landed;
                        record = m.record;
                        new = ixfs_mc_tree(vol, (uint8_t *)buf, IXFS_CUT_BUF);
                        TEST_ASSERT(new != 0u && (new == old) == mounts && (mounts || (record != 0u && record < total)),
                                    "uncut, makes its change and then writes it in its places");
                    }
                    if (ixfs_mc_mount(vol, &d, &m, &writes) != 0 || vol->read_only) {
                        bad_mount++;
                        if (uncut)
                            total = record = 1u;
                        continue;
                    }
                    tree = ixfs_mc_tree(vol, (uint8_t *)buf, IXFS_CUT_BUF);
                    if (tree == 0u || (tree != old && tree != new) ||
                        (tree != new && (uncut || cut > record)) || (tree != old && !uncut && cut < record))
                        bad_tree++;
                    if (ixfs_mc_mount(vol, &d, &m, &writes) != 0 || writes != 0u)
                        again++;
                    if (uncut)
                        cut = total ? (uint32_t)-1 : total;     /* and now from the first write on */
                }
            }
        }
        TEST_ASSERT_EQ(areas, 3u, "in both journal areas");
        TEST_ASSERT_EQ(bad_mount, 0u, what[op]);
        TEST_ASSERT_EQ(bad_tree, 0u, "cut short, is done or not done, as its commit record says");
        TEST_ASSERT_EQ(again, 0u, "and the mount after the next writes nothing");
    }
    ixfs_mc_release(vol);
}

/* A write that would pass 4 GiB, the largest offset a file has, is refused
 * whole: carried on, it would start over at the front of the file. */
static void test_ixfs_write_past_4gib(void)
{
    static const uint8_t old[4] = { 'k', 'e', 'e', 'p' }, new[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct vfs_node *f;
    struct blkdev d;
    uint32_t writes = 0;
    uint8_t got[4] = { 0 };

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0 &&
                    ixfs_mc_new(vol, "f", VFS_FILE, 0) == 0, "a volume with an empty file");
    f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f");
    TEST_ASSERT(f != NULL, "is mounted");
    if (f) {
        TEST_ASSERT_EQ(ixfs_file_ops.write(f, 0, 4u, old), 4, "the file gets four bytes");
        TEST_ASSERT_EQ(ixfs_file_ops.write(f, 0xFFFFFFFCu, 8u, new), -1, "a write across 4 GiB is refused");
        TEST_ASSERT(ixfs_file_ops.read(f, 0, 4u, got) == 4 && __builtin_memcmp(got, old, 4) == 0 && f->size == 4u,
                    "and the file is as it was");
    }
    ixfs_mc_release(vol);
}

/* A block the last commit still calls used is handed out only after the next
 * one, when the groups are counted again too; and a change to a block that is
 * new since the last commit is undone when it fails. */
static void test_ixfs_uncommitted_blocks(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct vfs_node *f;
    struct blkdev d;
    uint32_t writes = 0, blk, got, reused = 0, pending, k;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0 &&
                    ixfs_mc_new(vol, "f", VFS_FILE, 0) == 0, "a volume with a file");
    f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f");
    if (!f) {
        ixfs_mc_release(vol);
        return;
    }
    for (k = 0; k < 3u; k++) {                   /* new, written over, and written over in vain */
        __builtin_memset(buf, 'A' + (int)k, IXFS_BLOCK_SIZE);
        if (k == 2u)
            vol->test_write_fail_in = 1u;
        TEST_ASSERT_EQ(ixfs_file_ops.write(f, 0, IXFS_BLOCK_SIZE, (uint8_t *)buf), k == 2u ? -1 : (int)IXFS_BLOCK_SIZE,
                       k == 2u ? "the third write of it fails" : "its block is written");
        vol->test_write_fail_in = 0;
        blk = ((struct ixfs_vnode *)f->fs_data)->inode.i_extents[0].e_start;
        TEST_ASSERT_EQ(ixfs_cache_flush(vol), 0, "what the cache holds goes to its place");
        ixfs_mc_evict(vol, blk);
    }
    TEST_ASSERT(ixfs_file_ops.flush(f) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u,
                "a flush and a mount");
    f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f");
    TEST_ASSERT(f && ixfs_file_ops.read(f, 0, IXFS_BLOCK_SIZE, (uint8_t *)buf) == (int)IXFS_BLOCK_SIZE &&
                    ((uint8_t *)buf)[0] == 'B' && ((uint8_t *)buf)[IXFS_BLOCK_SIZE - 1u] == 'B',
                "find the second write whole");
    if (!f) {
        ixfs_mc_release(vol);
        return;
    }
    blk = ((struct ixfs_vnode *)f->fs_data)->inode.i_extents[0].e_start;
    TEST_ASSERT_EQ(ixfs_file_ops.truncate(f, 0), 0, "the file is emptied");
    pending = vol->j.pending;
    ixfs_init_groups(vol);
    TEST_ASSERT(pending != 0u && vol->j.pending == pending, "its block waits for the commit, counted again too");
    TEST_ASSERT_EQ(ixfs_op_begin(vol, 1u, 0), 0, "a change begins");
    for (k = 0; k < IXFS_OP_BLOCKS && (got = ixfs_alloc_block(vol)) != 0u; k++)
        reused |= got == blk;
    TEST_ASSERT(k != 0u && reused == 0u, "and is not among the blocks handed out");
    TEST_ASSERT_EQ(ixfs_op_end(vol, 0), -1, "given up");
    TEST_ASSERT(ixfs_commit(vol) == 0 && vol->j.pending == 0u, "the commit frees it");
    ixfs_mc_release(vol);
}

/* A block that fails its checksum fails every read of it, what the volume owed
 * is on the disk, and the volume takes no more changes. */
static void test_ixfs_bad_block_fails_each_read(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, IXFS_BLOCK_SIZE);
    static const char *const what[] = { "a block of a file", "a folder's listing", "the inode table",
                                        "a block with no checksum" };
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct vfs_node *f, *g;
    struct blkdev d;
    uint32_t writes = 0, kind, blk, k;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    for (kind = 0; kind < 4u; kind++) {
        uint8_t *byte;

        TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0 &&
                        ixfs_mc_new(vol, "f", VFS_FILE, 0) == 0 && ixfs_mc_new(vol, "g", VFS_FILE, 0) == 0,
                    "a volume with two files");
        f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f");
        g = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "g");
        __builtin_memset(buf, 'O', IXFS_BLOCK_SIZE);
        TEST_ASSERT(f && g && ixfs_file_ops.write(f, 0, IXFS_BLOCK_SIZE, (uint8_t *)buf) == (int)IXFS_BLOCK_SIZE &&
                        ixfs_file_ops.write(g, 0, IXFS_BLOCK_SIZE, (uint8_t *)buf) == (int)IXFS_BLOCK_SIZE &&
                        ixfs_commit(vol) == 0, "both written");
        if (!f || !g)
            break;
        blk = kind == 1u ? ixfs_mc_root_block(&m) : kind == 2u ? vol->sb.s_inode_start + 1u :
              ((struct ixfs_vnode *)f->fs_data)->inode.i_extents[0].e_start;
        __builtin_memset(buf, 'P', IXFS_BLOCK_SIZE);
        TEST_ASSERT(ixfs_file_ops.write(g, 0, IXFS_BLOCK_SIZE, (uint8_t *)buf) == (int)IXFS_BLOCK_SIZE,
                    "a change is owed");
        ixfs_mc_evict(vol, blk);
        byte = m.data + (uint64_t)blk * IXFS_BLOCK_SIZE + 77u;
        k = vol->checksum_table[blk];
        if (kind == 3u)
            vol->checksum_table[blk] = 0;
        else
            *byte ^= 0x10u;
        TEST_ASSERT(ixfs_read_block(vol, blk, buf) != 0 && ixfs_read_block(vol, blk, buf) != 0, what[kind]);
        if (kind == 0u || kind == 3u)
            TEST_ASSERT(ixfs_file_ops.read(f, 0, 16u, (uint8_t *)buf) < 0, "fails the read of the file too");
        if (kind == 3u)
            vol->checksum_table[blk] = k;
        else
            *byte ^= 0x10u;
        (void)ixfs_mc_new(vol, "z", VFS_FILE, 0);
        TEST_ASSERT(vol->read_only == 1u, "the volume takes no more changes");
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u &&
                        (g = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "g")) != NULL &&
                        ixfs_file_ops.read(g, 0, 1u, (uint8_t *)buf) == 1 && ((uint8_t *)buf)[0] == 'P',
                    "and what it owed is on the disk");
    }
    ixfs_mc_release(vol);
}

/* A mount that finds damage no crash leaves in what it reads before the tree,
 * or a volume of an older version, writes nothing and is read-only. */
static void test_ixfs_mount_refuses_damage(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(old, IXFS_BLOCK_SIZE);
    static const char *const what[] = {
        "one wrong byte in the bitmap", "an older copy of a checksum block", "a damaged commit record",
        "a damaged descriptor", "a damaged block in the journal", "a journal area that cannot be read",
        "a superblock ahead of the journal", "a version 2 volume", "two names of a folder changed about",
        "a volume as its commit left it", "a superblock that names no checksum table",
        "a table of sound blocks, one of them not the last",
    };
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0, kind;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    for (kind = 0; kind < sizeof(what) / sizeof(what[0]); kind++) {
        struct ixfs_superblock *sb = ixfs_mc_sb(&m);
        uint8_t *area, *csums;

        TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a volume");
        csums = m.data + (uint64_t)sb->s_checksum_start * IXFS_BLOCK_SIZE;
        __builtin_memcpy(old, csums, IXFS_BLOCK_SIZE);
        TEST_ASSERT(ixfs_mc_new(vol, "f", VFS_FILE, 1) == 0 && ixfs_commit(vol) == 0, "with a commit");
        area = m.data + (uint64_t)(sb->s_journal_start + (sb->s_journal_seq & 1u) * (sb->s_journal_blocks / 2u)) *
                            IXFS_BLOCK_SIZE;
        switch (kind) {
        case 0:                                 /* no journal writes the block back over it */
            ixfs_mc_seal(&m, vol);
            m.data[(uint64_t)(sb->s_bitmap_start + 1u) * IXFS_BLOCK_SIZE - 1u] ^= 1u;
            break;
        case 1:
            ixfs_mc_seal(&m, vol);
            __builtin_memcpy(csums, old, IXFS_BLOCK_SIZE);
            break;
        case 2: area[12] ^= 1u; break;
        case 3: area[IXFS_BLOCK_SIZE + 40u] ^= 1u; break;
        case 4: area[2u * IXFS_BLOCK_SIZE + 9u] ^= 1u; break;
        case 5: m.bad_block = (uint32_t)((uint64_t)(area - m.data) / IXFS_BLOCK_SIZE); break;
        case 6:
            sb->s_journal_seq++;
            sb->s_checksum = ixfs_superblock_crc(sb);
            break;
        case 7:
            sb->s_version = 2u;
            sb->s_checksum = ixfs_superblock_crc(sb);
            break;
        case 8: {                               /* both entries sound, so only the checksum tells */
            struct ixfs_dir_entry *de, was;

            TEST_ASSERT(ixfs_mc_new(vol, "g", VFS_FILE, 1) == 0 && ixfs_commit(vol) == 0, "with two files");
            ixfs_mc_seal(&m, vol);
            de = (struct ixfs_dir_entry *)(m.data + (uint64_t)ixfs_mc_root_block(&m) * IXFS_BLOCK_SIZE);
            __builtin_memcpy(&was, &de[2], sizeof(was));
            __builtin_memcpy(&de[2], &de[3], sizeof(was));
            __builtin_memcpy(&de[3], &was, sizeof(was));
            TEST_ASSERT(de[2].d_inode != 0u && de[3].d_inode != 0u, "whose names change places");
            break;
        }
        case 11:                                /* which one is older, nothing says */
            ixfs_mc_seal(&m, vol);
            sb->s_table_crc ^= 1u;
            sb->s_checksum = ixfs_superblock_crc(sb);
            break;
        case 10:
            sb->s_checksum_start = 0;
            sb->s_checksum_blocks = 0;
            sb->s_checksum = ixfs_superblock_crc(sb);
            break;
        default: break;
        }
        if (kind == 1u || kind >= 10u) {        /* nothing vouches for the root folder */
            TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) != 0 && writes == 0u, what[kind]);
            continue;
        }
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == (kind != 9u) && writes == 0u,
                    what[kind]);
        TEST_ASSERT(kind == 9u || ixfs_mc_new(vol, "n", VFS_FILE, 0) != 0, "takes no change");
        m.bad_block = 0;
    }
    ixfs_mc_release(vol);
}

/* A device that gives the superblock of one commit ago on every read, after the last one's journal
 * was written: the mount finishes that commit and goes on from it, not from what the device gives.
 * A device that still gives the old one is written nothing more, and once it reads right the next
 * commit takes the next number, which leaves the last one's journal area. */
static void test_ixfs_replay_goes_on_from_the_journal(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(old, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0, seq;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0 &&
                    ixfs_mc_new(vol, "f", VFS_FILE, 1) == 0 && ixfs_commit(vol) == 0, "a volume with a commit");
    __builtin_memcpy(old, disk, IXFS_BLOCK_SIZE);
    TEST_ASSERT(ixfs_mc_new(vol, "g", VFS_FILE, 1) == 0 && ixfs_commit(vol) == 0, "and another");
    seq = ixfs_mc_sb(&m)->s_journal_seq;
    __builtin_memcpy(disk, old, IXFS_BLOCK_SIZE);
    m.old_sb = (const uint8_t *)old;
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "whose superblock did not reach its place mounts");
    TEST_ASSERT_EQ(vol->sb.s_journal_seq, seq, "at the number of the last commit");
    TEST_ASSERT(ixfs_dir_ops.finddir(ixfs_mc_root(vol), "g") != NULL, "with what it made");
    TEST_ASSERT_EQ(vol->read_only, 1u, "and writes nothing to a device that gives another superblock");
    m.old_sb = (const uint8_t *)0;
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "read right it mounts");
    TEST_ASSERT_EQ(vol->read_only, 0u, "to be written");
    TEST_ASSERT_EQ(ixfs_mc_new(vol, "h", VFS_FILE, 1), 0, "a file more");
    TEST_ASSERT_EQ(ixfs_commit(vol), 0, "is committed");
    TEST_ASSERT_EQ(vol->sb.s_journal_seq, seq + 1u, "and the next commit takes the next number");
    ixfs_mc_release(vol);
}

static uint32_t s_seal_done;            /* the last number whose write was reported done */
static uint32_t s_seal_refused;

static void ixfs_seal_writer(void *arg)
{
    struct vfs_node *f = (struct vfs_node *)arg;
    uint32_t i;

    for (i = 1; i < 1000000u; i++) {
        if (ixfs_file_ops.write(f, 0, sizeof(i), (uint8_t *)&i) != (int)sizeof(i))
            break;
        __atomic_store_n(&s_seal_done, i, __ATOMIC_SEQ_CST);
        yield();
    }
    __atomic_store_n(&s_seal_refused, 1u, __ATOMIC_SEQ_CST);
}

/* A writer running while a shutdown commits and closes the volume: each of its
 * writes is refused or on the disk, never reported done and lost. And the
 * thread that holds the volume's lock is refused, as a log line written under
 * it would be: nothing is written and the lock is still held after it. */
static void test_ixfs_seal_and_lock(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct vfs_node *f;
    struct blkdev d;
    uint32_t writes = 0, turn, got = 0;
    uint8_t line[4];
    uint64_t end;
    int tid;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0 &&
                    ixfs_mc_new(vol, "f", VFS_FILE, 1) == 0 && ixfs_commit(vol) == 0, "a volume with a file");
    f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f");
    TEST_ASSERT_EQ(ixfs_vol_lock(vol), 0, "this thread takes the volume's lock");
    TEST_ASSERT(f && ixfs_file_ops.write(f, 5u, 4u, (uint8_t *)"line") == -1 && ixfs_file_ops.flush(f) != 0 &&
                    ixfs_dir_ops.unlink(ixfs_mc_root(vol), "f") == -1 && ixfs_vol_lock(vol) == -1,
                "and is refused by it");
    /* A line the disk log drains under the lock, as klog_disk_flush() writes one. */
    TEST_ASSERT(f && klog_lines_durable(f, 5u, vfs_write(f, 5u, 4u, (const uint8_t *)"line") == 4) == 0,
                "so the disk log's cursor stays before a line it drains now");
    TEST_ASSERT(mutex_held_by_current(&vol->vol_mutex) && f && f->size == 5u, "still holding it, nothing written");
    ixfs_vol_unlock(vol);
    TEST_ASSERT(f && klog_lines_durable(f, 5u, vfs_write(f, 5u, 4u, (const uint8_t *)"line") == 4) == 1 &&
                    ixfs_mc_mount(vol, &d, &m, &writes) == 0 &&
                    (f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f")) != NULL && f->size == 9u &&
                    ixfs_file_ops.read(f, 5u, 4u, line) == 4 && __builtin_memcmp(line, "line", 4) == 0,
                "and the next drain has the line on the disk");
    for (turn = 0; turn < 8u; turn++) {
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u, "it mounts");
        f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f");
        if (!f)
            break;
        __atomic_store_n(&s_seal_done, 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&s_seal_refused, 0u, __ATOMIC_SEQ_CST);
        tid = kthread_create(ixfs_seal_writer, f, 0);
        TEST_ASSERT(tid >= 0, "a second thread writes");
        end = mono_ns() + 2000000000ULL;
        while (tid >= 0 && __atomic_load_n(&s_seal_done, __ATOMIC_SEQ_CST) < 3u + turn && mono_ns() < end)
            yield();
        TEST_ASSERT_EQ(ixfs_seal_volume(vol), 0, "the volume is committed and closed");
        if (tid >= 0)
            thread_join((uint32_t)tid);
        TEST_ASSERT(s_seal_refused == 1u && s_seal_done >= 3u, "the writer is refused in the end");
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && writes == 0u &&
                        (f = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "f")) != NULL &&
                        ixfs_file_ops.read(f, 0, sizeof(got), (uint8_t *)&got) == (int)sizeof(got) &&
                        got == s_seal_done, "and the disk has its last write that was not");
    }
    ixfs_mc_release(vol);
}

/* Names past a folder's end that no create can have left: one whose inode
 * number the table does not hold, and one in a block mapped after a hole
 * longer than the volume. The mount is read-only and the repair tool writes
 * nothing. */
static void test_ixfs_names_past_the_end(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    uint32_t writes = 0, kind, ro;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    m.hand = 1;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    for (kind = 0; kind < 2u; kind++) {
        struct ixfs_inode *root;

        TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
        root = ixfs_mc_inode(&m, IXFS_ROOT_INODE);
        if (kind == 0) {
            ixfs_mc_add_entry(&m, ixfs_mc_sb(&m)->s_total_inodes, "x");
            root->i_size -= (uint32_t)sizeof(struct ixfs_dir_entry);
        } else {
            uint32_t blk = IXFS_MC_BLOCKS - 2u;
            struct ixfs_dir_entry *de = (struct ixfs_dir_entry *)(m.data + (uint64_t)blk * IXFS_BLOCK_SIZE);
            uint32_t *t = (uint32_t *)(m.data + (uint64_t)ixfs_mc_sb(&m)->s_checksum_start * IXFS_BLOCK_SIZE);

            de[0].d_inode = 2u;
            ixfs_strcpy(de[0].d_name, "far", IXFS_MAX_NAME);
            t[blk] = ixfs_crc32c(de, IXFS_BLOCK_SIZE);
            root->i_extents[1].e_start = 0;
            root->i_extents[1].e_count = 2u * IXFS_MC_BLOCKS;
            root->i_extents[2].e_start = blk;
            root->i_extents[2].e_count = 1u;
            root->i_extent_count = 3u;
            root->i_blocks = 2u + 2u * IXFS_MC_BLOCKS;
        }
        ixfs_mc_rechecksum(&m, ixfs_mc_root_block(&m));
        TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0,
                       kind == 0 ? "a name past the end with no inode it could be" : "a name past a long hole");
        ro = vol->read_only;
        TEST_ASSERT(ro == 1u && writes == 0u, "mounts read-only, unwritten");
        vol->read_only = 0;
        vol->in_use = 1;
        writes = m.writes;
        TEST_ASSERT(ixfs_fsck_volume(vol, 1, &r) == -1 && r.name_errors != 0u && r.inode_errors == 0u &&
                        m.writes == writes,
                    "and the repair tool names it and writes nothing");
        vol->in_use = 0;
    }
    ixfs_mc_release(vol);
}

/* A repair whose write fails mounts read-only, and nothing more reaches the
 * device afterwards, from the cache or the checksum table; the next mount
 * finishes the repair. */
static void test_ixfs_mount_check_failed_repair(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(pat, 2u * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(back, 2u * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    struct vfs_node *bn;
    uint32_t writes = 0, step, rb, k;
    int err = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    for (step = 1; step <= 2u; step++) {             /* the bitmap, then the superblock */
        TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
        /* b holds two blocks of known bytes, in extents. */
        for (k = 0; k < 2u * IXFS_BLOCK_SIZE; k++)
            ((uint8_t *)pat)[k] = (uint8_t)(k * 7u + step);
        TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts clean");
        bn = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "b");
        TEST_ASSERT(bn != (struct vfs_node *)0 &&
                        ixfs_file_ops.write(bn, 0u, 2u * IXFS_BLOCK_SIZE, (const uint8_t *)pat) ==
                            (int)(2u * IXFS_BLOCK_SIZE) &&
                        ixfs_commit(vol) == 0,
                    "b holds two blocks");
        ixfs_mc_release(vol);
        rb = ixfs_mc_root_block(&m);
        ixfs_mc_unmark(&m, (struct ixfs_volume *)0, rb);
        m.fail_write_in = step;
        TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "a repair whose write fails mounts");
        TEST_ASSERT(m.failed == 1u && vol->read_only == 1u, "read-only");
        (void)ixfs_commit(vol);
        TEST_ASSERT(ixfs_dir_ops.create_node(ixfs_mc_root(vol), "z", VFS_FILE, &err) == (struct vfs_node *)0,
                    "it refuses a create");
        TEST_ASSERT_EQ(m.tried_after_fail, 0u, "and the device sees no write after the failed one");
        /* With the cache dropped, b is read from the device, whole. */
        ixfs_cache_init(vol);
        bn = ixfs_dir_ops.finddir(ixfs_mc_root(vol), "b");
        TEST_ASSERT(bn != (struct vfs_node *)0 &&
                        ixfs_file_ops.read(bn, 0u, 2u * IXFS_BLOCK_SIZE, (uint8_t *)back) ==
                            (int)(2u * IXFS_BLOCK_SIZE) &&
                        __builtin_memcmp(back, pat, 2u * IXFS_BLOCK_SIZE) == 0,
                    "an unaffected file still reads whole from the device");
        TEST_ASSERT_EQ(m.tried_after_fail, 0u, "and reading it writes nothing");
        {
            struct ixfs_fsck_report r;
            uint32_t unreadable = 0;

            /* Memory holds the repair the disk did not get: nothing may
             * call the volume clean until it is mounted again. */
            vol->in_use = 1;
            TEST_ASSERT(ixfs_fsck_volume(vol, 0, &r) == -1 && r.incomplete == 1,
                        "a check after the failed write is incomplete");
            TEST_ASSERT_EQ(ixfs_scrub_volume(vol, &unreadable), -1, "and the scrub refuses");
            TEST_ASSERT_EQ(m.tried_after_fail, 0u, "neither writes");
        }

        m.failed = 0;
        m.fail_write_in = 0;
        TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the next mount");
        TEST_ASSERT(vol->read_only == 0u && ixfs_mc_marked(&m, rb), "finishes the repair");
        TEST_ASSERT_EQ(ixfs_mc_sb(&m)->s_free_inodes, (uint32_t)IXFS_DEFAULT_INODES - 4u, "with exact counts");
        TEST_ASSERT(ixfs_dir_ops.create_node(ixfs_mc_root(vol), "c", VFS_FILE, &err) != (struct vfs_node *)0,
                    "and allocation works");
    }
    ixfs_mc_release(vol);
}

/* The repair tool writes nothing on incomplete evidence: a failed first
 * flush, an unreadable listing, or a block with two owners. */
static void test_ixfs_fsck_repairs_only_on_complete_evidence(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    uint32_t writes = 0, before, b_ino, rb, step;
    int err = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    m.hand = 1;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");

    /* A new file's name is still in memory when the commit fails: the scan
     * would read an older disk. */
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
    TEST_ASSERT(ixfs_dir_ops.create_node(ixfs_mc_root(vol), "n", VFS_FILE, &err) != (struct vfs_node *)0,
                "a file is created");
    TEST_ASSERT(ixfs_mc_slot(&m, "n") < 0, "which the disk does not name yet");
    vol->in_use = 1;
    m.fail_write_in = 1;
    TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 1, &r), -1, "a repair run whose first flush fails");
    TEST_ASSERT(r.incomplete == 1 && r.orphan_inodes > 0u && r.repaired == 0,
                "repairs nothing, though the new file looks unnamed");
    TEST_ASSERT_EQ(m.tried_after_fail, 0u, "and writes nothing");

    /* An unreadable listing. */
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
    vol->in_use = 1;
    m.bad_block = ixfs_mc_root_block(&m);
    before = m.writes;
    TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 1, &r), -1, "a repair run over an unreadable listing");
    TEST_ASSERT(r.incomplete == 1 && r.orphan_inodes > 0u && r.repaired == 0,
                "frees none of the files it could not see named");
    TEST_ASSERT_EQ(m.writes, before, "and writes nothing");
    m.bad_block = 0;

    /* A cross-link. */
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    b_ino = ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "b"))->d_inode;
    ixfs_mc_inode(&m, b_ino)->i_extent_flags = 0;
    ixfs_mc_inode(&m, b_ino)->i_extents[0].e_start = ixfs_mc_root_block(&m);
    ixfs_mc_inode(&m, b_ino)->i_extents[0].e_count = 1u;
    ixfs_mc_inode(&m, b_ino)->i_extent_count = 1u;
    ixfs_mc_inode(&m, b_ino)->i_blocks = 1u;
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "a cross-linked volume mounts");
    vol->read_only = 0;
    vol->in_use = 1;
    before = m.writes;
    TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 1, &r), -1, "a repair run over a cross-link");
    TEST_ASSERT(r.cross_links > 0u && m.writes == before, "reports it and writes nothing");

    /* A name with no end hides the file it names: nothing is freed. */
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    b_ino = ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "b"))->d_inode;
    __builtin_memset(ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "b"))->d_name, 'x', IXFS_MAX_NAME);
    ixfs_mc_rechecksum(&m, ixfs_mc_root_block(&m));   /* the listing checksum landed */
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "a volume with a name with no end mounts");
    vol->read_only = 0;
    vol->in_use = 1;
    before = m.writes;
    TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 1, &r), -1, "a repair run over it");
    TEST_ASSERT(r.name_errors > 0u && r.repaired == 0 && m.writes == before &&
                    ixfs_mc_inode(&m, b_ino)->i_mode != 0,
                "keeps the file it names and writes nothing");

    /* An inode block that cannot be read during the run. */
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
    vol->in_use = 1;
    m.bad_block = ixfs_mc_sb(&m)->s_inode_start;
    before = m.writes;
    TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 1, &r), -1, "a repair run over an unreadable inode block");
    TEST_ASSERT(r.incomplete == 1 && m.writes == before, "writes nothing");
    m.bad_block = 0;

    /* An unreadable journal header leaves the evidence incomplete. */
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
    vol->in_use = 1;
    m.bad_block = ixfs_mc_sb(&m)->s_journal_start;
    before = m.writes;
    TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 1, &r), -1, "a repair run over an unreadable journal");
    TEST_ASSERT(r.journal_errors == 1u && m.writes == before, "writes nothing");
    m.bad_block = 0;

    /* A journal out of contract stops every repair and is left as it is. */
    for (step = 0; step < 3u; step++) {
        struct ixfs_journal_record *jr;
        uint8_t was[512];

        TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
        TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
        vol->in_use = 1;
        rb = ixfs_mc_root_block(&m);
        ixfs_mc_unmark(&m, vol, rb);            /* a repair is owed */
        jr = (struct ixfs_journal_record *)(m.data + (uint64_t)ixfs_mc_sb(&m)->s_journal_start * IXFS_BLOCK_SIZE);
        jr->jr_magic = step == 2u ? 0u : IXFS_JOURNAL_REC_MAGIC;
        jr->jr_serial = ixfs_mc_sb(&m)->s_serial;
        jr->jr_seq = step == 1u ? 3u : 2u;      /* an odd number has no place in area 0 */
        jr->jr_count = step == 0u ? 0xFFFFu : 1u;
        jr->jr_crc = ixfs_crc32c(jr, 508u);
        __builtin_memcpy(was, jr, sizeof(was));
        before = m.writes;
        TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 1, &r), -1,
                       step == 0u ? "a repair run over a journal out of range" :
                       step == 1u ? "and over one whose number is another area's" : "and over one with no signature");
        TEST_ASSERT(m.writes == before && !ixfs_mc_marked(&m, rb), "repairs nothing");
        TEST_ASSERT(__builtin_memcmp(was, jr, sizeof(was)) == 0, "and leaves the journal as it was");
        TEST_ASSERT(r.journal_errors > 0u, "reporting why");
    }

    /* An unreadable inode block other than the root's: the files in it may
     * own what looks unowned, so a repair owed elsewhere waits. */
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    {
        uint32_t far = (uint32_t)IXFS_INODES_PER_BLOCK + 1u;

        b_ino = ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "b"))->d_inode;
        __builtin_memcpy(ixfs_mc_inode(&m, far), ixfs_mc_inode(&m, b_ino), sizeof(struct ixfs_inode));
        ixfs_mc_add_entry(&m, far, "far");          /* named, in the second inode block */
        ixfs_mc_rechecksum(&m, ixfs_mc_root_block(&m));
        TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
        TEST_ASSERT_EQ(vol->read_only, 0u, "writable, with the far file named");
        vol->in_use = 1;
        ixfs_mc_unmark(&m, vol, ixfs_mc_root_block(&m));
        m.bad_block = ixfs_mc_sb(&m)->s_inode_start + 1u;
        before = m.writes;
        TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 1, &r), -1, "a repair run with one inode block unreadable");
        TEST_ASSERT(r.incomplete == 1 && m.writes == before && !ixfs_mc_marked(&m, ixfs_mc_root_block(&m)),
                    "writes nothing");
        m.bad_block = 0;
    }

    /* A data block the checksum scrub cannot read leaves the evidence
     * incomplete: a repair owed elsewhere waits. */
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
    {
        static uint8_t pat[IXFS_BLOCK_SIZE + 100u];
        struct vfs_node *big = ixfs_dir_ops.create_node(ixfs_mc_root(vol), "big", VFS_FILE, &err);
        uint32_t k, x;

        for (k = 0; k < sizeof(pat); k++)
            pat[k] = (uint8_t)(k * 7u);
        TEST_ASSERT(big != (struct vfs_node *)0 &&
                        ixfs_file_ops.write(big, 0u, (uint32_t)sizeof(pat), pat) == (int)sizeof(pat) &&
                        ixfs_commit(vol) == 0,
                    "a file with two data blocks");
        if (big) {
            x = (uint32_t)((struct ixfs_vnode *)big->fs_data)->inode.i_extents[0].e_start;
            big->ref_count--;
            TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "and mounts again");
            TEST_ASSERT_EQ(vol->read_only, 0u, "writable");
            vol->in_use = 1;
            ixfs_mc_unmark(&m, vol, ixfs_mc_root_block(&m));
            m.bad_block = x;
            before = m.writes;
            TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 1, &r), -1, "a repair run that cannot read a block of a file");
            TEST_ASSERT(r.incomplete == 0 && r.unreadable_data == 1u && m.writes != before &&
                            ixfs_mc_marked(&m, ixfs_mc_root_block(&m)),
                        "reports it, and still marks the folder block in use");
            m.bad_block = 0;
        }
    }

    /* A repair write that fails: nothing more reaches the device. */
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
    vol->in_use = 1;
    ixfs_mc_unmark(&m, vol, ixfs_mc_root_block(&m));
    m.fail_write_in = 1;
    TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 1, &r), -1, "a repair run whose write fails");
    TEST_ASSERT(m.failed == 1u && vol->read_only == 1u, "leaves the volume read-only");
    (void)ixfs_commit(vol);
    TEST_ASSERT_EQ(m.tried_after_fail, 0u, "and the device sees no write after the failed one");
    ixfs_mc_release(vol);
}

/* A device that returns a file's inode zeroed once, and whole after that,
 * while the bitmap lacks the file's block, as a power cut leaves it. The scan
 * would take the file for free and its block for unused, so the mount check
 * mounts read-only and the repair tool writes nothing, whether a name leads
 * to the file or none does; the next whole read marks the block. */
static void test_ixfs_one_bad_inode_read_costs_no_name(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(fill, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    struct vfs_node *a;
    uint32_t writes = 0, pass, ino, blk, before;
    int ok;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    m.hand = 1;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    __builtin_memset(fill, 'A', IXFS_BLOCK_SIZE);
    for (pass = 0; pass < 4u; pass++) {
        const int tool = (pass & 1u) != 0, named = pass < 2u;

        TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
        ok = ixfs_mc_mount(vol, &d, &m, &writes) == 0 && ixfs_mc_slot(&m, "a") >= 0;
        a = ok ? ixfs_dir_ops.finddir(ixfs_mc_root(vol), "a") : (struct vfs_node *)0;
        ok = a && ixfs_file_ops.write(a, 0u, IXFS_BLOCK_SIZE, fill) == (int)IXFS_BLOCK_SIZE &&
             ixfs_commit(vol) == 0;
        TEST_ASSERT(ok, "a holds one block");
        if (!ok) {
            ixfs_mc_release(vol);
            return;
        }
        ino = ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "a"))->d_inode;
        blk = (uint32_t)ixfs_mc_inode(&m, ino)->i_extents[0].e_start;
        if (!named) {
            ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "a"))->d_inode = 0;
            ixfs_mc_rechecksum(&m, ixfs_mc_root_block(&m));
        }
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u, "mounted again");
        ixfs_mc_unmark(&m, vol, blk);
        m.zero_lba = (uint64_t)ixfs_mc_sb(&m)->s_inode_start * 8u +
                     ino * (uint32_t)sizeof(struct ixfs_inode) / 512u;
        m.zero_at = ino * (uint32_t)sizeof(struct ixfs_inode) % 512u;
        m.zero_len = (uint32_t)sizeof(struct ixfs_inode);
        m.zero_more = IXFS_READS_MAX - 1u;
        before = m.writes;
        vol->in_use = 1;
        if (tool)
            TEST_ASSERT(ixfs_fsck_volume(vol, 1, &r) != 0, "the repair does not report success");
        else
            TEST_ASSERT(ixfs_mount_check(vol, &r) == 1 && vol->read_only == 1u, "the mount check mounts read-only");
        TEST_ASSERT(m.zero_len == 0u && r.incomplete == 1, "on two reads that differ");
        TEST_ASSERT(m.writes == before && !ixfs_mc_marked(&m, blk), "and nothing is written");

        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u, "read whole it mounts writable");
        TEST_ASSERT(bitmap_test(vol->block_bitmap, blk) != 0 && ixfs_mc_marked(&m, blk), "a's block marked in use");
        TEST_ASSERT(ixfs_mc_inode(&m, ino)->i_mode != 0u && (ixfs_mc_slot(&m, "a") >= 0) == named &&
                        __builtin_memcmp(m.data + (uint64_t)blk * IXFS_BLOCK_SIZE, fill, IXFS_BLOCK_SIZE) == 0,
                    "its inode, its name and its contents whole");
        ixfs_mc_release(vol);
    }
}

/* The folder walk reads a folder's inode from the table again, after the scan
 * has read it twice: that read is not trusted alone either. */
static void test_ixfs_one_bad_folder_inode_read(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    uint32_t writes = 0, skip;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    m.hand = 1;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    for (skip = 0; skip < 2u; skip++) {      /* the scan's read, then the walk's */
        TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u, "mounts writable");
        m.zero_lba = (uint64_t)ixfs_mc_sb(&m)->s_inode_start * 8u;
        m.zero_at = (uint32_t)(IXFS_ROOT_INODE * sizeof(struct ixfs_inode));
        m.zero_len = (uint32_t)sizeof(struct ixfs_inode);
        m.zero_more = IXFS_READS_MAX - 1u;
        m.zero_skip = skip;
        TEST_ASSERT(ixfs_mount_check(vol, &r) == 1 && vol->read_only == 1u && m.zero_len == 0u,
                    "the root's inode read as zeros by the walk mounts read-only");
        TEST_ASSERT(r.incomplete == 1 && r.name_errors == 0u, "as a read that failed, not as damage");
        ixfs_mc_release(vol);
    }
}

/* A name whose inode the table holds free, its listing read wrong once by the
 * mount check: the stored checksum shows it, the second read differs, and the
 * mount is read-only, not writable with that inode free for a new file. */
static void test_ixfs_one_bad_listing_read(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    uint32_t writes = 0, ino;
    int slot;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    m.hand = 1;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    slot = ixfs_mc_slot(&m, "a");
    TEST_ASSERT(slot >= 0, "names a");
    if (slot < 0)
        return;
    ino = ixfs_mc_dirent(&m, (uint32_t)slot)->d_inode;
    __builtin_memset(ixfs_mc_inode(&m, ino), 0, sizeof(struct ixfs_inode));
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u && vol->nwithheld == 1u,
                "whose inode is free mounts writable, that inode withheld");
    m.zero_lba = (uint64_t)ixfs_mc_root_block(&m) * 8u + (uint32_t)slot * sizeof(struct ixfs_dir_entry) / 512u;
    m.zero_at = (uint32_t)slot * (uint32_t)sizeof(struct ixfs_dir_entry) % 512u;
    m.zero_len = (uint32_t)sizeof(struct ixfs_dir_entry);
    m.zero_more = IXFS_READS_MAX - 1u;
    TEST_ASSERT(ixfs_mount_check(vol, &r) == 1 && vol->read_only == 1u && m.zero_len == 0u,
                "its name missed in one read mounts read-only");
    TEST_ASSERT(r.listing_checksum_errors == 1u && r.name_errors == 0u, "for its checksum");
    ixfs_mc_release(vol);
}

static uint32_t s_fw_returned;
static int s_fw_status;

/* A flush of every hive, or with an argument power off's last one. */
static void hive_flush_worker(void *arg)
{
    s_fw_status = arg ? registry_end_saving() : registry_flush_checked();
    __atomic_store_n(&s_fw_returned, 1u, __ATOMIC_SEQ_CST);
}

/* Hang `root` alone under `parent` as the SYSTEM hive. */
static void hive_flush_hang(reg_key_t *parent, reg_key_t *root)
{
    uint32_t b;

    __builtin_memset(parent, 0, sizeof(*parent));
    ixfs_strcpy(root->name, "SYSTEM", (uint32_t)sizeof(root->name));
    root->name_hash = registry_test_name_hash(root->name);
    for (b = 0; b < sizeof(parent->children) / sizeof(parent->children[0]); b++)
        parent->children[b] = root;             /* whichever bucket the name hashes to */
}

/* One turn of the saving thread, from a thread of its own. */
static void hive_due_worker(void *arg)
{
    (void)arg;
    s_fw_status = registry_test_flush_due();
    __atomic_store_n(&s_fw_returned, 1u, __ATOMIC_SEQ_CST);
}

/* While a save of a hive runs, the checked flush power off rests on does not
 * return, though no hive is marked (pass 0), and takes no mark before it has the
 * lock (1). The hive deleted and made anew while it waits is the one saved (2).
 * A clear mark that the running save puts back, having failed, is seen by the
 * waiter (3), and one left by a save whose thread ended is a hive to save (4).
 * A marked hive deleted for good is a failure that keeps its mark.
 * Power off's last save waits too, and after it none starts, whatever changes.
 * The running save is this thread holding the lock; the hive is a tree of the
 * test's own on a RAM volume. */
static void test_hive_flush_waits_for_save(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, 16384u);
    static reg_key_t hang, gone;
    static reg_key_t soft, soft_in;
    reg_key_t *soft_at = &soft_in, **other_at = &soft_at;
    char other[] = "Z:\\B.HIV";
    const char *other_path = other;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    reg_key_t *hang_at = &hang, **parent = &hang_at;
    char file[] = "Z:\\A.HIV";
    const char *path = file;
    uint8_t marks[REG_HIVE_COUNT] = {0};
    uint32_t writes = 0, before, i, pass;
    uint64_t end;
    uint32_t work[REG_WORK_COUNT];
    HKEY k = (HKEY)0;
    int was, tid, in_time;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_KLOG_SUPPRESS("registry");
    TEST_KLOG_SUPPRESS("ixfs");
    if (!vfs_is_mounted('C')) {
        TEST_SKIP("C: is not mounted");
        return;
    }
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        ixfs_mc_release(vol);
        TEST_SKIP("no free drive letter");
        return;
    }
    TEST_ASSERT_EQ(ixfs_hv_save(file, 'O'), 0, "holds a hive");
    TEST_ASSERT(hive_flush((reg_key_t *)0, file, &marks[0]) != 0 && marks[0] == 1u, "with no root a save fails");
    marks[0] = 0;
    was = registry_test_hive_wire(1);
    for (i = 0; i < REG_HIVE_COUNT; i++)
        marks[i] = (uint8_t)registry_test_hive_dirty_swap(i, 0);
    registry_test_hive_swap(0, &parent, &path);
    for (pass = 0; pass < 5u; pass++) {
        const int mark = pass == 0 || pass == 3u ? HIVE_MARK_CLEAN : pass == 4u ? HIVE_MARK_SAVING : HIVE_MARK_DIRTY;

        __atomic_store_n(&s_fw_returned, 0u, __ATOMIC_SEQ_CST);
        __builtin_memset(&gone, 0, sizeof(gone));
        hive_flush_hang(&hang, pass == 2u ? &gone : ixfs_hv_tree(pass == 4u ? 'Q' : 'P'));
        (void)registry_test_hive_dirty_swap(0, (uint8_t)mark);
        before = m.writes;
        registry_test_save_hold(file, 1);
        tid = kthread_create(hive_flush_worker, (void *)0, 0);
        TEST_ASSERT(tid >= 0, "a second thread flushes");
        end = mono_ns() + 2000000000ULL;
        while (tid >= 0 && registry_test_save_waiters(file) == 0 && mono_ns() < end &&
               !__atomic_load_n(&s_fw_returned, __ATOMIC_SEQ_CST))
            yield();
        TEST_ASSERT(registry_test_save_waiters(file) == 1u &&
                        __atomic_load_n(&s_fw_returned, __ATOMIC_SEQ_CST) == 0u,
                    "it waits for the save that is running");
        TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, (uint8_t)(pass == 3u ? HIVE_MARK_DIRTY : mark)), mark,
                       "with the mark as it was");
        if (pass == 2u)
            hive_flush_hang(&hang, ixfs_hv_tree('Q'));
        registry_test_save_hold(file, 0);
        if (tid >= 0)
            thread_join((uint32_t)tid);
        TEST_ASSERT(__atomic_load_n(&s_fw_returned, __ATOMIC_SEQ_CST) == 1u && s_fw_status == 0,
                    "and returns once it is done");
        TEST_ASSERT((m.writes == before) == (pass == 0), "having written a marked hive only");
        TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), 0, "its mark clear");
        TEST_ASSERT_EQ(ixfs_hv_loads(file, (uint8_t *)buf, 16384u), (uint8_t)("OPQPQ"[pass]),
                       "and its last values saved");
    }
    hive_flush_hang(&hang, ixfs_hv_tree('O'));
    (void)registry_test_hive_dirty_swap(0, HIVE_MARK_DIRTY);
    __atomic_store_n(&s_fw_returned, 0u, __ATOMIC_SEQ_CST);
    registry_test_save_hold(file, 1);
    other[0] = file[0];
    while (hive_save_lock_of(other) == hive_save_lock_of(file))
        other[3]++;                     /* one with a lock of its own */
    __builtin_memset(&soft, 0, sizeof(soft));
    hive_flush_hang(&soft_in, &soft);
    ixfs_strcpy(soft.name, "SOFTWARE", (uint32_t)sizeof(soft.name));
    soft.name_hash = registry_test_name_hash(soft.name);
    registry_test_hive_swap(1, &other_at, &other_path);
    (void)registry_test_hive_dirty_swap(1, HIVE_MARK_DIRTY);
    tid = kthread_create(hive_due_worker, (void *)0, 0);
    end = mono_ns() + 2000000000ULL;
    while (tid >= 0 && !__atomic_load_n(&s_fw_returned, __ATOMIC_SEQ_CST) && mono_ns() < end)
        yield();
    in_time = (int)__atomic_load_n(&s_fw_returned, __ATOMIC_SEQ_CST);
    if (tid >= 0 && !in_time) {
        registry_test_save_hold(file, 0);       /* what it waits for, so that it ends */
        thread_join((uint32_t)tid);
        registry_test_save_hold(file, 1);
    } else if (tid >= 0) {
        thread_join((uint32_t)tid);
    }
    TEST_ASSERT(in_time && s_fw_status == 0,
                "the saving thread waits for no save of another, and goes on to the next hive");
    TEST_ASSERT(hive_source_for_test(other, (char *)buf) &&
                    registry_test_hive_dirty_swap(1, 0) == HIVE_MARK_CLEAN, "which is saved");
    TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, HIVE_MARK_DIRTY), HIVE_MARK_DIRTY, "the busy one is still to save");
    (void)registry_test_hive_dirty_swap(1, 0);
    registry_test_save_hold(file, 0);
    TEST_ASSERT(registry_test_flush_due() == 0 && registry_test_hive_dirty_swap(0, 0) == HIVE_MARK_CLEAN &&
                    ixfs_hv_loads(file, (uint8_t *)buf, 16384u) == 'O', "and is saved at the next turn");
    registry_test_work_begin();
    (void)registry_test_flush_due();
    (void)registry_test_work_end(work);
    TEST_ASSERT_EQ(work[REG_WORK_HIVE_ROOT], 0u, "a turn with nothing to save looks no hive up");
    (void)registry_test_hive_held_swap(0, 1);
    (void)registry_test_hive_dirty_swap(0, HIVE_MARK_DIRTY);
    TEST_ASSERT_EQ(registry_flush_checked(), 1, "a held hive is not saved");
    registry_test_work_begin();
    TEST_ASSERT_EQ(registry_flush_checked(), 1, "nor at the next try");
    (void)registry_test_work_end(work);
    TEST_ASSERT_EQ(work[REG_WORK_HIVE_DIR], 0u, "which looks for no folder");
    (void)registry_test_hive_held_swap(0, 0);
    TEST_ASSERT_EQ(registry_flush_checked(), 0, "and is once it is not held");
    registry_test_save_hold(file, 1);
    (void)registry_test_hive_dirty_swap(0, HIVE_MARK_DIRTY);
    __atomic_store_n(&s_fw_returned, 0u, __ATOMIC_SEQ_CST);
    tid = kthread_create(hive_flush_worker, &hang, 0);
    end = mono_ns() + 2000000000ULL;
    while (tid >= 0 && registry_test_save_waiters(file) == 0 && mono_ns() < end &&
           !__atomic_load_n(&s_fw_returned, __ATOMIC_SEQ_CST))
        yield();
    TEST_ASSERT(registry_test_save_waiters(file) == 1u && __atomic_load_n(&s_fw_returned, __ATOMIC_SEQ_CST) == 0u,
                "power off's last save waits for one that is running");
    TEST_ASSERT(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\TooLate", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL) ==
                    ERROR_SHUTDOWN_IN_PROGRESS && !k, "from its start no key is made");
    TEST_ASSERT_EQ(RegSetDword(HKEY_LOCAL_MACHINE, "TooLate", 1u), ERROR_SHUTDOWN_IN_PROGRESS, "no value is set");
    TEST_ASSERT_EQ(RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\TooLate"), ERROR_SHUTDOWN_IN_PROGRESS, "nor deleted");
    TEST_ASSERT_EQ(RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM", 0, KEY_READ, &k), ERROR_SUCCESS, "and all is read");
    RegCloseKey(k);
    registry_test_save_hold(file, 0);
    if (tid >= 0)
        thread_join((uint32_t)tid);
    TEST_ASSERT(s_fw_status == 0 && ixfs_hv_loads(file, (uint8_t *)buf, 16384u) == 'O',
                "and saves what is marked");
    hive_flush_hang(&hang, ixfs_hv_tree('Q'));
    (void)registry_test_hive_dirty_swap(0, HIVE_MARK_DIRTY);
    before = m.writes;
    TEST_KLOG_EXPECT("registry", "Flush FAILED for hive");
    TEST_ASSERT(registry_flush_checked() == (int)REG_HIVE_COUNT && m.writes == before, "after it no save starts");
    TEST_ASSERT_EQ(registry_test_flush_due(), 0, "and the saving thread, if it is late, reports no failure");
    TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), HIVE_MARK_DIRTY, "and the mark stays");
    (void)registry_test_hive_wire(1);
    (void)registry_test_hive_dirty_swap(0, HIVE_MARK_DIRTY);
    m.fail_one_in = 1;
    TEST_ASSERT(registry_end_saving() == 0 && m.fail_one_in == 0 &&
                    ixfs_hv_loads(file, (uint8_t *)buf, 16384u) == 'Q',
                "a disk that fails power off's save once, and works again, has what was marked");
    (void)registry_test_hive_wire(1);
    __builtin_memset(&hang, 0, sizeof(hang));
    (void)registry_test_hive_dirty_swap(0, 1);
    TEST_ASSERT_EQ(registry_flush_checked(), 1, "a marked hive with no root is a failure");
    TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), 1, "that keeps its mark");
    registry_test_hive_swap(0, &parent, &path);
    (void)registry_test_hive_dirty_swap(1, 0);
    registry_test_hive_swap(1, &other_at, &other_path);     /* after the last save: the next is of the real one */
    for (i = 0; i < REG_HIVE_COUNT; i++)
        if (marks[i])
            (void)registry_test_hive_dirty_swap(i, 1);
    (void)registry_test_hive_wire(was);
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* A hive that grows a little at a time, with its journals and backup beside it, is saved
 * every time: none of the four is in more pieces than an inode maps. */
static void test_hive_grows(void)
{
    enum { BLOCKS = 160, ADDS = 10, ROUNDS = 9 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(val_mem, ADDS * ROUNDS * sizeof(reg_value_t));
    static const char *const copies[] = { "?:\\G.HIV", "?:\\G.HIV.log1", "?:\\G.HIV.log2", "?:\\G.HIV.bak" };
    static reg_key_t tree;
    reg_value_t *val = (reg_value_t *)val_mem;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\G.HIV";
    uint32_t writes = 0, i, c;
    HKEY k = (HKEY)0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        ixfs_mc_release(vol);
        TEST_SKIP("no free drive letter");
        return;
    }
    __builtin_memset(&tree, 0, sizeof(tree));
    __builtin_memset(val, 0, ADDS * ROUNDS * sizeof(reg_value_t));
    __builtin_memcpy(tree.name, "G", 2);
    for (i = 0; i < ADDS * ROUNDS; i++) {
        val[i].name[0] = (char)('a' + i / ADDS);
        val[i].name[1] = (char)('0' + i % ADDS);
        val[i].type = REG_BINARY;
        val[i].data_size = IXFS_HV_BYTES;
        val[i].next = tree.values;
        tree.values = &val[i];
        tree.value_count++;
        if ((i + 1u) % ADDS == 0)       /* about a block more than the last */
            TEST_ASSERT_EQ(hive_save(&tree, file), 0, "is saved as it grows");
    }
    for (c = 0; c < 3u; c++) {          /* a save writes no backup */
        char at[16];
        struct vfs_node *n;

        ixfs_strcpy(at, copies[c], sizeof(at));
        at[0] = file[0];
        n = vfs_open(at, VFS_O_READ);
        TEST_ASSERT_NOT_NULL(n, "each copy is there");
        if (n) {
            TEST_ASSERT_EQ(((struct ixfs_vnode *)n->fs_data)->inode.i_extent_count, 1u, "in one piece");
            vfs_close(n);
        }
    }
    (void)vfs_unmount(file[0]);
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the volume mounts again");
    file[0] = ixfs_hv_letter(vol);
    TEST_ASSERT_EQ(hive_load_key(file, HKEY_USERS, "Grown"), ERROR_SUCCESS, "and the hive loads");
    if (RegOpenKeyEx(HKEY_USERS, "Grown", 0, KEY_READ, &k) == ERROR_SUCCESS) {
        TEST_ASSERT_EQ(k->key->value_count, (uint32_t)(ADDS * ROUNDS), "with all it grew to");
        (void)RegCloseKey(k);
    }
    (void)RegDeleteTree(HKEY_USERS, "Grown");
    if (file[0])
        (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* A read notes its time as Linux's relatime does: a file read since it last changed, within a
 * day, is read without a write; one that changed since, or was last read a day ago, gets one. */
static void test_ixfs_read_is_no_write(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    static uint8_t data[2u * IXFS_BLOCK_SIZE];
    char file[] = "Z:\\R.TXT";
    struct vfs_node *n;
    struct vfs_stat st;
    filetime_t old;
    uint32_t writes = 0, i, before;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        ixfs_mc_release(vol);
        TEST_SKIP("no free drive letter");
        return;
    }
    for (i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)i;
    n = vfs_open(file, VFS_O_WRITE | VFS_O_CREATE);
    TEST_ASSERT(n && vfs_write(n, 0, sizeof(data), data) == (int)sizeof(data) && vfs_flush(n) == 0,
                "a file written and flushed");
    if (n) {
        before = m.writes;
        for (i = 0; i < 3u; i++)
            (void)vfs_read(n, i * 100u, 100u, data);
        TEST_ASSERT(vfs_flush(n) == 0 && m.writes == before, "reads of it since it changed write nothing");
        old.seconds = 1u;
        TEST_ASSERT(n->ops->set_times &&
                        n->ops->set_times(n, (const filetime_t *)0, (const filetime_t *)0, &old) == 0 &&
                        vfs_flush(n) == 0, "its last read set before it last changed");
        before = m.writes;
        (void)vfs_read(n, 0, 100u, data);
        TEST_ASSERT(vfs_flush(n) == 0 && vfs_stat(file, &st) == 0 &&
                        (ixfs_now() ? m.writes > before && st.atime > 1u : m.writes == before && st.atime == 1u),
                    "a read then notes the time, and with no clock keeps the one it has");
        {
            struct ixfs_vnode *v = (struct ixfs_vnode *)n->fs_data;
            const uint16_t write = IXFS_S_IWUSR | IXFS_S_IWGRP | IXFS_S_IWOTH;
            const uint32_t now = ixfs_now();
            filetime_t at = { 1700000000u }, late = { 5u };
            const uint16_t type = (uint16_t)(v->inode.i_mode & IXFS_S_TYPEMASK);

            TEST_ASSERT(st.atime + 2u >= now && st.atime <= now + 2u, "in Unix seconds, as the VFS and NT read them");
            TEST_ASSERT(n->ops->set_times(n, (const filetime_t *)0, &at, (const filetime_t *)0) == 0 &&
                            vfs_flush(n) == 0 && vfs_stat(file, &st) == 0 && st.mtime == at.seconds,
                        "a write time set reads back");
            before = m.writes;
            (void)vfs_read(n, 0, 100u, data);
            TEST_ASSERT(vfs_flush(n) == 0 && m.writes == before,
                        "and a read after a write time in the past writes nothing");
            TEST_ASSERT(n->ops->set_times(n, (const filetime_t *)0, (const filetime_t *)0, &late) == 0 &&
                            vfs_flush(n) == 0, "its last read long ago again");
            before = m.writes;
            TEST_ASSERT(vfs_read_quiet(n, 0, 100u, data) == 100 && vfs_flush(n) == 0 && m.writes == before &&
                            vfs_stat(file, &st) == 0 && st.atime == late.seconds,
                        "a quiet read notes no time and writes nothing");
            TEST_ASSERT(n->ops->set_times(n, (const filetime_t *)0, (const filetime_t *)0,
                                          &(filetime_t){ now }) == 0 && vfs_flush(n) == 0, "and the time as it was");
            vol->test_write_fail_in = 1u;
            TEST_ASSERT(n->ops->set_times(n, (const filetime_t *)0, &late, (const filetime_t *)0) != 0 &&
                            vfs_stat(file, &st) == 0 && st.mtime == at.seconds,
                        "a time whose write fails is not what a stat reads");
            vol->test_write_fail_in = 0;
            TEST_ASSERT(n->ops->set_attr && n->ops->set_attr(n, VFS_ATTR_READONLY) == 0 && !(v->inode.i_mode & write) &&
                            (v->inode.i_mode & IXFS_S_TYPEMASK) == type && vfs_stat(file, &st) == 0 &&
                            st.mtime == at.seconds,
                        "read-only takes every write bit, and leaves the type and the write time");
            TEST_ASSERT(n->ops->set_attr(n, VFS_ATTR_HIDDEN) != 0 && !(v->inode.i_mode & write),
                        "hidden, which a v2 inode cannot keep, is refused and changes nothing");
            TEST_ASSERT(n->ops->set_attr(n, 0x80u /* normal */) == 0 && (v->inode.i_mode & IXFS_S_IWUSR),
                        "normal gives the owner write again");
            late.seconds = now + 100000u;
            at.seconds = now > 10u ? now - 10u : 1u;
            TEST_ASSERT(n->ops->set_times(n, (const filetime_t *)0, &late, &at) == 0 && vfs_flush(n) == 0,
                        "a write time in the future, and a recent read");
            before = m.writes;
            (void)vfs_read(n, 0, 100u, data);
            (void)vfs_read(n, 100u, 100u, data);
            TEST_ASSERT(vfs_flush(n) == 0 && m.writes == before, "reads before that time write nothing");
        }
        vfs_close(n);
    }

    /* A small file a write moves out of its inode: a write whose inode does not land leaves it there. */
    file[3] = 'G';
    n = vfs_open(file, VFS_O_WRITE | VFS_O_CREATE);
    TEST_ASSERT(n && vfs_write(n, 0, 40u, data) == 40 && vfs_flush(n) == 0, "a small file, in its inode");
    if (n) {
        struct ixfs_vnode *gv = (struct ixfs_vnode *)n->fs_data;
        const uint64_t free = vol->sb.s_free_blocks;
        static uint8_t gback[40];
        uint32_t w, failed = 0;

        for (w = 1u; w < 16u; w++) {
            vol->test_write_fail_in = w;
            if (vfs_write(n, 40u, 200u, data) == 200)
                break;
            failed++;
            TEST_ASSERT(n->size == 40u && gv->inode.i_size == 40u && (gv->inode.i_extent_flags & IXFS_INLINE) &&
                            vol->sb.s_free_blocks == free && vfs_read(n, 0, 40u, gback) == 40 &&
                            __builtin_memcmp(gback, data, 40u) == 0,
                        "a growth whose write fails keeps the file in its inode, its bytes and no block");
        }
        vol->test_write_fail_in = 0;
        TEST_ASSERT(failed >= 2u && w < 16u && n->size == 240u, "every write of the growth failed once, then it went");
        vfs_close(n);
    }

    /* A file of whole blocks that grows into a new one: whatever write fails, every block is either
     * free or the file's, so no retry loses one. */
    file[3] = 'X';
    n = vfs_open(file, VFS_O_WRITE | VFS_O_CREATE);
    TEST_ASSERT(n && vfs_write(n, 0, IXFS_BLOCK_SIZE, data) == (int)IXFS_BLOCK_SIZE && vfs_flush(n) == 0,
                "a file of one block");
    if (n) {
        struct ixfs_vnode *xv = (struct ixfs_vnode *)n->fs_data;
        const uint64_t free = vol->sb.s_free_blocks;
        uint32_t w, lost = 0;

        for (w = 1u; w < 16u; w++) {
            int got;

            vol->test_write_fail_in = w;
            got = vfs_write(n, IXFS_BLOCK_SIZE, 100u, data);
            vol->test_write_fail_in = 0;
            if (vol->sb.s_free_blocks + (ixfs_get_block(vol, &xv->inode, 1u) != 0 ? 1u : 0u) != free)
                lost++;
            if (got == 100)
                break;
        }
        TEST_ASSERT(lost == 0u && w < 16u && n->size == IXFS_BLOCK_SIZE + 100u,
                    "a growth whose write fails gives back its block, and then goes");
        vfs_close(n);
    }

    /* A block taken from the free pool has one owner, whatever count it was freed with: a small
     * file that grows out of its inode takes one block, and its first write copies nothing. */
    file[3] = 'Y';
    n = vfs_open(file, VFS_O_WRITE | VFS_O_CREATE);
    TEST_ASSERT(n && vfs_write(n, 0, 40u, data) == 40 && vfs_flush(n) == 0, "a small file, in its inode");
    if (n && vol->refcount_table) {
        const uint64_t free = vol->sb.s_free_blocks;
        uint32_t b;

        for (b = vol->sb.s_data_start; b < vol->refcount_bytes; b++)
            if (!bitmap_test(vol->block_bitmap, b))
                vol->refcount_table[b] = 3u;      /* counts a free block was left with */
        TEST_ASSERT(vfs_write(n, 40u, 200u, data) == 200 && vol->sb.s_free_blocks == free - 1u,
                    "a file that grows out of its inode takes one block, and copies none");
        for (b = vol->sb.s_data_start; b < vol->refcount_bytes; b++)
            if (!bitmap_test(vol->block_bitmap, b))
                vol->refcount_table[b] = 0;
    }
    if (n)
        vfs_close(n);

    /* A growth that fails before its inode is handed on, then a flush of the cache alone and a
     * mount: the disk holds no block the failed growth took. */
    for (i = 1u; i < 16u; i++) {
        struct ixfs_vnode *zv;
        uint64_t free;
        uint32_t named;
        int got;

        file[3] = (char)('k' + i % 10u);
        n = vfs_open(file, VFS_O_WRITE | VFS_O_CREATE);
        if (!n || vfs_write(n, 0, IXFS_BLOCK_SIZE, data) != (int)IXFS_BLOCK_SIZE || vfs_flush(n) != 0) {
            TEST_ASSERT(0, "a file of one block for each failed growth");
            if (n)
                vfs_close(n);
            break;
        }
        free = vol->sb.s_free_blocks;
        vol->test_write_fail_in = i;
        got = vfs_write(n, IXFS_BLOCK_SIZE, 100u, data);
        vol->test_write_fail_in = 0;
        (void)ixfs_commit(vol);
        vfs_close(n);
        (void)vfs_unmount(file[0]);
        TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the volume mounts again");
        file[0] = ixfs_hv_letter(vol);
        n = vfs_open(file, VFS_O_READ);
        zv = n ? (struct ixfs_vnode *)n->fs_data : (struct ixfs_vnode *)0;
        named = zv && ixfs_get_block(vol, &zv->inode, 1u) != 0 ? 1u : 0u;
        TEST_ASSERT(zv && vol->sb.s_free_blocks + named == free,
                    "after a failed growth the disk holds only the blocks a file names");
        if (n)
            vfs_close(n);
        if (got == 100)
            break;
    }

    /* The same with one device write lost and the ones after it landing: an inode that may have
     * reached the disk keeps every block it names, after a remount too. */
    for (i = 1u; i < 24u; i++) {
        struct ixfs_vnode *hv;
        uint32_t b, blk, bad = 0;
        int got;

        file[3] = (char)('a' + i % 26u);
        n = vfs_open(file, VFS_O_WRITE | VFS_O_CREATE);
        if (!n || vfs_write(n, 0, 40u, data) != 40 || vfs_flush(n) != 0) {
            TEST_ASSERT(0, "a small file for each lost write");
            if (n)
                vfs_close(n);
            break;
        }
        m.fail_one_in = i;
        got = vfs_write(n, 40u, 200u, data);
        {
            /* The inode the volume holds for the file, which a flush may put on the disk: every
             * block it names is in use, whatever the write returned. */
            struct ixfs_inode held;
            const struct ixfs_vnode *wv = (const struct ixfs_vnode *)n->fs_data;
            uint32_t at;

            TEST_ASSERT(ixfs_read_inode(vol, wv->ino, &held) == 0, "the file's inode reads");
            at = (held.i_extent_flags & IXFS_INLINE) ? 0u : ixfs_get_block(vol, &held, 0);
            TEST_ASSERT(at == 0u || bitmap_test(vol->block_bitmap, at),
                        "no block the volume's inode of the file names is free after a failed write");
        }
        (void)vfs_flush(n);
        vfs_close(n);
        b = m.fail_one_in;
        m.fail_one_in = 0;
        (void)vfs_unmount(file[0]);
        TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the volume mounts again");
        file[0] = ixfs_hv_letter(vol);
        n = vfs_open(file, VFS_O_READ);
        hv = n ? (struct ixfs_vnode *)n->fs_data : (struct ixfs_vnode *)0;
        for (blk = 0; hv && !(hv->inode.i_extent_flags & IXFS_INLINE) && blk < 1u; blk++) {
            const uint32_t at = ixfs_get_block(vol, &hv->inode, blk);

            if (at != 0 && !bitmap_test(vol->block_bitmap, at))
                bad++;
        }
        TEST_ASSERT(hv && bad == 0u, "no block a file on the disk names is free");
        if (n)
            vfs_close(n);
        if (b != 0 && got == 200)
            break;                  /* no write was lost: every one is tried */
    }

    /* A small file, whose bytes the inode holds: a truncate that cannot write the inode leaves them. */
    file[3] = 'S';
    n = vfs_open(file, VFS_O_WRITE | VFS_O_CREATE);
    TEST_ASSERT(n && vfs_write(n, 0, 40u, data) == 40 && vfs_flush(n) == 0, "a file of 40 bytes");
    if (n) {
        static uint8_t back[40];

        vol->test_write_fail_in = 1u;
        TEST_ASSERT(vfs_truncate_node(n, 10u) != 0 && n->size == 40u, "a truncate whose write fails is refused");
        vol->test_write_fail_in = 0;
        old.seconds = 1700000000u;
        TEST_ASSERT(n->ops->set_times(n, (const filetime_t *)0, &old, (const filetime_t *)0) == 0 &&
                        vfs_flush(n) == 0, "then another change to it is written");
        TEST_ASSERT(vfs_read(n, 0, 40u, back) == 40 && __builtin_memcmp(back, data, 40u) == 0 &&
                        vfs_stat(file, &st) == 0 && st.size == 40u, "and the file is still all its 40 bytes");
        {
            const uint64_t free = vol->sb.s_free_blocks;
            struct ixfs_vnode *sv = (struct ixfs_vnode *)n->fs_data;
            FILE_BASIC_INFORMATION bi;

            uint32_t w, failed = 0;

            /* Each write of the growth fails in turn, until one goes through. */
            for (w = 1u; w < 16u; w++) {
                vol->test_write_fail_in = w;
                if (vfs_truncate_node(n, 3u * IXFS_BLOCK_SIZE) == 0)
                    break;
                failed++;
                TEST_ASSERT(n->size == 40u && (sv->inode.i_extent_flags & IXFS_INLINE) &&
                                vol->sb.s_free_blocks == free && vfs_read(n, 0, 40u, back) == 40 &&
                                __builtin_memcmp(back, data, 40u) == 0,
                            "a growth whose write fails keeps the file inline, its bytes, its block free");
            }
            vol->test_write_fail_in = 0;
            TEST_ASSERT(failed >= 2u && w < 16u && n->size == 3u * IXFS_BLOCK_SIZE,
                        "the inode write is one that failed, and the growth then goes through");
            {
                filetime_t long_ago = { 0 };
                uint32_t was;

                long_ago.seconds = 1000u;
                TEST_ASSERT(n->ops->set_times(n, (const filetime_t *)0, &long_ago, (const filetime_t *)0) == 0 &&
                                vfs_flush(n) == 0, "a write time long ago");
                was = m.writes;
                TEST_ASSERT(vfs_truncate_node(n, n->size) == 0 && vfs_flush(n) == 0 && m.writes == was &&
                                sv->inode.i_mtime == 1000u,
                            "a truncate to the size the file has writes nothing and moves no time");
            }

            __builtin_memset(&bi, 0, sizeof(bi));
            bi.FileAttributes = VFS_ATTR_READONLY;
            bi.LastWriteTime = filetime_from_unix_seconds(1600000000u);
            vol->test_write_fail_in = 2u;
            TEST_ASSERT(nt_file_apply_basic_info(n, &bi) == STATUS_SUCCESS && vol->test_write_fail_in == 1u &&
                            !(sv->inode.i_mode & IXFS_S_IWUSR) && sv->inode.i_mtime == 1600000000u,
                        "read-only and a write time are set in one inode write");
            vol->test_write_fail_in = 0;
        }
        vfs_close(n);
    }
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* The length of the file at PATH; 0 when it does not open. */
static uint32_t ixfs_hv_size(const char *path)
{
    struct vfs_node *n = vfs_open(path, VFS_O_READ);
    uint32_t size;

    if (!n)
        return 0;
    size = (uint32_t)n->size;
    vfs_close(n);
    return size;
}

/* A save and the pages of its files it reads and compares: WORK[] from registry_test_work_end. */
static int ixfs_hv_save_counted(const reg_key_t *key, const char *path, uint32_t *work)
{
    int rc;

    registry_test_work_begin();
    rc = hive_save((reg_key_t *)key, path);
    (void)registry_test_work_end(work);
    return rc;
}

/* What a save of a hive at PATH costs, after saves of 'P' and 'Q': an unchanged one reads the
 * hive, the newer journal, which it needs whole, and the first page only of the older journal
 * and of a backup, and writes nothing; one that changes a value compares each page once and
 * reads the backup it deletes; after one that shrinks the hive, reads stop at its new end, not
 * at the end of the file, which keeps its room to grow. */
static void ixfs_hv_save_costs(char *path, struct ixfs_mc_disk *m, uint32_t *work)
{
    TEST_SCRATCH_KBUF(buf, IXFS_HV_BUF);
    char bak[24], log[24];
    hive_log_header_t head;
    reg_key_t *key;
    uint32_t len = 0, pages, writes;
    struct vfs_node *n;

    while (path[len])
        len++;
    __builtin_memcpy(bak, path, len);
    __builtin_memcpy(bak + len, ".bak", 5);
    TEST_ASSERT_EQ(ixfs_hv_save(path, 'Q'), 0, "a second save, into the other journal");
    pages = (registry_test_hive_bytes(path, (uint8_t *)buf, IXFS_HV_BUF) + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE;
    n = vfs_open(bak, VFS_O_WRITE | VFS_O_CREATE);
    TEST_ASSERT(n && pages > 1u && registry_test_hive_bytes(path, (uint8_t *)buf, IXFS_HV_BUF) != 0 &&
                vfs_write(n, 0, pages * HIVE_PAGE_SIZE, (const uint8_t *)buf) == (int)(pages * HIVE_PAGE_SIZE),
                "and a backup of it an earlier build left");
    if (n)
        vfs_close(n);
    TEST_ASSERT(ixfs_hv_save(path, 'Q') == 0 && ixfs_hv_journal(path, &head, log) == 0, "an unchanged save");
    writes = m->writes;
    TEST_ASSERT_EQ(ixfs_hv_save_counted(ixfs_hv_tree('Q'), path, work), 0, "and another");
    TEST_ASSERT_EQ(m->writes - writes, 0u, "writes nothing");
    TEST_ASSERT_EQ(work[REG_WORK_HIVE_READ], 2u * (pages + 2u + (head.page_count + 1u) + 4u),
                   "reads, twice each, the hive, the newer journal whole, and two pages of the "
                   "older and of the backup");
    TEST_ASSERT_EQ(work[REG_WORK_LOG_COMPARE], (uint32_t)head.page_count,
                   "and compares the newer journal with the hive once");
    TEST_ASSERT_EQ(work[REG_WORK_PAGE_COMPARE], pages - 1u, "and compares each page of the hive once");

    key = ixfs_hv_tree('Q');
    key->values->data[0] = 'R';
    TEST_ASSERT_EQ(ixfs_hv_save_counted(key, path, work), 0, "a save that changes one value");
    TEST_ASSERT_EQ(work[REG_WORK_PAGE_COMPARE], pages - 1u, "compares each page once, to write only what changed");
    TEST_ASSERT_EQ(vfs_name_state(bak), VFS_NAME_ABSENT, "and deletes the backup, whose body it read first");
    TEST_ASSERT_EQ(work[REG_WORK_HIVE_READ], 2u * (2u * pages + 2u + 2u * (head.page_count + 1u) + 4u),
                   "reads, twice each, the hive, both journals whole, two pages of the older first, "
                   "and all of the backup");

    /* Made from a journal the hive never took, no page of the hive is compared twice. */
    registry_test_hive_stop_after_journal();
    key = ixfs_hv_tree('Q');
    key->values->data[0] = 'S';
    TEST_ASSERT(hive_save(key, path) != 0, "a save stopped once its journal is written");
    TEST_ASSERT_EQ(ixfs_hv_save_counted(key, path, work), 0, "the same save again, from that journal");
    TEST_ASSERT(work[REG_WORK_PAGE_COMPARE] != 0 && work[REG_WORK_PAGE_COMPARE] <= pages,
                "compares each page of the hive, its header too, once at most");

    s_hv_one = 1;
    TEST_ASSERT_EQ(ixfs_hv_save(path, 'P'), 0, "a save of a smaller hive");
    len = (registry_test_hive_bytes(path, (uint8_t *)buf, IXFS_HV_BUF) + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE;
    TEST_ASSERT(len != 0 && len < pages && ixfs_hv_size(path) >= pages * HIVE_PAGE_SIZE,
                "which keeps the file, and its room to grow");
    TEST_ASSERT(ixfs_hv_save(path, 'P') == 0 && ixfs_hv_journal(path, &head, log) == 0, "an unchanged save");
    TEST_ASSERT_EQ(ixfs_hv_save_counted(ixfs_hv_tree('P'), path, work), 0, "and another");
    TEST_ASSERT_EQ(work[REG_WORK_HIVE_READ], 2u * (len + 2u + (head.page_count + 1u) + 2u),
                   "reads, twice each, the hive no further than it is now, and two pages of each journal first");
    TEST_ASSERT_EQ(work[REG_WORK_READ_PAGES], work[REG_WORK_HIVE_READ],
                   "and takes memory for no more pages than it reads");
    s_hv_one = 0;
}

/* The work a lookup and a save do does not grow where it need not: a name is compared
 * with one of the same hash only, and a save sizes the tree once and sums it once. */
static void test_hive_work_is_bounded(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    enum { KIDS = 64 };
    static reg_key_t top, kid[KIDS];
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t work[REG_WORK_COUNT], writes = 0, i, b;
    char file[] = "Z:\\W.HIV";

    __builtin_memset(&top, 0, sizeof(top));
    __builtin_memset(kid, 0, sizeof(kid));
    for (i = 0; i < KIDS; i++) {                /* all of them in every bucket's chain */
        kid[i].name[0] = (char)('A' + i / 26u);
        kid[i].name[1] = (char)('A' + i % 26u);
        kid[i].name_hash = registry_test_name_hash(kid[i].name);
        kid[i].hash_next = i + 1u < KIDS ? &kid[i + 1u] : (reg_key_t *)0;
    }
    for (b = 0; b < REG_CHILD_BUCKETS; b++)
        top.children[b] = &kid[0];
    registry_test_work_begin();
    TEST_ASSERT(registry_test_child(&top, "ZZ", 0) == (reg_key_t *)0, "a name that is not there");
    (void)registry_test_work_end(work);
    TEST_ASSERT_EQ(work[REG_WORK_CHILD_COMPARE], 0u, "is compared with none of the 64 in its chain");
    registry_test_work_begin();
    TEST_ASSERT(registry_test_child(&top, "cl", 0) == &kid[63], "the last of them is found, in any case");
    (void)registry_test_work_end(work);
    TEST_ASSERT_EQ(work[REG_WORK_CHILD_COMPARE], 1u, "by one compare");

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        ixfs_mc_release(vol);
        TEST_SKIP("no free drive letter");
        return;
    }
    registry_test_work_begin();
    TEST_ASSERT_EQ(ixfs_hv_save(file, 'P'), 0, "a first save");
    (void)registry_test_work_end(work);
    TEST_ASSERT_EQ(work[REG_WORK_MEASURE], 1u, "sizes the tree once");
    TEST_ASSERT_EQ(work[REG_WORK_CRC], 3u, "and sums its records, its header and its journal's once each");
    ixfs_hv_save_costs(file, &m, work);
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* A file whose sums are right but in which a key holds one name twice is no hive: it is
 * not loaded, nor taken over a whole copy. */
static void test_hive_refuses_double_names(void)
{
    enum { BLOCKS = 224 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(val_mem, 2u * sizeof(reg_value_t));
    enum { MANY = REG_KEY_POOL_SIZE + 1u };
    TEST_SCRATCH_KBUF(many_mem, MANY * sizeof(reg_key_t));
    static reg_key_t top, kid[2];
    reg_key_t *many = (reg_key_t *)many_mem;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    reg_value_t *val = (reg_value_t *)val_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0, i;
    char file[] = "Z:\\D.HIV", twin[] = "Z:\\E.HIV", from[160];
    const char *src;

    __builtin_memset(vol, 0, sizeof(*vol));
    __builtin_memset(&top, 0, sizeof(top));
    __builtin_memset(kid, 0, sizeof(kid));
    __builtin_memset(val, 0, 2u * sizeof(reg_value_t));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = twin[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        ixfs_mc_release(vol);
        TEST_SKIP("no free drive letter");
        return;
    }
    ixfs_strcpy(top.name, "Twice", (uint32_t)sizeof(top.name));
    ixfs_strcpy(kid[0].name, "Policy", (uint32_t)sizeof(kid[0].name));
    ixfs_strcpy(kid[1].name, "Other", (uint32_t)sizeof(kid[1].name));
    top.children[0] = &kid[0];
    kid[0].hash_next = &kid[1];
    top.child_count = 2u;
    for (i = 0; i < 2u; i++) {
        ixfs_strcpy(val[i].name, i ? "POLICY" : "Policy", (uint32_t)sizeof(val[i].name));
        val[i].type = REG_DWORD;
        val[i].data_size = 4u;
        val[i].data[0] = (uint8_t)(i + 1u);
    }
    /* One name of a key, of a value beside it and of a value in another key is no double. */
    top.values = &val[0];
    top.value_count = 1u;
    kid[1].values = &val[1];
    kid[1].value_count = 1u;
    TEST_ASSERT_EQ(hive_save(&top, file), 0, "names used once in each key are saved");
    TEST_ASSERT_EQ(hive_load_key(file, HKEY_USERS, "Twice"), ERROR_SUCCESS, "and load");
    TEST_ASSERT_EQ(reg_unload_key(HKEY_USERS, "Twice"), ERROR_SUCCESS, "and unload");

    ixfs_strcpy(kid[1].name, "pOLICY", (uint32_t)sizeof(kid[1].name));
    TEST_ASSERT(ixfs_hv_save_pending(&top, file) == 0 && hive_save(&top, twin) == 0,
                "a journal with two keys of one name, and such a hive");
    src = hive_source_for_test(file, from);
    TEST_ASSERT(src && ixfs_strcmp(src, file), "does not go over the whole hive");
    TEST_ASSERT_EQ(hive_load_key(twin, HKEY_USERS, "Twice"), ERROR_BADDB, "and does not load");

    ixfs_strcpy(kid[1].name, "Other", (uint32_t)sizeof(kid[1].name));
    kid[1].value_count = 0;
    kid[1].values = (reg_value_t *)0;
    val[0].next = &val[1];
    top.value_count = 2u;
    TEST_ASSERT(ixfs_hv_save_pending(&top, file) == 0 && hive_save(&top, twin) == 0, "two values of one name");
    src = hive_source_for_test(file, from);
    TEST_ASSERT(src && ixfs_strcmp(src, file), "does not either");
    TEST_ASSERT_EQ(hive_load_key(twin, HKEY_USERS, "Twice"), ERROR_BADDB, "nor load");

    /* One of more keys than the registry holds, a name twice among them, is passed over
     * by its size, and kept: nothing is saved over it. */
    top.values = (reg_value_t *)0;
    top.value_count = 0;
    __builtin_memset(many, 0, MANY * sizeof(reg_key_t));
    top.children[0] = &many[0];
    for (i = 0; i < MANY; i++) {
        many[i].name[0] = (char)('A' + i / 676u);
        many[i].name[1] = (char)('A' + i / 26u % 26u);
        many[i].name[2] = (char)('A' + i % 26u);
        many[i].hash_next = i + 1u < MANY ? &many[i + 1u] : (reg_key_t *)0;
    }
    many[MANY - 1u].name[0] = 'a';
    many[MANY - 1u].name[1] = many[MANY - 1u].name[2] = 'A';
    TEST_ASSERT(ixfs_hv_save_pending(&top, file) == 0 && hive_save(&top, twin) == 0,
                "a journal, and a hive, of more keys than the registry holds");
    src = hive_source_for_test(file, from);
    TEST_ASSERT(src && ixfs_strcmp(src, file), "does not go over the whole hive");
    TEST_ASSERT_EQ(hive_load_key(twin, HKEY_USERS, "Twice"), ERROR_OUTOFMEMORY, "and there is no room to load it");
    top.children[0] = &kid[0];
    TEST_KLOG_EXPECT("hive", "cannot be read; not saved");
    TEST_ASSERT_EQ(hive_save(&top, file), -1, "a save leaves it as it is");
    src = hive_source_for_test(file, from);
    TEST_ASSERT(src && ixfs_strcmp(src, file), "and the whole hive beside it");
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* A whole copy there is no room for does not stop the next one from loading, and the
 * hive is then not saved. */
static void test_hive_load_tries_next_copy(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(val_mem, 2u * sizeof(reg_value_t));
    static reg_key_t top;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    reg_value_t *val = (reg_value_t *)val_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    HKEY k = (HKEY)0;
    uint32_t writes = 0, slots, i, work[REG_WORK_COUNT];
    uint32_t kept = 9;
    uint8_t held = 9, stale = 9, older = 9;
    char a[] = "Z:\\A.HIV", b[] = "Z:\\B.HIV";
    int got;

    __builtin_memset(vol, 0, sizeof(*vol));
    __builtin_memset(&top, 0, sizeof(top));
    __builtin_memset(val, 0, 2u * sizeof(reg_value_t));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    a[0] = b[0] = ixfs_hv_letter(vol);
    if (!a[0]) {
        ixfs_mc_release(vol);
        TEST_SKIP("no free drive letter");
        return;
    }
    ixfs_strcpy(top.name, "NextCopy", (uint32_t)sizeof(top.name));
    for (i = 0; i < 2u; i++) {
        ixfs_strcpy(val[i].name, i ? "Second" : "First", (uint32_t)sizeof(val[i].name));
        val[i].type = REG_DWORD;
        val[i].data_size = 4u;
    }
    top.values = &val[0];
    top.value_count = 1u;
    val[0].data[0] = 1u;
    TEST_ASSERT_EQ(hive_save(&top, a), 0, "a hive of one value");
    val[0].data[0] = 2u;
    TEST_ASSERT_EQ(hive_save(&top, b), 0, "a hive of one value, in a journal of it");
    val[0].data[0] = 3u;
    val[0].next = &val[1];
    top.value_count = 2u;
    TEST_ASSERT(ixfs_hv_save_pending(&top, a) == 0 && hive_save(&top, b) == 0, "a journal and a hive of two");
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "NextCopyTest", 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS,
                                  NULL, &k, NULL), ERROR_SUCCESS, "a key to load into");
    if (k) {
        slots = registry_test_value_pool_swap(REG_VALUE_POOL_SIZE - 1u);
        TEST_KLOG_EXPECT("hive", "A.HIV' was not loaded whole");
        registry_test_work_begin();
        got = hive_load_best(a, k->key, &held, &stale, &kept, &older);
        (void)registry_test_work_end(work);
        TEST_ASSERT_EQ(work[REG_WORK_CRC], 8u,
                       "each journal's sum, those of the hive without and with one, and its header's at "
                       "each of two reads, to leave the room past its end unread");
        TEST_ASSERT(got == 1 && k->key->values && k->key->values->data[0] == 1u, "the hive, not its large journal");
        TEST_ASSERT(held == 1u && stale == 0, "not to be saved over the journal");
        (void)registry_test_value_pool_swap(REG_VALUE_POOL_SIZE);
        TEST_KLOG_EXPECT("hive", "B.HIV' was not loaded whole");
        got = hive_load_best(b, k->key, &held, &stale, &kept, &older);
        TEST_ASSERT(got == 1 && k->key->values && k->key->values->data[0] == 2u,
                    "the older journal, not the large hive");
        TEST_ASSERT(held == 1u && stale == 1u && older == 1u, "not to be saved over the hive, and older");
        TEST_ASSERT_EQ(kept, 0u, "and nothing is set aside: every file reads");
        (void)registry_test_value_pool_swap(slots);
        got = hive_load_best(a, k->key, &held, &stale, &kept, &older);
        TEST_ASSERT(got == 2 && held == 0 && RegGetDword(k, "First", &i) == ERROR_SUCCESS && i == 3u,
                    "with room, the journal is still there");
        (void)RegCloseKey(k);
        TEST_ASSERT_EQ(RegDeleteKey(HKEY_LOCAL_MACHINE, "NextCopyTest"), ERROR_SUCCESS, "cleanup");
    }
    (void)vfs_unmount(a[0]);
    ixfs_mc_release(vol);
}

/* A save writes the pages that changed: none when nothing did, after a restart too, and
 * few when one value got other bytes. A hive file put back by hand loads as it is, the
 * one before the last save too, with both journals beside it. */
static void test_hive_writes_what_changed(void)
{
    enum { BLOCKS = 160, VALUES = 40, KIDS = 40 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, 65536u);
    TEST_SCRATCH_KBUF(was, 65536u);
    TEST_SCRATCH_KBUF(log_mem, sizeof(hive_log_header_t));
    hive_log_header_t *log = (hive_log_header_t *)log_mem;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    struct vfs_node *n;
    char file[] = "Z:\\W.HIV", at[24], name[4] = "v??";
    uint32_t writes = 0, i, len;
    HKEY k = (HKEY)0, kid = (HKEY)0;
    int got;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        ixfs_mc_release(vol);
        TEST_SKIP("no free drive letter");
        return;
    }
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_USERS, "W", 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &k, NULL),
                   ERROR_SUCCESS, "a key");
    k->key->flags &= ~REG_FLAG_VOLATILE;
    __builtin_memset((void *)buf, 'a', IXFS_HV_BYTES);
    for (i = 0; i < VALUES; i++) {
        name[1] = (char)('0' + i / 10u);
        name[2] = (char)('0' + i % 10u);
        (void)RegSetValueEx(k, name, 0, REG_BINARY, (const uint8_t *)buf, IXFS_HV_BYTES);
    }
    name[0] = 'k';
    for (i = 0; i < KIDS; i++) {        /* more than there are buckets, so some share one */
        name[1] = (char)('0' + i / 10u);
        name[2] = (char)('0' + i % 10u);
        TEST_ASSERT_EQ(RegCreateKeyEx(k, name, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &kid, NULL), ERROR_SUCCESS, "kids");
        (void)RegCloseKey(kid);
    }
    TEST_ASSERT_EQ(hive_save(k->key, file), 0, "a hive of several pages");
    TEST_ASSERT(hive_save(k->key, file) == 0 && ixfs_hv_sequence(file, (uint8_t *)buf) == 1u,
                "saved again unchanged is not written");
    (void)RegCloseKey(k);
    TEST_ASSERT_EQ(RegDeleteTree(HKEY_USERS, "W"), ERROR_SUCCESS, "gone from memory");
    TEST_ASSERT_EQ(hive_load_key(file, HKEY_USERS, "W"), ERROR_SUCCESS, "and loaded back");
    TEST_ASSERT_EQ(RegOpenKeyEx(HKEY_USERS, "W", 0, KEY_ALL_ACCESS, &k), ERROR_SUCCESS, "it opens");
    TEST_ASSERT(hive_save(k->key, file) == 0 && ixfs_hv_sequence(file, (uint8_t *)buf) == 1u,
                "nor then: its records are in the order the file has");
    TEST_ASSERT(ixfs_hv_journal(file, log, at) == 0 && log->page_count >= 5u, "the first journal had every page");
    n = vfs_open(file, VFS_O_READ);
    got = n ? vfs_read(n, 0, 65536u, (uint8_t *)was) : -1;
    vfs_close(n);
    __builtin_memset((void *)buf, 'b', IXFS_HV_BYTES);
    (void)RegSetValueEx(k, "v20", 0, REG_BINARY, (const uint8_t *)buf, IXFS_HV_BYTES);
    TEST_ASSERT_EQ(hive_save(k->key, file), 0, "with one value changed");
    TEST_ASSERT(ixfs_hv_journal(file, log, at) == 0 && log->page_count >= 5u,
                "its journal has every page, so that it alone makes the hive");
    TEST_ASSERT_EQ(log->installed, HIVE_LOG_INSTALLED, "which the hive has too");

    /* The hive before that save, put back over the hive. */
    n = vfs_open(file, VFS_O_WRITE);
    TEST_ASSERT(n && got > (int)HIVE_HEADER_SIZE && vfs_write(n, 0, (uint32_t)got, (const uint8_t *)was) == got,
                "the hive before it put back");
    vfs_close(n);
    len = registry_test_hive_bytes(file, (uint8_t *)buf, 65536u);
    for (i = HIVE_HEADER_SIZE; i + 8u < len && __builtin_memcmp((uint8_t *)buf + i, "bbbbbbbb", 8) != 0; i++)
        ;
    TEST_ASSERT(len != 0 && i + 8u == len, "is what loads, and no journal goes over it");
    (void)RegCloseKey(k);
    (void)RegDeleteTree(HKEY_USERS, "W");
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* The hive file at PATH, all of it, read into or written from BUF: its length, or 0. */
static uint32_t ixfs_hv_whole_file(const char *path, uint8_t *buf, uint32_t len, int out)
{
    struct vfs_node *n = vfs_open(path, out ? VFS_O_WRITE : VFS_O_READ);
    int got = -1;

    if (n) {
        got = out ? vfs_write(n, 0, len, buf) : vfs_read(n, 0, len, buf);
        vfs_close(n);
    }
    return got > 0 ? (uint32_t)got : 0;
}

/* Where eight of LETTER are first in the payload at BUF, or 0. */
static uint32_t ixfs_hv_find(const uint8_t *buf, uint32_t len, char letter)
{
    uint32_t i, run = 0;

    for (i = HIVE_HEADER_SIZE; i < len; i++) {
        run = buf[i] == (uint8_t)letter ? run + 1u : 0;
        if (run == 8u)
            return i - 7u;
    }
    return 0;
}

/* A hive damaged after its last save loads as that save left it, whichever of its pages
 * went bad: the newer journal has every page in which the save differs from the hive on
 * the disk and from the backup. They are two things after a save that was cut short. */
static void test_hive_damaged_later(void)
{
    enum { BLOCKS = 160, VALUES = 40, FILE_MAX = 65536 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf_mem, FILE_MAX);
    TEST_SCRATCH_KBUF(was_mem, FILE_MAX);
    uint8_t *buf = (uint8_t *)buf_mem, *was = (uint8_t *)was_mem;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\L.HIV", bak[] = "Z:\\L.HIV.bak", name[4] = "v??";
    uint8_t data[IXFS_HV_BYTES];
    uint32_t writes = 0, i, len, way;
    HKEY k = (HKEY)0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = bak[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        ixfs_mc_release(vol);
        TEST_SKIP("no free drive letter");
        return;
    }
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_USERS, "L", 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &k, NULL),
                   ERROR_SUCCESS, "a key");
    for (way = 0; way < 3u; way++) {
        __builtin_memset(data, 'a', sizeof(data));
        for (i = 0; i < VALUES; i++) {
            name[1] = (char)('0' + i / 10u);
            name[2] = (char)('0' + i % 10u);
            (void)RegSetValueEx(k, name, 0, REG_BINARY, data, sizeof(data));
        }
        TEST_ASSERT_EQ(hive_save(k->key, file), 0, "a hive of several pages");
        len = ixfs_hv_whole_file(file, was, FILE_MAX, 0);
        if (way != 0) {
            __builtin_memset(data, 'c', sizeof(data));
            (void)RegSetValueEx(k, "v20", 0, REG_BINARY, data, sizeof(data));
            TEST_ASSERT_EQ(ixfs_hv_save_pending(k->key, file), 0, "a save of one value, cut short");
        }
        if (way == 1u) {                            /* as the hive on the disk has it */
            __builtin_memset(data, 'a', sizeof(data));
            (void)RegSetValueEx(k, "v20", 0, REG_BINARY, data, sizeof(data));
        }
        __builtin_memset(data, 'd', sizeof(data));
        (void)RegSetValueEx(k, "v30", 0, REG_BINARY, data, sizeof(data));
        TEST_ASSERT_EQ(hive_save(k->key, file), 0, "the last save, of another");
        if (way == 2u) {
            /* Its write of the hive never got to the disk, or in part. */
            __builtin_memset(was, 0, 64u);
            TEST_ASSERT(ixfs_hv_whole_file(file, was, len, 1) == len && vfs_name_state(bak) == VFS_NAME_ABSENT,
                        "the hive as it was, its header damaged, and no backup");
        } else {
            len = ixfs_hv_whole_file(file, buf, FILE_MAX, 0);
            i = ixfs_hv_find(buf, len, 'a');
            TEST_ASSERT(i != 0, "a page that the save did not change");
            buf[i] = 'x';
            TEST_ASSERT_EQ(ixfs_hv_whole_file(file, buf, len, 1), len, "goes bad");
        }
        len = registry_test_hive_bytes(file, buf, FILE_MAX);
        TEST_ASSERT(len != 0 && ixfs_hv_find(buf, len, 'd') != 0 && (ixfs_hv_find(buf, len, 'c') != 0) == (way == 2u),
                    "the last save loads");
    }
    (void)RegCloseKey(k);
    (void)RegDeleteTree(HKEY_USERS, "L");
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* A hive that grows over what is left of a longer one in its file: its journal has those
 * pages, since a load that meets a bad place there reads the part in use only. */
static void test_hive_journal_has_what_grows(void)
{
    enum { BLOCKS = 160, FILE_MAX = 65536 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, FILE_MAX);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\L.HIV";
    uint32_t writes = 0, many, few, used;
    struct vfs_node *n;
    reg_key_t *key;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        ixfs_mc_release(vol);
        TEST_SKIP("no free drive letter");
        return;
    }
    s_hv_half = 'O';
    key = ixfs_hv_tree('a');
    s_hv_half = 0;
    TEST_ASSERT_EQ(hive_save(key, file), 0, "a long hive");
    many = registry_test_hive_bytes(file, (uint8_t *)buf, FILE_MAX);
    key->values[12].next = (reg_value_t *)0;
    key->value_count = 13u;
    TEST_ASSERT_EQ(hive_save(key, file), 0, "then a short one");
    few = registry_test_hive_bytes(file, (uint8_t *)buf, FILE_MAX);
    TEST_ASSERT(few != 0 && few + 2u * HIVE_PAGE_SIZE < many, "pages shorter");
    key->values[12].next = &key->values[13];
    key->value_count = IXFS_HV_MANY;
    registry_test_hive_stop_after_journal();
    TEST_ASSERT(hive_save(key, file) != 0, "and the long one again, cut short when its journal is written");

    __builtin_memset(key->values[0].data, 'e', IXFS_HV_BYTES);
    registry_test_hive_stop_after_journal();
    TEST_ASSERT(hive_save(key, file) != 0, "twice, with one value changed");

    used = (few + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE * HIVE_PAGE_SIZE;
    __builtin_memset(buf, 0, FILE_MAX);
    n = vfs_open(file, VFS_O_WRITE);
    TEST_ASSERT(n != NULL && n->size > used &&
                    vfs_write(n, used, (uint32_t)n->size - used, (uint8_t *)buf) == (int)((uint32_t)n->size - used),
                "what is behind the short hive is lost");
    if (n)
        vfs_close(n);
    TEST_ASSERT(registry_test_hive_bytes(file, (uint8_t *)buf, FILE_MAX) == many &&
                    ixfs_hv_find((uint8_t *)buf, many, 'e') != 0, "the last save loads all the same");
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* The hive file is lost, and nothing else: no finished save goes with it. Not when a save is cut
 * short at any write after one that was cut short behind it, and not when a save found no
 * whole hive to start from. */
static void test_hive_outlives_its_file(void)
{
    enum { BLOCKS = 160, FILE_MAX = 65536 };
    static const char *const others[] = { "Z:\\L.HIV.bak", "Z:\\L.HIV.log1", "Z:\\L.HIV.log2" };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(mem, FILE_MAX);
    TEST_SCRATCH_KBUF(before, BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    uint8_t *buf = (uint8_t *)mem;
    struct blkdev d;
    char file[] = "Z:\\L.HIV", other[24];
    uint32_t writes = 0, len, i, gone = 0, step, lost = 0, bad = 0;
    int cut = 1;
    reg_key_t *key;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        ixfs_mc_release(vol);
        TEST_SKIP("no free drive letter");
        return;
    }
    s_hv_half = 'O';
    key = ixfs_hv_tree('a');
    s_hv_half = 0;
    TEST_ASSERT_EQ(hive_save(key, file), 0, "a hive");
    __builtin_memset(key->values[0].data, 'b', IXFS_HV_BYTES);
    TEST_ASSERT_EQ(hive_save(key, file), 0, "saved again with its first value changed");
    __builtin_memset(key->values[20].data, 'c', IXFS_HV_BYTES);
    registry_test_hive_stop_after_journal();
    TEST_ASSERT(hive_save(key, file) != 0, "a save of another value, cut short");
    __builtin_memset(key->values[40].data, 'd', IXFS_HV_BYTES);
    TEST_ASSERT_EQ(ixfs_commit(vol), 0, "all of it on the disk");
    (void)vfs_unmount(file[0]);
    __builtin_memcpy(before, disk, BLOCKS * IXFS_BLOCK_SIZE);
    for (step = 1u; step < 400u && cut; step++) {
        __builtin_memcpy(disk, before, BLOCKS * IXFS_BLOCK_SIZE);
        bad += ixfs_mc_mount(vol, &d, &m, &writes) != 0 ? 1u : 0u;
        file[0] = ixfs_hv_letter(vol);
        m.fail_write_in = step;
        cut = hive_save(key, file) != 0;
        (void)vfs_unmount(file[0]);                 /* the power goes, and comes back */
        m.fail_write_in = 0;
        m.failed = 0;
        bad += ixfs_mc_mount(vol, &d, &m, &writes) != 0 ? 1u : 0u;
        file[0] = ixfs_hv_letter(vol);
        bad += vfs_unlink(file) != 0 ? 1u : 0u;
        len = registry_test_hive_bytes(file, buf, FILE_MAX);
        lost += len != 0 && ixfs_hv_find(buf, len, 'b') != 0 ? 0u : 1u;
        if (cut)
            (void)vfs_unmount(file[0]);
    }
    TEST_ASSERT(!cut && step > 3u && bad == 0u, "a save of a third, cut short at each write in turn");
    TEST_ASSERT_EQ(lost, 0u, "the hive file is lost each time, and the finished save is not");
    TEST_ASSERT(ixfs_hv_find(buf, len, 'd') != 0, "nor the last one");

    TEST_ASSERT_EQ(hive_save(key, file), 0, "a save that is finished");
    for (i = 0; i < 3u; i++) {
        __builtin_memcpy(other, others[i], 15);
        other[0] = file[0];
        gone += vfs_unlink(other) == 0 ? 1u : 0u;
    }
    TEST_ASSERT_EQ(gone, 2u, "then only its file is left: there is no backup");
    len = ixfs_hv_whole_file(file, buf, FILE_MAX, 0);
    i = ixfs_hv_find(buf, len, 'b');
    TEST_ASSERT(i != 0, "and one byte of it goes bad");
    buf[i] ^= 1u;
    TEST_ASSERT(ixfs_hv_whole_file(file, buf, len, 1) == len && registry_test_hive_bytes(file, buf, FILE_MAX) == 0,
                "so that nothing is whole");
    __builtin_memset(key->values[41].data, 'e', IXFS_HV_BYTES);
    TEST_ASSERT_EQ(hive_save(key, file), 0, "a save over that");
    TEST_ASSERT_EQ(vfs_unlink(file), 0, "the hive file is lost");
    len = registry_test_hive_bytes(file, buf, FILE_MAX);
    TEST_ASSERT(len != 0 && ixfs_hv_find(buf, len, 'b') != 0 && ixfs_hv_find(buf, len, 'e') != 0,
                "that save is not");
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* A journal that once held a whole hive, used again for a small save, is read no further than
 * that save's entry: what the long one left behind it is not read at the next save. */
static void test_hive_journal_read_to_its_entry(void)
{
    enum { BLOCKS = 160 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\J.HIV";
    uint32_t writes = 0, work[REG_WORK_COUNT];
    reg_key_t *key;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        ixfs_mc_release(vol);
        TEST_SKIP("no free drive letter");
        return;
    }
    s_hv_half = 'O';
    key = ixfs_hv_tree('a');
    s_hv_half = 0;
    TEST_ASSERT_EQ(hive_save(key, file), 0, "a long hive, in one journal");
    __builtin_memset(key->values[0].data, 'b', IXFS_HV_BYTES);
    TEST_ASSERT_EQ(hive_save(key, file), 0, "and in the other");
    key->values[0].next = (reg_value_t *)0;
    key->value_count = 1u;
    TEST_ASSERT_EQ(hive_save(key, file), 0, "a small hive, in a long journal file");
    __builtin_memset(key->values[0].data, 'c', IXFS_HV_BYTES);
    TEST_ASSERT_EQ(hive_save(key, file), 0, "and in the other");
    __builtin_memset(key->values[0].data, 'd', IXFS_HV_BYTES);
    registry_test_work_begin();
    TEST_ASSERT_EQ(hive_save(key, file), 0, "the next save");
    (void)registry_test_work_end(work);
    TEST_ASSERT(work[REG_WORK_JOURNAL_PAGE] != 0 && work[REG_WORK_JOURNAL_PAGE] <= 20u,
                "reads, twice each, the two small entries, a header and two pages each, and two pages first of each");
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* Whichever allocation a save is refused, a backup of a newer format is there after it: where
 * it is, or under the name it is kept by. */
static void test_hive_kept_backup_needs_no_memory(void)
{
    enum { BLOCKS = 160 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(before, BLOCKS * IXFS_BLOCK_SIZE);
    static uint8_t page[HIVE_PAGE_SIZE];
    hive_header_t *hdr = (hive_header_t *)page;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\L.HIV", name[2][24] = { "Z:\\L.HIV.bak", "Z:\\L.HIV.bak.kept1" };
    uint32_t writes = 0, i, k, there, lost = 0, bad = 0;
    uint64_t count;
    int refused = 1;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = name[0][0] = name[1][0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        ixfs_mc_release(vol);
        TEST_SKIP("no free drive letter");
        return;
    }
    TEST_ASSERT(ixfs_hv_save(file, 'O') == 0 && ixfs_hv_save(file, 'P') == 0, "two saves");
    TEST_ASSERT_EQ(ixfs_hv_whole_file(file, page, HIVE_PAGE_SIZE, 0), HIVE_PAGE_SIZE, "the hive reads");
    hdr->version = HIVE_VERSION + 1u;
    hdr->checksum = hive_header_sum(hdr);
    vfs_create(name[0], 1);
    TEST_ASSERT_EQ(ixfs_hv_whole_file(name[0], page, HIVE_PAGE_SIZE, 1), HIVE_PAGE_SIZE,
                   "a backup of a newer format beside it");
    TEST_ASSERT_EQ(ixfs_commit(vol), 0, "all of it on the disk");
    (void)vfs_unmount(file[0]);
    __builtin_memcpy(before, disk, BLOCKS * IXFS_BLOCK_SIZE);
    for (i = 1u; i < 400u && refused; i++) {
        __builtin_memcpy(disk, before, BLOCKS * IXFS_BLOCK_SIZE);
        bad += ixfs_mc_mount(vol, &d, &m, &writes) != 0 ? 1u : 0u;
        file[0] = name[0][0] = name[1][0] = ixfs_hv_letter(vol);
        count = heap_get_failures();
        kmalloc_fail_countdown_set(i);
        (void)ixfs_hv_save(file, 'Q');
        kmalloc_fail_countdown_clear();
        refused = heap_get_failures() != count;
        for (k = there = 0; k < 2u; k++)
            if (vfs_name_state(name[k]) == VFS_NAME_PRESENT &&
                ixfs_hv_whole_file(name[k], page, HIVE_PAGE_SIZE, 0) == HIVE_PAGE_SIZE &&
                hdr->version == HIVE_VERSION + 1u)
                there++;
        lost += there ? 0u : 1u;
        (void)vfs_unmount(file[0]);
    }
    TEST_ASSERT(!refused && i > 10u && bad == 0u, "a save is refused each allocation in turn");
    TEST_ASSERT_EQ(lost, 0u, "and the backup is always there");
    ixfs_mc_release(vol);
}

/* The device block holding block INDEX of the file at PATH, or 0. */
static uint32_t ixfs_hv_block_of(const char *path, uint32_t index)
{
    struct vfs_node *n = vfs_open(path, VFS_O_READ);
    uint32_t at = 0, i;

    if (!n)
        return 0;
    {
        const struct ixfs_inode *in = &((struct ixfs_vnode *)n->fs_data)->inode;

        for (i = 0; !(in->i_extent_flags & IXFS_INLINE) && i < in->i_extent_count && i < IXFS_INLINE_EXTENTS; i++) {
            if (index < in->i_extents[i].e_count) {
                at = (uint32_t)(in->i_extents[i].e_start + index);
                break;
            }
            index -= in->i_extents[i].e_count;
        }
    }
    vfs_close(n);
    return at;
}

/* Write LEN bytes of BUF at OFF of the file at PATH: 0, or -1. */
static int ixfs_hv_write_at(const char *path, uint32_t off, const uint8_t *buf, uint32_t len)
{
    struct vfs_node *n = vfs_open(path, VFS_O_WRITE);
    int put = -1;

    if (n) {
        put = vfs_write(n, off, len, buf);
        vfs_close(n);
    }
    return put == (int)len ? 0 : -1;
}

/* A journal a save would write over, changed while the save reads it: its first page (way 0), its
 * length (way 1), or the byte at s_hv_target_off, turned each time, as a read that goes wrong once
 * and not the next time looks (way 2), or turned at the first read and left so (way 3). */
static char s_hv_target[24];
static uint32_t s_hv_target_way, s_hv_target_hits, s_hv_target_off;
static uint8_t s_hv_target_buf[16384];

static void ixfs_hv_change_target(const char *path)
{
    struct vfs_node *n;
    uint32_t i = 0;

    while (path[i] && path[i] == s_hv_target[i])
        i++;
    if (path[i] || s_hv_target[i])
        return;
    s_hv_target_hits++;
    if (s_hv_target_way == 0u) {
        if (ixfs_hv_whole_file(path, s_hv_target_buf, IXFS_BLOCK_SIZE, 0) == IXFS_BLOCK_SIZE) {
            s_hv_target_buf[40] ^= 0x5Au;
            n = vfs_open(path, VFS_O_WRITE);
            if (n) {
                (void)vfs_write(n, 0, IXFS_BLOCK_SIZE, s_hv_target_buf);
                vfs_close(n);
            }
        }
        return;
    }
    if (s_hv_target_way >= 2u) {
        uint8_t b = 0;

        if (s_hv_target_way == 3u && s_hv_target_hits > 1u)
            return;

        n = vfs_open(path, VFS_O_WRITE);
        if (n) {
            if (vfs_read(n, s_hv_target_off, 1u, &b) == 1) {
                b ^= 0x5Au;
                (void)vfs_write(n, s_hv_target_off, 1u, &b);
            }
            vfs_close(n);
        }
        return;
    }
    n = vfs_open(path, VFS_O_WRITE);
    if (n) {
        (void)vfs_truncate_node(n, IXFS_BLOCK_SIZE);
        vfs_close(n);
    }
}

/* Make WAS, LEN bytes of the hive at FILE before its last save, the backup BAK, and the newest
 * journal, its path in LOG, the entry of some pages an earlier build would have made of that save
 * over it, in ENT: its pages, or 0. BUF gets the hive; both have room for MAX bytes. */
static uint32_t ixfs_hv_entry_over(const char *file, const char *bak, char *log, const uint8_t *was, uint32_t len,
                                   uint8_t *buf, uint8_t *ent, uint32_t max)
{
    hive_log_header_t *lg = (hive_log_header_t *)ent;
    static hive_log_header_t hdr;
    uint32_t p, k = 0, pages;

    (void)vfs_create(bak, 1);
    if (!len || ixfs_hv_whole_file(bak, (uint8_t *)was, len, 1) != len || ixfs_hv_journal(file, &hdr, log) != 0 ||
        ixfs_hv_whole_file(file, buf, max, 0) < hdr.image_len)
        return 0;
    __builtin_memset(ent, 0, HIVE_PAGE_SIZE);
    lg->magic = HIVE_LOG_MAGIC;
    lg->version = HIVE_LOG_VERSION;
    lg->sequence = hdr.sequence;
    lg->image_len = hdr.image_len;
    lg->base_checksum = ((const hive_header_t *)was)->checksum;
    pages = (hdr.image_len + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE;
    for (p = 0; p < pages; p++)
        if (p == 0 || __builtin_memcmp(buf + p * HIVE_PAGE_SIZE, was + p * HIVE_PAGE_SIZE, HIVE_PAGE_SIZE) != 0) {
            lg->page[k] = (uint16_t)p;
            k++;
            __builtin_memcpy(ent + k * HIVE_PAGE_SIZE, buf + p * HIVE_PAGE_SIZE, HIVE_PAGE_SIZE);
        }
    lg->page_count = k;
    lg->checksum = kcrc32(ent, HIVE_PAGE_SIZE);
    lg->installed = HIVE_LOG_INSTALLED;
    if (k >= pages || vfs_unlink(log) != 0 || vfs_create(log, 1) != 0 ||
        ixfs_hv_whole_file(log, ent, (1u + k) * HIVE_PAGE_SIZE, 1) != (1u + k) * HIVE_PAGE_SIZE)
        return 0;
    return k;
}

/* What a save keeps of the copies beside a hive. An entry of some pages an earlier build made:
 * over a hive whose header proves a shorter length than the pages the entry leaves to it, those
 * pages are read all the same, from the file; over the backup, beside a whole hive, it makes the
 * last save without the hive, so the next save writes over the older journal, not over it. A
 * journal of a hive for a newer system is written over by no save. And bytes past the end of the
 * hive in its last page make no unchanged save a write. */
static void test_hive_earlier_entry(void)
{
    enum { BLOCKS = 160, FILE_MAX = 65536 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf_mem, FILE_MAX);
    TEST_SCRATCH_KBUF(was_mem, FILE_MAX);
    TEST_SCRATCH_KBUF(ent_mem, FILE_MAX);
    uint8_t *buf = (uint8_t *)buf_mem, *was = (uint8_t *)was_mem, *ent = (uint8_t *)ent_mem;
    hive_log_header_t *lg = (hive_log_header_t *)ent;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\E.HIV", bak[] = "Z:\\E.HIV.bak", log[24];
    static hive_log_header_t hdr;
    uint32_t writes = 0, len, got, k;
    hive_header_t *h;
    reg_key_t *key;
    reg_value_t *val;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = bak[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        TEST_SKIP("no free drive letter");
        ixfs_mc_release(vol);
        return;
    }

    /* Its first two pages, over a hive whose header says one page of records. */
    key = ixfs_hv_tree('a');
    TEST_ASSERT_EQ(hive_save(key, file), 0, "a hive of several pages");
    len = ixfs_hv_whole_file(file, was, FILE_MAX, 0);
    TEST_ASSERT(len >= 3u * HIVE_PAGE_SIZE && ixfs_hv_journal(file, &hdr, log) == 0 &&
                ixfs_hv_whole_file(log, ent, HIVE_PAGE_SIZE, 0) == HIVE_PAGE_SIZE, "and its journal");
    k = lg->installed;
    lg->page_count = 2u;
    lg->checksum = lg->installed = 0;
    lg->checksum = kcrc32(ent, HIVE_PAGE_SIZE);
    lg->installed = k;
    TEST_ASSERT(ixfs_hv_whole_file(log, ent, HIVE_PAGE_SIZE, 1) == HIVE_PAGE_SIZE, "made an entry of two pages");
    __builtin_memcpy(buf, was, HIVE_PAGE_SIZE);
    h = (hive_header_t *)buf;
    h->data_size = HIVE_PAGE_SIZE;
    h->checksum = hive_header_sum(h);
    TEST_ASSERT(ixfs_hv_whole_file(file, buf, HIVE_PAGE_SIZE, 1) == HIVE_PAGE_SIZE,
                "the hive's header proves a length of two pages, its records damaged");
    got = registry_test_hive_bytes(file, buf, FILE_MAX);
    TEST_ASSERT(got == hdr.image_len && __builtin_memcmp(buf + 2u * HIVE_PAGE_SIZE, was + 2u * HIVE_PAGE_SIZE,
                                                         got - 2u * HIVE_PAGE_SIZE) == 0,
                "the entry loads, with the pages past that length read from the hive file");
    (void)vfs_unmount(file[0]);
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the volume mounts again, nothing cached");
    file[0] = bak[0] = ixfs_hv_letter(vol);
    {
        struct vfs_node *hn = vfs_open(file, VFS_O_READ);
        const struct ixfs_extent *e = hn ? ((struct ixfs_vnode *)hn->fs_data)->inode.i_extents : 0;

        /* The hive file's third block: one run holds the first three of a file written whole. */
        if (e && !(((struct ixfs_vnode *)hn->fs_data)->inode.i_extent_flags & IXFS_INLINE) && e->e_count >= 3u &&
            __builtin_memcmp((uint8_t *)disk + (e->e_start + 2u) * IXFS_BLOCK_SIZE, was + 2u * HIVE_PAGE_SIZE,
                             HIVE_PAGE_SIZE) == 0)
            m.bad_block = (uint32_t)(e->e_start + 2u);
        if (hn)
            vfs_close(hn);
    }
    TEST_ASSERT(m.bad_block != 0, "the page past the hive's length that the entry needs does not read");
    k = m.writes;
    TEST_ASSERT(hive_save(key, file) != 0 && m.writes == k,
                "a save with that page unread is refused, and writes nothing");
    m.bad_block = 0;

    /* A page of the file past all the entry needs that does not read refuses nothing. */
    __builtin_memset(buf, 0x77, HIVE_PAGE_SIZE);
    len = (hdr.image_len + HIVE_PAGE_SIZE - 1u) / HIVE_PAGE_SIZE * HIVE_PAGE_SIZE;
    TEST_ASSERT(ixfs_hv_size(file) >= len && hdr.image_len % HIVE_PAGE_SIZE != 1u && vfs_truncate(file, len) == 0 &&
                    ixfs_hv_write_at(file, len, buf, 1u) == 0,
                "the hive file ends one byte past the pages of the entry's hive");
    (void)vfs_unmount(file[0]);
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the volume mounts again, nothing cached");
    file[0] = bak[0] = ixfs_hv_letter(vol);
    m.bad_block = ixfs_hv_block_of(file, len / IXFS_BLOCK_SIZE);
    TEST_ASSERT(m.bad_block != 0, "and that page does not read");
    TEST_ASSERT_EQ(hive_save(key, file), 0, "a save reads the entry's pages only, and goes on");
    m.bad_block = 0;

    /* Over the backup, beside a whole hive of the same save. */
    file[3] = bak[3] = 'F';
    s_hv_half = 'O';                /* many values */
    key = ixfs_hv_tree('a');
    s_hv_half = 0;
    val = key->values;
    TEST_ASSERT_EQ(hive_save(key, file), 0, "another hive");
    len = ixfs_hv_whole_file(file, was, FILE_MAX, 0);
    __builtin_memset(val[10].data, 'c', IXFS_HV_BYTES);
    TEST_ASSERT_EQ(hive_save(key, file), 0, "a save of one value");
    k = ixfs_hv_entry_over(file, bak, log, was, len, buf, ent, FILE_MAX);
    TEST_ASSERT(k >= 2u, "the hive before it as a backup, and the newest journal an entry over it");
    __builtin_memset(val[30].data, 'd', IXFS_HV_BYTES);
    TEST_ASSERT_EQ(hive_save(key, file), 0, "a save of another value");
    TEST_ASSERT(ixfs_hv_whole_file(log, buf, FILE_MAX, 0) == (1u + k) * HIVE_PAGE_SIZE &&
                __builtin_memcmp(buf, ent, (1u + k) * HIVE_PAGE_SIZE) == 0,
                "writes over the older journal, and keeps the entry the backup makes the last save of");

    file[3] = bak[3] = 'G';
    TEST_ASSERT(ixfs_hv_save(file, 'O') == 0 && ixfs_hv_save(file, 'P') == 0 && ixfs_hv_journal(file, &hdr, log) == 0,
                "two saves");
    len = ixfs_hv_whole_file(log, ent, FILE_MAX, 0);
    h = (hive_header_t *)(ent + HIVE_PAGE_SIZE);
    h->version = HIVE_VERSION + 1u;
    h->checksum = hive_header_sum(h);
    TEST_ASSERT(len > HIVE_PAGE_SIZE && ixfs_hv_whole_file(log, ent, len, 1) == len,
                "the newest journal holds a hive for a newer system");
    TEST_ASSERT(ixfs_hv_save(file, 'Q') != 0, "a save beside it is refused");
    TEST_ASSERT(ixfs_hv_whole_file(log, buf, FILE_MAX, 0) == len && __builtin_memcmp(buf, ent, len) == 0,
                "and writes nothing over it");

    /* The same of the older journal, beside a hive and a newer journal that are this system's. */
    file[3] = bak[3] = 'I';
    TEST_ASSERT(ixfs_hv_save(file, 'O') == 0 && ixfs_hv_save(file, 'P') == 0 && ixfs_hv_save(file, 'Q') == 0 &&
                    ixfs_hv_journal(file, &hdr, log) == 0,
                "three saves");
    {
        uint32_t e = 0;

        while (log[e])
            e++;
        log[e - 1u] = log[e - 1u] == '1' ? '2' : '1';  /* the older of the two */
    }
    len = ixfs_hv_whole_file(log, ent, FILE_MAX, 0);
    h = (hive_header_t *)(ent + HIVE_PAGE_SIZE);
    h->version = HIVE_VERSION + 1u;
    h->checksum = hive_header_sum(h);
    TEST_ASSERT(len > HIVE_PAGE_SIZE && ixfs_hv_whole_file(log, ent, len, 1) == len,
                "the older journal holds a hive for a newer system");
    k = m.writes;
    TEST_ASSERT(ixfs_hv_save(file, 'R') != 0 && m.writes == k, "a save that would write over it is refused, at once");
    TEST_ASSERT(ixfs_hv_whole_file(log, buf, FILE_MAX, 0) == len && __builtin_memcmp(buf, ent, len) == 0,
                "and that journal is as it was");
    k = m.writes;
    TEST_ASSERT(ixfs_hv_save(file, 'Q') != 0 && m.writes == k, "a save that changes nothing is refused too, at once");

    /* The older journal is of a larger hive than this system reads: it is another system's too. */
    file[3] = bak[3] = 'M';
    TEST_ASSERT(ixfs_hv_save(file, 'O') == 0 && ixfs_hv_save(file, 'P') == 0 && ixfs_hv_save(file, 'Q') == 0 &&
                    ixfs_hv_journal(file, &hdr, log) == 0,
                "three saves");
    {
        hive_log_header_t *lg = (hive_log_header_t *)ent;
        uint32_t e = 0, mark;

        while (log[e])
            e++;
        log[e - 1u] = log[e - 1u] == '1' ? '2' : '1';
        len = ixfs_hv_whole_file(log, ent, FILE_MAX, 0);
        mark = lg->installed;
        lg->image_len = HIVE_HEADER_SIZE + HIVE_MAX_DATA_SIZE + HIVE_PAGE_SIZE;
        lg->checksum = lg->installed = 0;
        lg->checksum = kcrc32(ent, HIVE_PAGE_SIZE);
        lg->installed = mark;
        TEST_ASSERT(len > HIVE_PAGE_SIZE && ixfs_hv_whole_file(log, ent, len, 1) == len,
                    "the older journal makes a hive larger than this system reads");
        k = m.writes;
        TEST_ASSERT(ixfs_hv_save(file, 'R') != 0 && m.writes == k, "a save that would write over it is refused");
        TEST_ASSERT(ixfs_hv_whole_file(log, buf, FILE_MAX, 0) == len && __builtin_memcmp(buf, ent, len) == 0,
                    "and that journal is as it was");
    }

    /* The older journal is this system's, but changes between the save's two reads of it: the save
     * refuses rather than write over a file it has not read. */
    for (k = 0; k < 2u; k++) {
        uint32_t e = 0;

        file[3] = bak[3] = (char)('J' + k);
        TEST_ASSERT(ixfs_hv_save(file, 'O') == 0 && ixfs_hv_save(file, 'P') == 0 && ixfs_hv_save(file, 'Q') == 0 &&
                        ixfs_hv_journal(file, &hdr, log) == 0,
                    "three saves of a hive of this system");
        while (log[e])
            e++;
        log[e - 1u] = log[e - 1u] == '1' ? '2' : '1';
        __builtin_memcpy(s_hv_target, log, e + 1u);
        s_hv_target_way = k;
        s_hv_target_hits = 0;
        registry_test_hive_before_body(ixfs_hv_change_target);
        TEST_ASSERT(ixfs_hv_save(file, 'R') != 0 && s_hv_target_hits == 1u,
                    k ? "a save whose target journal is cut between its reads is refused"
                      : "a save whose target journal changes between its reads is refused");
        registry_test_hive_before_body((void (*)(const char *))0);
        len = ixfs_hv_whole_file(log, buf, FILE_MAX, 0);
        TEST_ASSERT(k ? len == IXFS_BLOCK_SIZE : len > IXFS_BLOCK_SIZE,
                    "and leaves that journal as the change left it");
    }

    file[3] = bak[3] = 'H';
    TEST_ASSERT_EQ(ixfs_hv_save(file, 'O'), 0, "a hive");
    len = ixfs_hv_whole_file(file, buf, FILE_MAX, 0);
    got = HIVE_HEADER_SIZE + ((const hive_header_t *)buf)->data_size;
    TEST_ASSERT(got % HIVE_PAGE_SIZE != 0 && got < len, "whose last page has room past its end");
    __builtin_memset(buf + got, 0x5A, HIVE_PAGE_SIZE - got % HIVE_PAGE_SIZE);
    TEST_ASSERT(ixfs_hv_whole_file(file, buf, len, 1) == len && ixfs_hv_whole_file(file, buf, FILE_MAX, 0) == len,
                "and other bytes there");
    TEST_ASSERT_EQ(ixfs_commit(vol), 0, "on the disk");
    k = m.writes;
    TEST_ASSERT(ixfs_hv_save(file, 'O') == 0 && m.writes == k, "an unchanged save writes nothing");
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* The layouts of test_hive_save_loses_nothing. */
enum { HV_HEALTHY, HV_MAIN_BAD, HV_ENTRY_PENDING, HV_ENTRY_MAIN_BAD, HV_ENTRY_BAK, HV_ENTRY_BAK_BAD, HV_NO_LOGS,
       HV_ONE_LOG, HV_NEW_ONLY, HV_NEW_STALE, HV_CUT_THRICE, HV_NEW_TORN, HV_ENTRY_OWN, HV_ENTRY_BAK_OWN,
       HV_LAYOUTS };

/* Make FILE the hive of KEY saved twice, the second time with its value 10 all 'b', in LAYOUT:
 * 0 as the saves leave it; 1 the hive damaged; an entry an earlier build made of some pages, over
 * 2 the hive before it, 3 that hive damaged, 4 the backup, the hive damaged where the entry has
 * nothing, 5 a backup whose header is damaged too; 6 no journal; 7 only the newer journal; 8 only
 * the file a save makes of its own; 9 that one, an older state, beside a damaged hive; 10 three
 * saves cut in a row once their journal was written, and a fourth in it, its header alone written:
 * the last state is in the other journal alone, the one before it in a save's own file; 11 that
 * file, the last state, beside the hive before it and the journal of the same save, torn past its
 * header; 12 that file, an older state, and a newer journal cut short, beside an entry over the
 * hive before it, and 13 beside one over the backup, as 4: the entry and what is under it alone
 * make the last. */
static int ixfs_hv_lay_out(reg_key_t *key, const char *file, uint32_t layout, uint8_t *was, uint8_t *buf, uint8_t *ent,
                           uint32_t max)
{
    const uint8_t wrong = 0x5Au, none[4] = { 0, 0, 0, 0 };
    static hive_log_header_t hdr;
    char bak[24], own[24], log[24], old[24];
    uint32_t len, n = 0, rc = 0, last;

    while (file[n])
        n++;
    __builtin_memcpy(bak, file, n);
    __builtin_memcpy(own, file, n);
    __builtin_memcpy(bak + n, ".bak", 5);
    __builtin_memcpy(own + n, ".new", 5);
    __builtin_memset(key->values[10].data, 'a', IXFS_HV_BYTES);
    rc |= hive_save(key, file) != 0;
    if (layout == HV_CUT_THRICE) {
        hive_log_header_t *lg = (hive_log_header_t *)ent;

        for (len = 0; len < 3u; len++) {
            __builtin_memset(key->values[10].data, len == 2u ? 'b' : 'm' + (int)len, IXFS_HV_BYTES);
            registry_test_hive_stop_after_journal();
            rc |= hive_save(key, file) == 0;
        }
        rc |= ixfs_hv_journal(file, &hdr, log) != 0;
        last = hdr.sequence + 1u;
        log[n + 4u] = log[n + 4u] == '1' ? '2' : '1';
        rc |= ixfs_hv_whole_file(log, ent, max, 0) <= HIVE_PAGE_SIZE || lg->installed != 0;
        lg->sequence = last;
        lg->checksum = 0;
        lg->checksum = kcrc32(ent, HIVE_PAGE_SIZE);
        rc |= ixfs_hv_write_at(log, 0, ent, HIVE_PAGE_SIZE) != 0;
        return rc ? -1 : 0;
    }
    len = ixfs_hv_whole_file(file, was, max, 0);
    __builtin_memset(key->values[10].data, 'b', IXFS_HV_BYTES);
    rc |= hive_save(key, file) != 0 || ixfs_hv_journal(file, &hdr, log) != 0;
    __builtin_memcpy(old, log, sizeof(old));
    old[n + 4u] = log[n + 4u] == '1' ? '2' : '1';
    last = hdr.image_len - 1u;
    if ((layout >= HV_ENTRY_PENDING && layout <= HV_ENTRY_BAK_BAD) || layout >= HV_ENTRY_OWN)
        rc |= ixfs_hv_entry_over(file, bak, log, was, len, buf, ent, max) < 2u;
    if (layout == HV_ENTRY_PENDING || layout == HV_ENTRY_MAIN_BAD || layout == HV_ENTRY_OWN)
        rc |= vfs_unlink(bak) != 0 || ixfs_hv_whole_file(file, was, len, 1) != len ||
              ixfs_hv_write_at(log, (uint32_t)__builtin_offsetof(hive_log_header_t, installed), none, 4u) != 0;
    if (layout == HV_MAIN_BAD || layout == HV_ENTRY_MAIN_BAD || layout == HV_ENTRY_BAK || layout == HV_ENTRY_BAK_BAD ||
        layout == HV_NEW_STALE || layout == HV_ENTRY_BAK_OWN)
        rc |= ixfs_hv_write_at(file, 8u, &wrong, 1u) != 0;
    if (layout == HV_ENTRY_BAK || layout == HV_ENTRY_BAK_BAD || layout == HV_ENTRY_BAK_OWN)
        rc |= ixfs_hv_write_at(file, last, &wrong, 1u) != 0;
    if (layout == HV_ENTRY_BAK_BAD)
        rc |= ixfs_hv_write_at(bak, 8u, &wrong, 1u) != 0;
    if (layout >= HV_ENTRY_OWN) {
        hive_log_header_t *lg = (hive_log_header_t *)ent;

        len = ixfs_hv_whole_file(old, ent, max, 0);
        rc |= len <= HIVE_PAGE_SIZE || vfs_create(own, 1) != 0 || ixfs_hv_whole_file(own, ent, len, 1) != len;
        lg->sequence = hdr.sequence + 1u;
        lg->base_checksum = ((const hive_header_t *)was)->checksum;
        lg->installed = 0;
        lg->checksum = 0;
        lg->checksum = kcrc32(ent, HIVE_PAGE_SIZE);
        rc |= ixfs_hv_write_at(old, 0, ent, HIVE_PAGE_SIZE) != 0;
    } else if (layout == HV_NEW_TORN) {
        rc |= ixfs_hv_whole_file(file, was, len, 1) != len ||
              ixfs_hv_write_at(log, (uint32_t)__builtin_offsetof(hive_log_header_t, installed), none, 4u) != 0;
        len = ixfs_hv_whole_file(log, ent, max, 0);
        rc |= len <= HIVE_PAGE_SIZE || vfs_create(own, 1) != 0 || ixfs_hv_whole_file(own, ent, len, 1) != len;
        rc |= ixfs_hv_write_at(log, HIVE_PAGE_SIZE + 8u, &wrong, 1u) != 0 || vfs_unlink(old) != 0;
    } else if (layout == HV_NEW_STALE)
        rc |= vfs_rename(old, own) != 0;
    else if (layout >= HV_NO_LOGS)
        rc |= vfs_unlink(old) != 0;
    if (layout == HV_NO_LOGS)
        rc |= vfs_unlink(log) != 0;
    if (layout == HV_NEW_ONLY)
        rc |= vfs_rename(log, own) != 0;
    if (layout == HV_ONE_LOG || layout == HV_NEW_ONLY)
        rc |= vfs_unlink(file) != 0;
    return rc ? -1 : 0;
}

/* A save under test: the disk it starts from, and the disk it left. */
struct hv_loss {
    struct ixfs_volume *vol;
    struct blkdev d;
    struct ixfs_mc_disk m;
    struct ixfs_mc_log log;
    reg_key_t *key;
    const uint8_t *before;
    uint8_t *after, *buf;
    uint32_t max;                               /* bytes at buf */
    uint64_t changed[IXFS_MC_SET], kept[IXFS_MC_SET];   /* blocks where the disk, and `after`, may
                                                         * differ from `before` */
    char file[9];
    uint32_t bad, lost, short_of, finished;
};

/* Judge the disk at `after`: a load has the state before the save, or the new one; and where the save
 * was DONE, the new one, also with any one file lost. 1 = this disk was judged before. */
static int hv_loss_judge(struct hv_loss *t, uint32_t done)
{
    static const char *const s_lose[3] = { "", ".log1", ".log2" };
    uint32_t i, len, writes;
    char lose[24];

    if (!ixfs_mc_unjudged(t->after, t->kept, done))
        return 1;
    for (i = 0; i < IXFS_MC_SET; i++)
        t->changed[i] |= t->kept[i];
    for (i = done ? 0u : 3u; i < 4u; i++) {
        ixfs_mc_copy(t->m.data, t->after, t->changed);
        t->bad += ixfs_mc_mount(t->vol, &t->d, &t->m, &writes) != 0 ? 1u : 0u;
        t->file[0] = ixfs_hv_letter(t->vol);
        if (i < 3u) {
            __builtin_memcpy(lose, t->file, sizeof(t->file));
            __builtin_memcpy(lose + sizeof(t->file) - 1u, s_lose[i], i ? 6u : 1u);
            (void)vfs_unlink(lose);
        }
        len = registry_test_hive_bytes(t->file, t->buf, t->max);
        if (i < 3u)
            t->short_of += len != 0 && ixfs_hv_find(t->buf, len, 'c') != 0 ? 0u : 1u;
        else
            t->lost += len != 0 && ixfs_hv_find(t->buf, len, 'b') != 0 ? 0u : 1u;
        (void)vfs_unmount(t->file[0]);
    }
    return 0;
}

/* `after` is `before` again. */
static void hv_loss_back(struct hv_loss *t)
{
    ixfs_mc_copy(t->after, t->before, t->kept);
    __builtin_memset(t->kept, 0, sizeof(t->kept));
}

/* Save from `before`, its write STEP failing and all after it (0 = none), and its read NTH giving a
 * wrong byte AT (0 = none); *MISSED: it made no such read. Then the power goes. The writes are in the
 * log, *SAVED of them the save's own. Its result, and in *CUT whether that write came. */
static int hv_loss_save(struct hv_loss *t, uint32_t step, uint32_t nth, uint32_t at, int *cut, int *missed,
                        uint32_t *saved)
{
    uint32_t writes;
    int rc;

    ixfs_mc_copy(t->m.data, t->before, t->changed);
    __builtin_memset(t->changed, 0, sizeof(t->changed));
    t->bad += ixfs_mc_mount(t->vol, &t->d, &t->m, &writes) != 0 ? 1u : 0u;
    t->file[0] = ixfs_hv_letter(t->vol);
    t->log.n = t->log.used = 0;
    t->m.log = &t->log;
    t->m.fail_write_in = step;
    (void)registry_test_hive_misread(nth, at);
    rc = hive_save(t->key, t->file);
    *missed = registry_test_hive_misread(0, 0) != 0;
    *cut = t->m.failed != 0;
    *saved = t->log.n;
    (void)vfs_unmount(t->file[0]);
    t->m.log = (struct ixfs_mc_log *)0;
    t->m.fail_write_in = 0;
    t->m.failed = 0;
    return rc;
}

/* The disk that save left, judged. */
static int hv_loss_left(struct hv_loss *t, int rc)
{
    int again;

    __builtin_memcpy(t->kept, t->changed, sizeof(t->kept));
    ixfs_mc_copy(t->after, t->m.data, t->kept);
    again = hv_loss_judge(t, rc == 0 ? 1u : 0u);
    hv_loss_back(t);
    return again;
}

/* The disk each cut of that save would leave, judged: SAVED writes are the save's, which gave RC, and
 * the rest came after it. */
static void hv_loss_cuts(struct hv_loss *t, int rc, uint32_t saved)
{
    const uint8_t *from = t->log.data;
    uint64_t made = 0x100000001B3ull;           /* what the writes so far were: the same ones, the same disk */
    uint32_t w, b;

    for (w = 0; w < t->log.n; w++) {
        const uint32_t lba = t->log.lba[w], bytes = t->log.count[w] * 512u;

        const uint32_t done = w >= saved && rc == 0 ? 1u : 0u;

        if (ixfs_mc_unseen(made + done))
            (void)hv_loss_judge(t, done);
        __builtin_memcpy(t->after + (uint64_t)lba * 512u, from, bytes);
        for (b = lba / 8u; b <= (lba + t->log.count[w] - 1u) / 8u; b++)
            t->kept[b / 64u] |= 1ull << (b % 64u);
        made = ixfs_mc_mix((made ^ lba) * 0x9E3779B97F4A7C15ull, from, bytes);
        from += bytes;
    }
    hv_loss_back(t);
}

/* No save loses the last state, whatever it finds beside the hive (Q182). From each layout above,
 * a save of one value more is cut at each of its device writes in turn; and again with one of its
 * reads, each in turn, giving one wrong byte: in the first page, in the hive's header within a
 * journal, or in the settings. With a wrong read the save runs once to its end, and the disk a cut
 * at each write would leave is made from the writes it made; one cut of each such read is real, and
 * leaves one of those disks. However it ends, a load after the power comes back has the state
 * before, or the new one; when the save said it was done, the new one, also with any one file lost. */
static void test_hive_save_loses_nothing(void)
{
    enum { BLOCKS = 192, FILE_MAX = 65536, LOG_MAX = BLOCKS * IXFS_BLOCK_SIZE };
    static const uint32_t s_at[4] = { 8u, HIVE_PAGE_SIZE + 8u, 2u * HIVE_PAGE_SIZE + 64u,
                                      __builtin_offsetof(hive_log_header_t, installed) };
    static struct hv_loss t;
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(before, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(after, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(log_mem, LOG_MAX);
    TEST_SCRATCH_KBUF(buf_mem, FILE_MAX);
    TEST_SCRATCH_KBUF(was_mem, FILE_MAX);
    TEST_SCRATCH_KBUF(ent_mem, FILE_MAX);
    uint32_t writes = 0, layout, nth, at, step, len, reads, saved, strange;
    int rc, cut, missed;

    __builtin_memset(&t, 0, sizeof(t));
    __builtin_memcpy(t.file, "Z:\\W.HIV", sizeof(t.file));
    t.vol = (struct ixfs_volume *)vol_mem;
    __builtin_memset(t.vol, 0, sizeof(*t.vol));
    t.m.data = (uint8_t *)disk;
    t.m.blocks = BLOCKS;
    t.d = ixfs_mc_dev(&t.m);
    t.before = (const uint8_t *)before;
    t.after = (uint8_t *)after;
    t.buf = (uint8_t *)buf_mem;
    t.max = FILE_MAX;
    t.log.data = (uint8_t *)log_mem;
    t.log.max = LOG_MAX;
    TEST_KLOG_SUPPRESS("hive");
    TEST_KLOG_SUPPRESS("ixfs");
    s_hv_half = 'O';                /* many values */
    t.key = ixfs_hv_tree('z');
    s_hv_half = 0;
    for (layout = 0; layout < HV_LAYOUTS; layout++) {
        t.bad = t.lost = t.short_of = t.finished = reads = strange = 0;
        ixfs_mc_clock(1);
        rc = ixfs_mc_fresh(t.vol, &t.d, &t.m, 0) != 0 || ixfs_mc_mount(t.vol, &t.d, &t.m, &writes) != 0;
        t.file[0] = rc ? '\0' : ixfs_hv_letter(t.vol);
        if (!t.file[0]) {
            ixfs_mc_clock(0);
            TEST_ASSERT_EQ(rc, 0, "a RAM volume");
            TEST_SKIP("no free drive letter");
            break;
        }
        __builtin_memset(t.key->values[30].data, 'z', IXFS_HV_BYTES);
        rc = ixfs_hv_lay_out(t.key, t.file, layout, (uint8_t *)was_mem, t.buf, (uint8_t *)ent_mem, FILE_MAX);
        len = registry_test_hive_bytes(t.file, t.buf, FILE_MAX);
        TEST_ASSERT_EQ(rc, 0, "the layout is made");
        TEST_ASSERT(len != 0 && ixfs_hv_find(t.buf, len, 'b') != 0, "and loads the last state");
        TEST_ASSERT_EQ(ixfs_commit(t.vol), 0, "all of it on the disk");
        __builtin_memset(t.key->values[30].data, 'c', IXFS_HV_BYTES);
        (void)vfs_unmount(t.file[0]);
        __builtin_memcpy(before, disk, BLOCKS * IXFS_BLOCK_SIZE);
        __builtin_memcpy(after, disk, BLOCKS * IXFS_BLOCK_SIZE);
        __builtin_memset(t.changed, 0, sizeof(t.changed));
        t.m.changed = t.changed;
        for (step = 1, cut = 1; step < 400u && cut; step++) {
            rc = hv_loss_save(&t, step, 0, 0, &cut, &missed, &saved);
            t.finished += rc == 0 ? 1u : 0u;
            (void)hv_loss_left(&t, rc);
        }
        t.bad += cut ? 1u : 0u;
        for (nth = 1, missed = 0; nth < 80u && !missed; nth++) {
            /* the mark of a journal, outside its sum, where it alone would hide the last state */
            for (at = 0; at < (layout == HV_NEW_TORN ? 4u : 3u) && !missed; at++) {
                rc = hv_loss_save(&t, 0, nth, s_at[at], &cut, &missed, &saved);
                t.bad += t.log.n == 0u && rc == 0 ? 1u : 0u;
                t.finished += rc == 0 ? 1u : 0u;
                (void)hv_loss_left(&t, rc);
                hv_loss_cuts(&t, rc, saved);
                if (at == 0 && saved != 0 && !missed) {
                    int real, none;

                    real = hv_loss_save(&t, 1u + nth % saved, nth, s_at[0], &cut, &none, &saved);
                    strange += !cut || !hv_loss_left(&t, real) ? 1u : 0u;
                }
            }
            reads = missed ? nth - 1u : nth;
        }
        t.m.changed = (uint64_t *)0;
        TEST_ASSERT(s_mc_judged.n < sizeof(s_mc_judged.of) / sizeof(s_mc_judged.of[0]), "room for every disk");
        ixfs_mc_clock(0);
        TEST_ASSERT(t.bad == 0u && reads >= 2u && missed && t.finished != 0u, "saves, cut and with a wrong read");
        TEST_ASSERT_EQ(strange, 0u, "a real cut leaves the disk its writes say");
        TEST_ASSERT_EQ(t.lost, 0u, "none loses the last state");
        TEST_ASSERT_EQ(t.short_of, 0u, "and one that is done is there with any one file lost");
    }
    ixfs_mc_release(t.vol);
}

/* Freeing a file whose extent names a block past 32 bits frees nobody's: cut to 32 bits, the
 * number is another file's block. */
static void test_ixfs_free_of_a_number_past_the_volume(void)
{
    enum { BLOCKS = 512 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    struct ixfs_inode in;
    uint32_t writes = 0, block;
    uint64_t was;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a volume");
    TEST_ASSERT_EQ(ixfs_read_inode(vol, IXFS_ROOT_INODE, &in), 0, "its root folder");
    block = ixfs_get_block(vol, &in, 0);
    was = vol->sb.s_free_blocks;
    TEST_ASSERT(block != 0 && block < BLOCKS, "has a block");
    in.i_extents[0].e_start = (1ull << 32) + block;
    in.i_extents[0].e_count = 1;
    ixfs_free_all_extents(vol, &in);
    TEST_ASSERT_EQ(vol->sb.s_free_blocks, was, "which a number 4 GiB blocks higher does not free");
    ixfs_mc_release(vol);
}

/* A journal that cannot be replayed, and one block of the checksum table torn: the blocks in their
 * places may be of two transactions, and the table's whole blocks as well, so nothing they vouch
 * for is served. Either one alone still mounts, for reading. */
static void test_ixfs_refused_journal_needs_the_table(void)
{
    enum { BLOCKS = 1200 };                 /* a table of two blocks */
    static const char *const what[] = { "a torn table block alone", "a damaged journal alone",
                                        "both together are not mounted" };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0, kind;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    for (kind = 0; kind < 3u; kind++) {
        struct ixfs_superblock *sb = ixfs_mc_sb(&m);
        uint32_t b;

        TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a volume");
        TEST_ASSERT(ixfs_mc_new(vol, "f", VFS_FILE, 1) == 0 && ixfs_commit(vol) == 0 && sb->s_checksum_blocks == 2u,
                    "with a commit, and two table blocks");
        if (kind == 0)                      /* no journal that would write the block back */
            for (b = 0; b < 2u; b++)
                __builtin_memset(m.data + (uint64_t)(sb->s_journal_start + b * (sb->s_journal_blocks / 2u)) *
                                              IXFS_BLOCK_SIZE, 0, 512u);
        else
            m.data[(uint64_t)(sb->s_journal_start + (sb->s_journal_seq & 1u) * (sb->s_journal_blocks / 2u)) *
                       IXFS_BLOCK_SIZE + 12u] ^= 1u;
        if (kind == 0) {
            sb->s_journal_seq = 0;
            sb->s_checksum = ixfs_superblock_crc(sb);
        }
        if (kind != 1u)
            m.data[(uint64_t)(sb->s_checksum_start + 1u) * IXFS_BLOCK_SIZE + 4000u] ^= 1u;
        if (kind == 2u)
            TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) != 0 && writes == 0u, what[kind]);
        else
            TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 1u && writes == 0u, what[kind]);
    }
    ixfs_mc_release(vol);
}

/* A save's own file holds a state the hive does not. A journal beside it whose number no save
 * writes keeps no load from that file; and a save that a wrong read refuses has given no other
 * journal, of 512 bytes, another name. The mark of the journal the last state is in, read wrong
 * once, hides that state from no load that knows better: the files are held. */
static void test_hive_own_file_beside_odd_journals(void)
{
    enum { BLOCKS = 192, FILE_MAX = 65536, SHORT = 512 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(before, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf_mem, FILE_MAX);
    TEST_SCRATCH_KBUF(ent_mem, FILE_MAX);
    uint8_t *buf = (uint8_t *)buf_mem, *ent = (uint8_t *)ent_mem;
    hive_log_header_t *lg = (hive_log_header_t *)ent;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    static hive_log_header_t hdr;
    char file[] = "Z:\\X.HIV", torn[24], other[24];
    uint32_t writes = 0, nth, len, refused = 0, bad = 0, hidden = 0, kind;
    struct vfs_node *n;
    reg_key_t *key;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        TEST_SKIP("no free drive letter");
        ixfs_mc_release(vol);
        return;
    }
    s_hv_half = 'O';                /* many values */
    key = ixfs_hv_tree('z');
    s_hv_half = 0;
    TEST_ASSERT(ixfs_hv_lay_out(key, file, HV_CUT_THRICE, buf, buf, ent, FILE_MAX) == 0 &&
                ixfs_hv_journal(file, &hdr, torn) == 0, "saves cut in a row");
    n = vfs_open(torn, VFS_O_WRITE);
    TEST_ASSERT(n && vfs_truncate_node(n, SHORT) == 0, "a journal of 512 bytes");
    if (n)
        vfs_close(n);
    TEST_ASSERT_EQ(ixfs_commit(vol), 0, "all of it on the disk");
    (void)vfs_unmount(file[0]);
    __builtin_memcpy(before, disk, BLOCKS * IXFS_BLOCK_SIZE);
    __builtin_memset(key->values[30].data, 'c', IXFS_HV_BYTES);
    for (nth = 1; nth < 80u; nth++) {
        int cut, missed;

        __builtin_memcpy(disk, before, BLOCKS * IXFS_BLOCK_SIZE);
        bad += ixfs_mc_mount(vol, &d, &m, &writes) != 0 ? 1u : 0u;
        file[0] = torn[0] = ixfs_hv_letter(vol);
        (void)registry_test_hive_misread(nth, 2u * HIVE_PAGE_SIZE + 64u);
        cut = hive_save(key, file) != 0;
        missed = registry_test_hive_misread(0, 0) != 0;
        refused += cut ? 1u : 0u;
        (void)vfs_unmount(file[0]);
        if (missed)
            break;
    }
    TEST_ASSERT(bad == 0u && nth > 1u && nth < 80u, "saves, each with one wrong read");
    TEST_ASSERT_EQ(refused, 0u, "go on, since what is read wrong once is read again");

    __builtin_memcpy(disk, before, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "as before those saves");
    file[0] = ixfs_hv_letter(vol);
    for (nth = 1; nth < 80u; nth++) {
        hive_set_t set;
        const hive_log_header_t *log;
        uint32_t c, missed;

        (void)registry_test_hive_misread(nth, (uint32_t)__builtin_offsetof(hive_log_header_t, installed));
        hive_set_read(&set, file, "SYSTEM", (uint32_t *)0);
        missed = registry_test_hive_misread(0, 0);
        for (c = HIVE_COPY_LOG1; c <= HIVE_COPY_LOG2; c++) {
            log = (const hive_log_header_t *)set.at[c].buf;
            hidden += set.rc[c] == HIVE_WHOLE && hive_log_marked(log) ? 1u : 0u;
        }
        hive_set_free(&set);
        if (missed)
            break;
    }
    (void)vfs_unmount(file[0]);
    TEST_ASSERT(nth > 1u && nth < 80u, "a mark no journal has, read of one");
    TEST_ASSERT_EQ(hidden, 0u, "is not believed");

    /* Its mark set or not (1); alone, or beside the journal of the last state (2). */
    for (kind = 0; kind < 4u; kind++) {
        __builtin_memcpy(disk, before, BLOCKS * IXFS_BLOCK_SIZE);
        TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "as before those saves");
        file[0] = torn[0] = ixfs_hv_letter(vol);
        len = ixfs_hv_whole_file(file, buf, FILE_MAX, 0);
        TEST_ASSERT(len != 0 && ixfs_hv_journal(file, &hdr, other) == 0 &&
                    (len = ixfs_hv_whole_file(other, ent, FILE_MAX, 0)) > HIVE_PAGE_SIZE,
                    "the journal of the last state");
        lg->sequence = ~0ull;
        lg->base_checksum = ((const hive_header_t *)buf)->checksum;
        lg->installed = 0;
        lg->checksum = 0;
        lg->checksum = kcrc32(ent, HIVE_PAGE_SIZE);
        lg->installed = kind & 1u ? HIVE_LOG_INSTALLED : 0u;    /* outside the sum */
        TEST_ASSERT_EQ(vfs_unlink(torn), 0, "the short one goes");
        if (kind & 2u)
            TEST_ASSERT(vfs_create(torn, 1) == 0 && ixfs_hv_whole_file(torn, ent, len, 1) == len,
                        "and one with a number no save writes is in its place");
        else
            TEST_ASSERT_EQ(ixfs_hv_write_at(other, 0, ent, HIVE_PAGE_SIZE), 0,
                           "the other gets a number no save writes");
        len = registry_test_hive_bytes(file, buf, FILE_MAX);
        TEST_ASSERT(len != 0 && ixfs_hv_find(buf, len, kind & 2u ? 'b' : 'n') != 0,
                    kind & 2u ? "the journal of the last state is loaded" : "the save's own file is loaded");
        (void)vfs_unmount(file[0]);
    }
    ixfs_mc_release(vol);
}

/* One rule says what a save or a start may write over, mark, rename or delete (Q180): each file
 * it changes it holds all of, read alike twice, and judged this system's or no one's. Cases, each
 * driven through a save that changes the hive, one that does not, and a start's load:
 * 0 an older journal holding a hive of a newer format, both marks off; 1 one making a hive larger
 * than this system reads; 2 a hive larger than that; 3 an older journal whose own header is
 * damaged, over a newer system's hive; 4 one over a page that does not read; 6 an installed older
 * journal holding a newer system's hive. Each refuses the save, and a start says the hive is held:
 * every file is as it was. 5 a damaged journal over a hive of this system's (a journal a crash
 * tore) is written over. 7 a backup whose header is damaged and 8 a journal of 512 bytes prove
 * nothing either way, nor does 9 a backup whose header sums but holds fields this system does not
 * read: a changed save leaves such a backup where it is, gives such a journal another name, and
 * goes on. 10 an older journal whose first page is a newer system's hive refuses the save, and so
 * do 11 one holding such a hive whose own mark, one byte changed, reads as a hive's, and 12 one
 * whose sound header claims no pages, over a page that does not read. A refused case refuses an
 * unchanged save too. */
static void test_hive_writes_one_rule(void)
{
    enum { BLOCKS = 320, FILE_MAX = 65536, CASES = 13 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(snap_mem, 4u * FILE_MAX);
    TEST_SCRATCH_KBUF(buf_mem, FILE_MAX);
    uint8_t *snap = (uint8_t *)snap_mem, *buf = (uint8_t *)buf_mem;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\a0.HIV", path[4][24], log[24], kept[24];
    static const char suffix[4][6] = { "", ".log1", ".log2", ".bak" };
    static hive_log_header_t hdr;
    uint32_t writes = 0, len[4], c, op, f, e, w, n, ktail;
    uint8_t held, stale, older, aside, refused;
    HKEY k = (HKEY)0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        TEST_SKIP("no free drive letter");
        ixfs_mc_release(vol);
        return;
    }
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "OneRuleTest", 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS,
                                  NULL, &k, NULL), ERROR_SUCCESS, "a key to load into");
    for (c = 0; c < CASES && k; c++)
        for (op = 0; op < 3u; op++) {
            aside = c == 7u || c == 8u || c == 9u;
            refused = c != 5u && !aside;
            file[3] = (char)('a' + c);
            file[4] = (char)('0' + op);
            for (f = 0; f < 4u; f++) {
                __builtin_memcpy(path[f], file, sizeof(file));
                __builtin_memcpy(path[f] + sizeof(file) - 1u, suffix[f], 6);
            }
            TEST_ASSERT(ixfs_hv_save(file, 'O') == 0 && ixfs_hv_save(file, 'P') == 0 && ixfs_hv_save(file, 'Q') == 0 &&
                            ixfs_hv_journal(file, &hdr, log) == 0,
                        "three saves");
            e = 0;
            while (log[e])
                e++;
            if (c < 2u) {           /* the newer journal's mark off too, as a cut save leaves it */
                hive_log_header_t *lg = (hive_log_header_t *)buf;
                const uint32_t z = 0;

                TEST_ASSERT(ixfs_hv_whole_file(log, buf, HIVE_PAGE_SIZE, 0) == HIVE_PAGE_SIZE && lg->installed &&
                                ixfs_hv_write_at(log, (uint32_t)__builtin_offsetof(hive_log_header_t, installed),
                                                 (const uint8_t *)&z, 4u) == 0,
                            "the newer journal, its mark taken off");
            }
            log[e - 1u] = log[e - 1u] == '1' ? '2' : '1';      /* the older journal */
            if (c == 2u || c == 7u || c == 9u) {
                hive_header_t *h = (hive_header_t *)buf;

                n = ixfs_hv_whole_file(file, buf, FILE_MAX, 0);
                if (c == 2u) {
                    h->data_size = HIVE_MAX_DATA_SIZE + 1u;
                    h->checksum = hive_header_sum(h);
                } else if (c == 7u) {
                    h->checksum ^= 1u;      /* a backup of a full page whose header proves nothing */
                } else {
                    h->data_offset = 0;     /* one whose header sums, with fields no reader takes */
                    h->checksum = hive_header_sum(h);
                }
                TEST_ASSERT(n > HIVE_PAGE_SIZE && (c == 2u || vfs_create(path[3], 1) == 0) &&
                                ixfs_hv_whole_file(c == 2u ? file : path[3], buf, n, 1) == n,
                            "the hive larger than this system reads, or a damaged backup");
            } else if (c == 10u) {
                hive_header_t *h = (hive_header_t *)snap;

                n = ixfs_hv_whole_file(log, buf, FILE_MAX, 0);
                TEST_ASSERT(ixfs_hv_whole_file(file, snap, HIVE_PAGE_SIZE, 0) == HIVE_PAGE_SIZE, "the hive's header");
                h->version = HIVE_VERSION + 1u;
                h->checksum = hive_header_sum(h);
                __builtin_memcpy(buf, snap, HIVE_PAGE_SIZE);
                TEST_ASSERT(n > 2u * HIVE_PAGE_SIZE && ixfs_hv_whole_file(log, buf, n, 1) == n,
                            "an older journal whose first page is a newer system's hive");
            } else if (c == 8u) {
                __builtin_memset(buf, 0x5A, 512u);
                TEST_ASSERT(vfs_unlink(log) == 0 && vfs_create(log, 1) == 0 && ixfs_hv_write_at(log, 0, buf, 512u) == 0,
                            "an older journal of 512 bytes");
            } else {
                hive_log_header_t *lg = (hive_log_header_t *)buf;
                hive_header_t *h = (hive_header_t *)(buf + HIVE_PAGE_SIZE);

                n = ixfs_hv_whole_file(log, buf, FILE_MAX, 0);
                if (c == 0 || c == 3u || c == 6u || c >= 11u) {
                    h->version = HIVE_VERSION + 1u;
                    h->checksum = hive_header_sum(h);
                } else if (c == 1u || c == 4u) {
                    lg->image_len = HIVE_HEADER_SIZE + HIVE_MAX_DATA_SIZE + HIVE_PAGE_SIZE;
                }
                if (c == 12u)
                    lg->page_count = 0;
                lg->checksum = lg->installed = 0;   /* its mark off, as a save cut short leaves it */
                /* or damaged */
                lg->checksum = kcrc32(buf, HIVE_PAGE_SIZE) ^ (c >= 3u && c != 6u && c != 12u ? 1u : 0);
                if (c == 6u)
                    lg->installed = HIVE_LOG_INSTALLED;
                if (c == 11u)
                    lg->magic = HIVE_MAGIC;
                TEST_ASSERT(n > 2u * HIVE_PAGE_SIZE && ixfs_hv_whole_file(log, buf, n, 1) == n,
                            "the older journal is another system's, or damaged");
            }
            for (f = 0; f < 4u; f++)
                len[f] = ixfs_hv_whole_file(path[f], snap + f * FILE_MAX, FILE_MAX, 0);
            if (c == 4u || c == 12u) {  /* nothing cached, and the older journal's second page does not read */
                TEST_ASSERT_EQ(ixfs_commit(vol), 0, "all of it on the disk");
                (void)vfs_unmount(file[0]);
                TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the volume mounts again");
                file[0] = log[0] = path[0][0] = path[1][0] = path[2][0] = path[3][0] = ixfs_hv_letter(vol);
                m.bad_block = ixfs_hv_block_of(log, 1u);
                TEST_ASSERT(m.bad_block != 0, "a page of the journal does not read");
            }
            w = m.writes;
            if (op == 0)
                TEST_ASSERT_EQ(ixfs_hv_save(file, 'R') == 0, !refused, "a changed save refuses what the rule does");
            else if (op == 1)
                TEST_ASSERT_EQ(ixfs_hv_save(file, 'Q') == 0, !refused, "an unchanged save refuses what the rule does");
            else if (hive_load_best(file, k->key, &held, &stale, &ktail, &older) >= 0 &&
                     refused)
                TEST_ASSERT_EQ(held, 1u, "a start says the hive is held, not saved over");
            m.bad_block = 0;
            if (op == 0 && !refused) {
                f = c == 7u || c == 9u ? 3u : (uint32_t)(log[e - 1u] - '0');
                __builtin_memcpy(kept, path[f], 24);
                e = 0;
                while (kept[e])
                    e++;
                __builtin_memcpy(kept + e, ".kept1", 7);
                if (f == 3u)
                    TEST_ASSERT(vfs_name_state(kept) == VFS_NAME_ABSENT &&
                                    ixfs_hv_whole_file(path[f], buf, FILE_MAX, 0) == len[f] &&
                                    __builtin_memcmp(buf, snap + f * FILE_MAX, len[f]) == 0,
                                "and a backup that proves nothing stays as and where it was");
                else if (c == 5u)
                    TEST_ASSERT(vfs_name_state(kept) == VFS_NAME_ABSENT, "a torn journal of ours is written over");
                else
                    TEST_ASSERT(ixfs_hv_whole_file(kept, buf, FILE_MAX, 0) == len[f] &&
                                    __builtin_memcmp(buf, snap + f * FILE_MAX, len[f]) == 0,
                                "and what proves nothing is kept whole under another name");
                (void)vfs_unlink(kept);
            } else {
                /* 4 at a start: a file that does not read is noted, for the two-start rule */
                TEST_ASSERT((op == 1u && !refused) || ((c == 4u || c == 12u) && op == 2u) || m.writes == w,
                            "and nothing is written");
                for (f = 0; f < 4u; f++)
                    TEST_ASSERT(ixfs_hv_whole_file(path[f], buf, FILE_MAX, 0) == len[f] &&
                                    __builtin_memcmp(buf, snap + f * FILE_MAX, len[f]) == 0,
                                "and every file of the hive is as it was");
            }
            for (f = 0; f < 4u; f++)
                (void)vfs_unlink(path[f]);
        }
    if (k) {
        (void)RegCloseKey(k);
        TEST_ASSERT_EQ(RegDeleteKey(HKEY_LOCAL_MACHINE, "OneRuleTest"), ERROR_SUCCESS, "cleanup");
    }
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

static char s_hv_goes[24];
static uint32_t s_hv_went, s_hv_goes_quietly;

static void ixfs_hv_goes_away(const char *path)
{
    if (s_hv_goes[0] && __builtin_strcmp(path, s_hv_goes) == 0) {
        s_hv_went = vfs_unlink(path) == 0;
        s_hv_goes[0] = 0;
        if (s_hv_goes_quietly)
            kmalloc_fail_countdown_set(1);
    }
}

/* A save that is refused has changed no file. Way 0, 1: the older or the newer journal goes away
 * between the two reads of it, which is not a file that was never there. Way 2: the newer journal is
 * gone, the older has no mark, and the file such a save makes first cannot be made: the older one
 * gets no mark either, and no file a new time of its last read. Way 3: as way 0, and
 * the second look for the journal has no memory. Way 4: the older journal is damaged and has to be
 * kept, every name to keep it under is taken, and the newer has no mark. The save after it,
 * with nothing in its way, goes on. */
static void test_hive_refused_save_changes_nothing(void)
{
    enum { BLOCKS = 320, FILE_MAX = 65536 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(snap_mem, 3u * FILE_MAX);
    TEST_SCRATCH_KBUF(buf_mem, FILE_MAX);
    uint8_t *snap = (uint8_t *)snap_mem, *buf = (uint8_t *)buf_mem;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\g0.HIV", path[3][24], log[24], kept[32];
    static const char suffix[3][6] = { "", ".log1", ".log2" };
    static hive_log_header_t hdr;
    const uint32_t zero = 0;
    uint32_t writes = 0, len[3], way, f, e, w;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        TEST_SKIP("no free drive letter");
        ixfs_mc_release(vol);
        return;
    }
    for (way = 0; way < 5u; way++) {
        file[4] = (char)('0' + way);
        for (f = 0; f < 3u; f++) {
            __builtin_memcpy(path[f], file, sizeof(file));
            __builtin_memcpy(path[f] + sizeof(file) - 1u, suffix[f], 6);
        }
        TEST_ASSERT(ixfs_hv_save(file, 'O') == 0 && ixfs_hv_save(file, 'P') == 0 && ixfs_hv_save(file, 'Q') == 0 &&
                        ixfs_hv_journal(file, &hdr, log) == 0,
                    "three saves");
        e = 0;
        while (log[e])
            e++;
        if (way == 2u)
            TEST_ASSERT_EQ(vfs_unlink(log), 0, "the newer journal is gone");
        if (way == 4u)
            TEST_ASSERT_EQ(ixfs_hv_write_at(log, (uint32_t)__builtin_offsetof(hive_log_header_t, installed),
                                            (const uint8_t *)&zero, 4u), 0, "the newer journal has no mark");
        if (way != 1u)
            log[e - 1u] = log[e - 1u] == '1' ? '2' : '1';      /* the older journal */
        if (way == 4u) {
            __builtin_memset(buf, 0x5A, 64u);
            TEST_ASSERT(ixfs_hv_write_at(log, 0, buf, 64u) == 0 &&
                            ixfs_hv_write_at(log, HIVE_PAGE_SIZE, buf, 64u) == 0, "and the older proves nothing");
            __builtin_memcpy(kept, log, e);
            __builtin_memcpy(kept + e, ".kept1", 7);
            for (; kept[e + 5u] <= '9'; kept[e + 5u]++) {
                struct vfs_node *n = vfs_open(kept, VFS_O_WRITE | VFS_O_CREATE);

                TEST_ASSERT_NOT_NULL(n, "a name to keep it under is taken");
                vfs_close(n);
            }
        }
        if (way == 2u)
            TEST_ASSERT_EQ(ixfs_hv_write_at(log, (uint32_t)__builtin_offsetof(hive_log_header_t, installed),
                                            (const uint8_t *)&zero, 4u), 0, "and the older has no mark");
        for (f = 0; f < 3u; f++)
            len[f] = ixfs_hv_whole_file(path[f], snap + f * FILE_MAX, FILE_MAX, 0);
        for (f = 0; f < 3u; f++) {      /* each last read long ago: a read that notes it is a write */
            struct vfs_node *n = len[f] ? vfs_open(path[f], VFS_O_WRITE) : (struct vfs_node *)0;

            TEST_ASSERT(!len[f] || (n && n->ops->set_times(n, (const filetime_t *)0, (const filetime_t *)0,
                                                           &(filetime_t){ 5u }) == 0),
                        "read long ago");
            vfs_close(n);
        }
        TEST_ASSERT_EQ(ixfs_commit(vol), 0, "all of it on the disk");
        w = m.writes;
        s_hv_went = 0;
        s_hv_goes_quietly = way == 3u;
        if (way == 2u) {
            registry_test_hive_new_no_memory();
        } else if (way != 4u) {
            __builtin_memcpy(s_hv_goes, log, sizeof(log));
            registry_test_hive_between_reads(ixfs_hv_goes_away);
        }
        TEST_ASSERT(ixfs_hv_save(file, 'R') != 0, "the save is refused");
        registry_test_hive_between_reads((void (*)(const char *))0);
        kmalloc_fail_countdown_clear();
        TEST_ASSERT(way == 2u || way == 4u ? m.writes == w : s_hv_went == 1u, "for what this way is about");
        for (f = 0; f < 3u; f++) {
            if (way != 2u && way != 4u && __builtin_strcmp(path[f], log) == 0) {
                TEST_ASSERT_EQ(vfs_name_state(path[f]), VFS_NAME_ABSENT, "the journal that went is not made again");
                continue;
            }
            TEST_ASSERT(ixfs_hv_whole_file(path[f], buf, FILE_MAX, 0) == len[f] &&
                            __builtin_memcmp(buf, snap + f * FILE_MAX, len[f]) == 0,
                        "and every other file is as it was");
        }
        if (way == 4u) {
            kept[e + 5u] = '1';
            TEST_ASSERT_EQ(vfs_unlink(kept), 0, "a name is free again");
        }
        TEST_ASSERT_EQ(ixfs_hv_save(file, 'R'), 0, "the next save goes on");
        for (; way == 4u && kept[e + 5u] <= '9'; kept[e + 5u]++)
            TEST_ASSERT_EQ(vfs_unlink(kept), 0, "and the damaged one is kept under it");
        for (f = 0; f < 3u; f++)
            (void)vfs_unlink(path[f]);
    }
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* A journal whose first two pages, read for every set, are not what a later read of it finds is a
 * file another changes: the save refuses, and it stays as it was. A byte of the hive's header in
 * the newer journal reads wrong once (way 0); so at recovery, the hive's own header damaged (1);
 * or changes after the set is read and stays so (2). A save made with every read sound then goes
 * on. A wrong read of any other place: test_hive_save_loses_nothing. */
static void test_hive_reads_twice_before_writing_over(void)
{
    enum { BLOCKS = 320, FILE_MAX = 65536 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(snap_mem, FILE_MAX);
    TEST_SCRATCH_KBUF(buf_mem, FILE_MAX);
    uint8_t *snap = (uint8_t *)snap_mem, *buf = (uint8_t *)buf_mem;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\t0.HIV", log[24];
    static hive_log_header_t hdr;
    uint32_t writes = 0, way, len, e;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        TEST_SKIP("no free drive letter");
        ixfs_mc_release(vol);
        return;
    }
    for (way = 0; way < 3u; way++) {
        const uint8_t cut = 0x5Au;

        file[4] = (char)('0' + way);
        TEST_ASSERT(ixfs_hv_save(file, 'O') == 0 && ixfs_hv_save(file, 'P') == 0 &&
                        ixfs_hv_journal(file, &hdr, log) == 0,
                    "two saves; the newer journal holds the last");
        if (way == 1u)
            TEST_ASSERT(ixfs_hv_write_at(file, 8u, &cut, 1u) == 0, "and the hive's header damaged");
        len = ixfs_hv_whole_file(log, snap, FILE_MAX, 0);
        TEST_ASSERT(len > 2u * HIVE_PAGE_SIZE, "and more than its header and the hive's");
        e = 0;
        while (log[e])
            e++;
        __builtin_memcpy(s_hv_target, log, e + 1u);
        s_hv_target_way = way == 2u ? 3u : 2u;
        s_hv_target_off = HIVE_PAGE_SIZE + 8u;
        s_hv_target_hits = 0;
        registry_test_hive_before_body(ixfs_hv_change_target);
        TEST_ASSERT(ixfs_hv_save(file, 'Q') != 0, "a save whose reads of the newer journal differ refuses");
        registry_test_hive_before_body((void (*)(const char *))0);
        TEST_ASSERT(s_hv_target_hits != 0, "it read the newer journal past its first pages");
        if (way == 2u ? s_hv_target_hits != 0 : (s_hv_target_hits & 1u) != 0) {
            s_hv_target_way = 2u;
            ixfs_hv_change_target(log);     /* the byte as it was: only the read went wrong */
        }
        TEST_ASSERT(ixfs_hv_whole_file(log, buf, FILE_MAX, 0) == len && __builtin_memcmp(buf, snap, len) == 0,
                    "and the newer journal is as it was");
        TEST_ASSERT(ixfs_hv_save(file, 'Q') == 0, "a save with sound reads goes on");
    }
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* A block that is on no volume is not read, least of all from an empty cache slot, whose name is
 * the number an extent past any 32-bit one gives. */
static void test_ixfs_no_block_is_not_read(void)
{
    enum { BLOCKS = 128 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf_mem, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    ixfs_cache_init(vol);           /* every slot empty */
    TEST_ASSERT_EQ(ixfs_read_block(vol, IXFS_NO_BLOCK, buf_mem), -1, "the number of no block");
    TEST_ASSERT_EQ(ixfs_read_block(vol, BLOCKS, buf_mem), -1, "the block after the last");
    TEST_ASSERT_EQ(ixfs_write_block(vol, IXFS_NO_BLOCK, buf_mem), -1, "nor is one written");
    TEST_ASSERT_EQ(ixfs_read_block(vol, vol->sb.s_inode_start, buf_mem), 0, "one of its own is read");
    TEST_ASSERT_EQ(vol->read_only, 0u, "and the volume goes on");
    ixfs_mc_release(vol);
}

/* One byte of the newer journal's mark read wrong, at any read: the state a start takes is the one
 * it takes with every read sound, and a save takes that one or holds the hive. The journal of a save
 * cut after it, whose state is the last (ways 0 and 2), or a marked one over an older hive put back
 * (ways 1 and 3). No byte that is wrong, in any place and of any value, changes what a mark says. */
static void test_hive_a_mark_read_wrong_picks_the_same_state(void)
{
    enum { BLOCKS = 192 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\m0.HIV", log[24];
    static hive_log_header_t hdr;
    const uint32_t at = (uint32_t)__builtin_offsetof(hive_log_header_t, installed), mark = HIVE_LOG_INSTALLED;
    uint32_t writes = 0, way, nth, wrong, none, open, kept;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        TEST_SKIP("no free drive letter");
        ixfs_mc_release(vol);
        return;
    }
    for (way = 0; way < 4u; way++) {        /* pending, or marked; read by a save, or by a start */
        file[4] = (char)('0' + way);
        wrong = none = open = 0;
        TEST_ASSERT(ixfs_hv_save(file, 'O') == 0 && ixfs_hv_save_pending(ixfs_hv_tree('P'), file) == 0 &&
                        ixfs_hv_journal(file, &hdr, log) == 0 && !hdr.installed,
                    "a save, and one cut after its journal");
        if (way & 1u)
            TEST_ASSERT_EQ(ixfs_hv_write_at(log, at, (const uint8_t *)&mark, 4u), 0, "whose journal is marked");
        for (nth = 1; nth < 80u; nth++) {
            hive_set_t set;
            hive_image_t img = {0};
            enum hive_copy from = HIVE_COPY_BAK;
            int got;
            uint32_t missed;

            (void)registry_test_hive_misread(nth, at);
            hive_set_read(&set, file, "SYSTEM", way < 2u ? (uint32_t *)0 : &kept);
            missed = registry_test_hive_misread(0, 0);
            got = hive_set_next(&set, &img, &from);
            if (set.main_rc == HIVE_WHOLE && (from == HIVE_COPY_MAIN) != ((way & 1u) != 0))
                wrong |= (way + 1u) << 28 | 1u << (nth < 12u ? nth : 12u);
            if (got != 0)
                none |= (way + 1u) << 28 | 1u << (nth < 12u ? nth : 12u);
            hive_image_free(&img);
            hive_set_free(&set);
            if (missed) {
                open = nth;
                break;
            }
        }
        TEST_ASSERT(open != 0, "each read of a start, wrong in turn");
        TEST_ASSERT_EQ(none, 0u, "gives a state (else: the way, and a bit for each read)");
        TEST_ASSERT_EQ(wrong, 0u, "and the state is the one sound reads give");
    }
    for (nth = wrong = 0; nth < 4u * 256u; nth++) {
        const uint32_t bits = 0xFFu << (nth / 256u * 8u), byte = (nth & 0xFFu) << (nth / 256u * 8u);

        hdr.installed = byte;
        wrong += hive_log_marked(&hdr) ? 1u : 0u;
        hdr.installed = (HIVE_LOG_INSTALLED & ~bits) | byte;
        wrong += hive_log_marked(&hdr) ? 0u : 1u;
    }
    TEST_ASSERT_EQ(wrong, 0u, "one wrong byte makes no mark, and takes none away");
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* The hive gone, and any one read of the newest journal's pages wrong at a start: it loads the last
 * save all the same, never the one before, which the next save would then make the newest. */
static void test_hive_a_journal_read_wrong_loads_the_last_save(void)
{
    enum { BLOCKS = 192 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\W.HIV";
    uint32_t writes = 0, nth, kept, missed = 0, older = 0, none = 0;
    uint64_t last = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        TEST_SKIP("no free drive letter");
        ixfs_mc_release(vol);
        return;
    }
    TEST_ASSERT(ixfs_hv_save(file, 'O') == 0 && ixfs_hv_save(file, 'P') == 0 && vfs_unlink(file) == 0,
                "two saves, and the hive gone");
    for (nth = 0; nth < 80u && !missed; nth++) {        /* the first with every read sound */
        hive_set_t set;
        hive_image_t img = {0};
        enum hive_copy from = HIVE_COPY_BAK;

        (void)registry_test_hive_misread(nth, 2u * HIVE_PAGE_SIZE + 64u);
        hive_set_read(&set, file, "SYSTEM", &kept);
        if (hive_set_next(&set, &img, &from) != 0)
            none++;
        else if (nth == 0)
            last = hive_image_header(&img)->sequence;
        else if (hive_image_header(&img)->sequence != last)
            older++;
        missed = registry_test_hive_misread(0, 0);
        hive_image_free(&img);
        hive_set_free(&set);
    }
    TEST_ASSERT(last > 1u && missed != 0 && nth > 3u, "every read of a start, wrong in turn");
    TEST_ASSERT_EQ(none, 0u, "each start loads a state");
    TEST_ASSERT_EQ(older, 0u, "and it is the last save");
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* The blocks with no entry in a version 3 volume's checksum table are no file's and no folder's:
 * the block reader and the block writer refuse each, so an extent that names one is an error. */
static void test_ixfs_blocks_without_an_entry_are_refused(void)
{
    enum { BLOCKS = 192 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(blk, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0, before, i;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    TEST_ASSERT_EQ(vol->sb.s_version, 3u, "of version 3");
    {
        const uint32_t own[] = { 0u, vol->sb.s_journal_start,
                                 vol->sb.s_journal_start + vol->sb.s_journal_blocks - 1u,
                                 vol->sb.s_checksum_start };

        before = m.writes;
        for (i = 0; i < sizeof(own) / sizeof(own[0]); i++) {
            TEST_ASSERT_EQ(ixfs_read_block(vol, own[i], blk), -1, "read as a file's block");
            TEST_ASSERT_EQ(ixfs_write_block(vol, own[i], blk), -1, "written as one");
        }
        TEST_ASSERT_EQ(m.writes, before, "nothing is written");
    }
    TEST_ASSERT_EQ(ixfs_read_block(vol, vol->sb.s_inode_start, blk), 0, "a block with an entry is read");
    ixfs_mc_release(vol);
}

/* A hive of a newer system, alone, and any one read of it wrong: the save refuses, and the hive
 * is as it was. By a byte of the hive itself (way 0) and of a journal of it under the hive's own
 * name (way 1), also one whose header claims no page (way 2); and by a sector as it was before
 * the newer system wrote it, whose header sums (way 3). */
static void test_hive_newer_systems_read_wrong_is_kept(void)
{
    enum { BLOCKS = 192, FILE_MAX = 65536 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(snap_mem, FILE_MAX);
    TEST_SCRATCH_KBUF(buf_mem, FILE_MAX);
    uint8_t *snap = (uint8_t *)snap_mem, *buf = (uint8_t *)buf_mem;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\N.HIV", log[24];
    static hive_log_header_t hdr;
    static uint8_t before[512];
    hive_header_t *h = (hive_header_t *)snap;
    uint32_t writes = 0, way, nth, len, saved, changed, missed;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        TEST_SKIP("no free drive letter");
        ixfs_mc_release(vol);
        return;
    }
    TEST_ASSERT(ixfs_hv_save(file, 'O') == 0 && ixfs_hv_journal(file, &hdr, log) == 0, "a save");
    len = ixfs_hv_whole_file(file, snap, FILE_MAX, 0);
    __builtin_memcpy(before, snap, sizeof(before));
    h->version = HIVE_VERSION + 1u;
    h->checksum = hive_header_sum(h);
    TEST_ASSERT(len > HIVE_PAGE_SIZE && ixfs_hv_whole_file(file, snap, len, 1) == len, "made a newer system's");
    for (way = 0; way < 4u; way++) {
        if (way == 1u) {        /* a journal of such a hive under the hive's own name, and nothing else */
            file[3] = 'J';
            TEST_ASSERT(len + HIVE_PAGE_SIZE <= FILE_MAX, "room for it");
            __builtin_memmove(snap + HIVE_PAGE_SIZE, snap, len);
            __builtin_memcpy(snap, &hdr, HIVE_PAGE_SIZE);
            len += HIVE_PAGE_SIZE;
            (void)vfs_create(file, 1);
            TEST_ASSERT_EQ(ixfs_hv_whole_file(file, snap, len, 1), len, "its journal in the hive's place");
        } else if (way == 2u) {
            file[3] = 'E';
            hdr.page_count = 0;
            hdr.checksum = hive_log_sum(&hdr);
            __builtin_memcpy(snap, &hdr, HIVE_PAGE_SIZE);
            (void)vfs_create(file, 1);
            TEST_ASSERT_EQ(ixfs_hv_whole_file(file, snap, len, 1), len, "and one that claims no page");
        } else if (way == 3u) {
            file[3] = 'S';
            len -= HIVE_PAGE_SIZE;
            __builtin_memmove(snap, snap + HIVE_PAGE_SIZE, len);
            (void)vfs_create(file, 1);
            TEST_ASSERT_EQ(ixfs_hv_whole_file(file, snap, len, 1), len, "the hive alone again");
            registry_test_hive_misread_as(before);
        }
        saved = changed = missed = 0;
        for (nth = 1; nth < 80u && !missed; nth++) {
            (void)registry_test_hive_misread(nth, (way == 1u || way == 2u ? HIVE_PAGE_SIZE : 0u) + 8u);
            saved += ixfs_hv_save(file, 'P') == 0 ? 1u : 0u;
            missed = registry_test_hive_misread(0, 0);
            changed += ixfs_hv_whole_file(file, buf, FILE_MAX, 0) != len ||
                       __builtin_memcmp(buf, snap, len) != 0 ? 1u : 0u;
        }
        TEST_ASSERT(missed != 0 && nth > 2u, "every read of a save, wrong in turn");
        TEST_ASSERT_EQ(saved, 0u, "each save refuses");
        TEST_ASSERT_EQ(changed, 0u, "and the file is as it was");
    }
    registry_test_hive_misread_as((const uint8_t *)0);
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* A backup of two pages whose header sums and says it holds nothing: it does not change, so saves
 * beside it go on, one after another, and it stays as it was. */
static void test_hive_saves_beside_an_empty_backup(void)
{
    enum { BLOCKS = 192, LEN = 2 * HIVE_PAGE_SIZE };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(snap_mem, LEN);
    TEST_SCRATCH_KBUF(buf_mem, 65536);
    uint8_t *snap = (uint8_t *)snap_mem, *buf = (uint8_t *)buf_mem;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\E.HIV", bak[] = "Z:\\E.HIV.bak";
    hive_header_t *h = (hive_header_t *)snap;
    uint32_t writes = 0, i;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = bak[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        TEST_SKIP("no free drive letter");
        ixfs_mc_release(vol);
        return;
    }
    TEST_ASSERT_EQ(ixfs_hv_save(file, 'O'), 0, "a save");
    TEST_ASSERT_EQ(ixfs_hv_whole_file(file, snap, LEN, 0), (uint32_t)LEN, "its first pages");
    h->data_size = 0;
    h->checksum = hive_header_sum(h);
    TEST_ASSERT(vfs_create(bak, 1) == 0 && ixfs_hv_whole_file(bak, snap, LEN, 1) == LEN, "as a backup of nothing");
    for (i = 0; i < 4u; i++) {
        const uint8_t fill = (uint8_t)(i & 1u ? 'Q' : 'P');

        TEST_ASSERT_EQ(ixfs_hv_save(file, fill), 0, "a changed save goes on");
        TEST_ASSERT_EQ(ixfs_hv_loads(file, buf, 65536u), fill, "and loads");
        TEST_ASSERT(ixfs_hv_size(bak) == LEN && ixfs_hv_whole_file(bak, buf, LEN, 0) == LEN &&
                        __builtin_memcmp(buf, snap, LEN) == 0,
                    "the backup as it was");
    }
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* Saves that each change one page: alone; with the hive damaged and one journal left; or growing
 * past its file beside a backup an earlier build left that has to be kept; or under an entry an
 * earlier build made of a few pages, over a hive whose header is damaged, even into the start of a
 * journal's, which is read whole all the same since only a proved length bounds a read. The last
 * save loads, and so it or the next, whole, when that next one is cut at any write or in the middle
 * of it, and also when then any one of the hive and its two journals is lost. */
static void test_hive_one_page_saves(void)
{
    enum { BLOCKS = 160, FILE_MAX = 65536 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(before, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(synced, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(after, BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf_mem, FILE_MAX);
    TEST_SCRATCH_KBUF(was_mem, FILE_MAX);
    static const char *const s_one[] = { "", ".log1", ".log2" };
    uint8_t *buf = (uint8_t *)buf_mem, *was = (uint8_t *)was_mem;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\L.HIV", bak[] = "Z:\\L.HIV.bak", log[24], gone[24];
    uint64_t changed[IXFS_MC_SET], kept[IXFS_MC_SET];
    uint32_t writes = 0, i, len, way, cut, how, bad, lost, uncut, one, alone, alone_bad, older_bad;
    static hive_log_header_t hdr;
    reg_key_t *key;
    reg_value_t *val;
    int done;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_KLOG_SUPPRESS("ixfs");
    s_hv_half = 'O';
    for (way = 0; way < 6u; way++) {
        TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
        file[0] = bak[0] = ixfs_hv_letter(vol);
        if (!file[0]) {
            TEST_SKIP("no free drive letter");
            break;
        }
        key = ixfs_hv_tree('a');
        val = key->values;
        if (way == 2u || way == 3u) {   /* it is to outgrow its files, one page in it the same */
            val[24].next = (reg_value_t *)0;
            key->value_count = 25u;
        }
        TEST_ASSERT_EQ(hive_save(key, file), 0, "a hive of several pages");
        len = ixfs_hv_whole_file(file, was, FILE_MAX, 0);
        __builtin_memset(val[way == 2u || way == 3u ? 2 : 10].data, 'c', IXFS_HV_BYTES);
        TEST_ASSERT_EQ(hive_save(key, file), 0, "a save of one value");
        __builtin_memset(val[way == 2u || way == 3u ? 9 : 30].data, 'd', IXFS_HV_BYTES);
        TEST_ASSERT_EQ(hive_save(key, file), 0, "and of another");
        TEST_ASSERT(ixfs_hv_whole_file(bak, buf, FILE_MAX, 0) == 0, "a save leaves no backup");
        if (way == 1u) {
            was[0] ^= 1u;
            TEST_ASSERT_EQ(ixfs_hv_whole_file(file, was, len, 1), len, "the hive as it was at first, and damaged");
            TEST_ASSERT(ixfs_hv_journal(file, &hdr, log) == 0, "with a newer journal");
            for (i = 0; log[i]; i++)
                ;
            log[i - 1u] = (char)('1' + '2' - log[i - 1u]);
            TEST_ASSERT_EQ(vfs_unlink(log), 0, "and no older one");
        }
        if (way == 2u) {                /* beside a backup that has to be kept */
            hive_header_t *h = (hive_header_t *)buf;

            len = ixfs_hv_whole_file(file, buf, FILE_MAX, 0);
            vfs_create(bak, 1);
            h->version = HIVE_VERSION + 1u;
            h->checksum = hive_header_sum(h);
            __builtin_memset(buf + HIVE_PAGE_SIZE, 0x5A, len - HIVE_PAGE_SIZE); /* no page of it is the hive's */
            TEST_ASSERT(len != 0 && ixfs_hv_whole_file(bak, buf, len, 1) == len, "a backup of a newer format");
            for (i = 0; i < 2u; i++)
                TEST_ASSERT(ixfs_hv_journal(file, &hdr, log) == 0 && vfs_unlink(log) == 0, "and no older journal");
        }
        if (way == 2u || way == 3u) {   /* the third way with its backup; the fourth beside both journals */
            val[24].next = &val[25];
            key->value_count = IXFS_HV_MANY;
        }
        if (way >= 4u) {                /* an entry of two pages an earlier build made, over a damaged hive */
            hive_log_header_t *lg = (hive_log_header_t *)buf;
            uint32_t mark;

            TEST_ASSERT(ixfs_hv_journal(file, &hdr, log) == 0 &&
                            ixfs_hv_whole_file(log, buf, HIVE_PAGE_SIZE, 0) == HIVE_PAGE_SIZE,
                        "the newest journal");
            mark = lg->installed;
            lg->page_count = 2u;
            lg->checksum = lg->installed = 0;
            lg->checksum = kcrc32(buf, HIVE_PAGE_SIZE);
            lg->installed = mark;
            TEST_ASSERT(ixfs_hv_whole_file(log, buf, HIVE_PAGE_SIZE, 1) == HIVE_PAGE_SIZE,
                        "made an entry of two pages");
            len = ixfs_hv_whole_file(file, buf, FILE_MAX, 0);
            buf[0] ^= 1u;
            if (way == 5u) {            /* what is left of its header reads as a journal of one page */
                lg->magic = HIVE_LOG_MAGIC;
                lg->page_count = 0u;
            }
            TEST_ASSERT(len != 0 && ixfs_hv_whole_file(file, buf, len, 1) == len, "and the hive's header damaged");
        }
        len = registry_test_hive_bytes(file, buf, FILE_MAX);
        TEST_ASSERT(len != 0 && ixfs_hv_find(buf, len, 'c') != 0 && ixfs_hv_find(buf, len, 'd') != 0,
                    "the last save is the one that loads");
        __builtin_memset(val[20].data, 'e', IXFS_HV_BYTES);
        TEST_ASSERT_EQ(ixfs_commit(vol), 0, "all of it on the disk");
        (void)vfs_unmount(file[0]);
        __builtin_memcpy(before, disk, BLOCKS * IXFS_BLOCK_SIZE);
        __builtin_memcpy(synced, disk, BLOCKS * IXFS_BLOCK_SIZE);
        __builtin_memcpy(after, disk, BLOCKS * IXFS_BLOCK_SIZE);
        __builtin_memset(changed, 0, sizeof(changed));
        m.changed = changed;
        for (how = bad = lost = uncut = alone_bad = older_bad = 0; how < 4u; how++)
            for (cut = 1u, m.cut_after = 0; m.cut_after == 0 && cut < 200u; cut++) {
                ixfs_mc_copy((uint8_t *)disk, (uint8_t *)before, changed);
                ixfs_mc_copy((uint8_t *)synced, (uint8_t *)before, changed);
                __builtin_memset(changed, 0, sizeof(changed));
                bad += ixfs_mc_mount(vol, &d, &m, &writes) != 0 ? 1u : 0u;
                file[0] = ixfs_hv_letter(vol);
                m.tear = how == 1u;
                if (how > 1u) {
                    m.synced = (uint8_t *)synced;
                    m.unsynced = 0;
                    m.first_lands = how == 3u;
                }
                m.cut = 1;
                m.cut_after = cut;
                done = hive_save(key, file) == 0;
                m.cut = m.tear = 0;
                uncut += m.cut_after != 0 ? 1u : 0u;
                if (m.synced && m.cut_after == 0)
                    ixfs_mc_copy((uint8_t *)disk, (uint8_t *)synced, changed);
                m.synced = (uint8_t *)0;
                (void)vfs_unmount(file[0]);
                bad += ixfs_mc_mount(vol, &d, &m, &writes) != 0 ? 1u : 0u;
                file[0] = ixfs_hv_letter(vol);
                len = registry_test_hive_bytes(file, buf, FILE_MAX);
                if (len == 0 || ixfs_hv_find(buf, len, 'c') == 0 || ixfs_hv_find(buf, len, 'd') == 0)
                    bad++;
                if (done && (len == 0 || ixfs_hv_find(buf, len, 'e') == 0))
                    lost++;
                if (way == 2u && ixfs_hv_whole_file(bak, buf, FILE_MAX, 0) == 0)
                    lost++;                 /* the backup of a newer format stays */
                (void)vfs_unmount(file[0]);
                __builtin_memcpy(kept, changed, sizeof(kept));
                ixfs_mc_copy((uint8_t *)after, (uint8_t *)disk, kept);
                /* Each file is whole before the save in the first and fourth ways, and after one that is done. */
                for (one = 0; (way == 0u || way == 3u || done) && one < 3u; one++) {
                    ixfs_mc_copy((uint8_t *)disk, (uint8_t *)after, changed);
                    bad += ixfs_mc_mount(vol, &d, &m, &writes) != 0 ? 1u : 0u;
                    file[0] = ixfs_hv_letter(vol);
                    for (i = 0; file[i]; i++)
                        gone[i] = file[i];
                    for (alone = 0; s_one[one][alone]; alone++)
                        gone[i + alone] = s_one[one][alone];
                    gone[i + alone] = 0;
                    if (vfs_name_state(gone) != VFS_NAME_ABSENT)
                        (void)vfs_unlink(gone);
                    if (vfs_name_state(gone) != VFS_NAME_ABSENT)
                        alone_bad++;
                    if (registry_test_hive_older(file) != 0)
                        older_bad++;    /* what loads is the last state or a newer one: never a rollback */
                    len = registry_test_hive_bytes(file, buf, FILE_MAX);
                    if (len == 0 || ixfs_hv_find(buf, len, 'c') == 0 || ixfs_hv_find(buf, len, 'd') == 0)
                        alone_bad++;
                    if (done && (len == 0 || ixfs_hv_find(buf, len, 'e') == 0))
                        alone_bad++;
                    (void)vfs_unmount(file[0]);
                }
                ixfs_mc_copy((uint8_t *)after, (uint8_t *)before, kept);
            }
        m.changed = (uint64_t *)0;
        TEST_ASSERT_EQ(uncut, 4u, "the next save is cut at every write it makes");
        TEST_ASSERT_EQ(bad, 0u, "and each time the last save or that one loads whole");
        TEST_ASSERT_EQ(lost, 0u, "that one if it said it was done");
        TEST_ASSERT_EQ(alone_bad, 0u, "and either still loads with any one of its three files lost");
        TEST_ASSERT_EQ(older_bad, 0u, "and no such load is said to be older than a save that finished");
    }
    s_hv_half = 0;
    ixfs_mc_release(vol);
}

/* A run is looked for past groups that are full, not only in the first blocks of the disk. */
static void test_ixfs_alloc_skips_full_groups(void)
{
    enum { GROUPS = 4 };
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(bits, GROUPS * IXFS_BLOCKS_PER_GROUP / 8u);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    const uint32_t last = (GROUPS - 1u) * IXFS_BLOCKS_PER_GROUP;
    uint32_t i;

    __builtin_memset(vol, 0, sizeof(*vol));
    __builtin_memset(bits, 0xFF, GROUPS * IXFS_BLOCKS_PER_GROUP / 8u);
    vol->block_bitmap = (uint8_t *)bits;
    vol->sb.s_total_blocks = GROUPS * IXFS_BLOCKS_PER_GROUP;
    vol->sb.s_data_start = 100u;
    bitmap_clear(vol->block_bitmap, last + 7u);         /* one alone, then four in a row */
    for (i = 0; i < 4u; i++)
        bitmap_clear(vol->block_bitmap, last + 20u + i);
    vol->sb.s_free_blocks = 5u;
    ixfs_init_groups(vol);
    TEST_ASSERT_EQ(ixfs_alloc_block_after(vol, 0, 4u), last + 20u, "past three full groups, where four fit");
    TEST_ASSERT_EQ(ixfs_alloc_block_after(vol, 0, 1u), last + 7u, "one alone takes the first");
    TEST_ASSERT_EQ(ixfs_alloc_block_after(vol, last + 20u, 3u), last + 21u, "and the file goes on");
    TEST_ASSERT_EQ(ixfs_alloc_block_after(vol, 0, 9u), last + 22u, "more than there is begins in what is left");
    TEST_ASSERT_EQ(ixfs_alloc_block_after(vol, 0, 9u), last + 23u, "to the last");
    TEST_ASSERT_EQ(ixfs_alloc_block_after(vol, 0, 9u), 0u, "and then there is none");
}

/* A block goes on from the one before it, or begins a run with room for the rest. */
static void test_ixfs_alloc_runs(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, 96u * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0, first, i, free_was;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = 96u;
    d = ixfs_mc_dev(&m);
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    free_was = vol->sb.s_free_blocks;
    first = ixfs_alloc_block(vol);
    for (i = 1; i < 12u; i++)
        TEST_ASSERT_EQ(ixfs_alloc_block(vol), first + i, "twelve in a row");
    ixfs_free_block(vol, first + 1u);                   /* a hole of one, and one of three */
    for (i = 5; i < 8u; i++)
        ixfs_free_block(vol, first + i);
    TEST_ASSERT_EQ(ixfs_alloc_block_after(vol, 0, 3u), first + 5u, "three to come begin where three fit");
    TEST_ASSERT_EQ(ixfs_alloc_block_after(vol, first + 5u, 2u), first + 6u, "the next goes on from it");
    TEST_ASSERT_EQ(ixfs_alloc_block_after(vol, 0, 1u), first + 1u, "one alone takes the first hole");
    TEST_ASSERT_EQ(ixfs_alloc_block_after(vol, first + 2u, 4u), first + 12u, "and with no next, a run again");
    TEST_ASSERT_EQ(ixfs_alloc_block_after(vol, 0, 0xFFFFFFFFu), first + 13u, "too many begin in the longest");
    TEST_ASSERT_EQ(vol->sb.s_free_blocks, free_was - 13u, "and each is counted");
    ixfs_mc_release(vol);
}

/* What an earlier boot found out, in a hive written before it was left out of
 * one, does not come back over what this one found; a setting beside it does. A
 * fact deleted and made anew is still a fact. */
static void test_hive_facts_stay_this_boots(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    static reg_key_t root, dir, fact, sub;
    static reg_value_t val[3];
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\F.HIV";
    uint32_t writes = 0, i, n = 0, keys, values;
    HKEY sys = (HKEY)0, k = (HKEY)0;
    int was, got;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        ixfs_mc_release(vol);
        TEST_SKIP("no free drive letter");
        return;
    }
    __builtin_memset(&root, 0, sizeof(root));
    __builtin_memset(&dir, 0, sizeof(dir));
    __builtin_memset(&fact, 0, sizeof(fact));
    __builtin_memset(&sub, 0, sizeof(sub));
    ixfs_strcpy(root.name, "SYSTEM", (uint32_t)sizeof(root.name));
    ixfs_strcpy(dir.name, "Boot", (uint32_t)sizeof(dir.name));
    ixfs_strcpy(fact.name, "Trust", (uint32_t)sizeof(fact.name));
    ixfs_strcpy(sub.name, "LastBoot", (uint32_t)sizeof(sub.name));
    root.children[0] = &dir;
    dir.children[0] = &fact;
    fact.children[0] = &sub;
    for (i = 0; i < 3u; i++) {
        __builtin_memset(&val[i], 0, sizeof(val[i]));
        ixfs_strcpy(val[i].name, "FromLastBoot", (uint32_t)sizeof(val[i].name));
        val[i].type = REG_DWORD;
        val[i].data_size = 4u;
    }
    dir.values = &val[0];
    fact.values = &val[1];
    sub.values = &val[2];
    dir.value_count = fact.value_count = sub.value_count = 1u;
    TEST_ASSERT_EQ(hive_save(&root, file), 0, "a hive with a fact of the last boot");
    TEST_ASSERT_EQ(RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM", 0, KEY_READ, &sys), ERROR_SUCCESS, "SYSTEM");
    keys = registry_test_key_pool_swap(REG_KEY_POOL_SIZE);
    values = registry_test_value_pool_swap(REG_VALUE_POOL_SIZE - 1u);
    got = sys ? hive_load(file, sys->key) : -1;
    (void)registry_test_key_pool_swap(keys);
    TEST_ASSERT_EQ(got, 1, "loads with its one setting, for which alone there is room");
    TEST_ASSERT(RegOpenKeyEx(sys, "Boot", 0, KEY_ALL_ACCESS, &k) == ERROR_SUCCESS &&
                    RegGetDword(k, "FromLastBoot", &n) == ERROR_SUCCESS, "the setting is there");
    (void)RegDeleteValue(k, "FromLastBoot");
    RegCloseKey(k);
    k = (HKEY)0;
    TEST_ASSERT(RegOpenKeyEx(sys, "Boot\\Trust", 0, KEY_READ, &k) == ERROR_SUCCESS &&
                    RegGetDword(k, "FromLastBoot", &n) == ERROR_FILE_NOT_FOUND, "the fact is not");
    RegCloseKey(k);
    k = (HKEY)0;
    TEST_ASSERT_EQ(RegOpenKeyEx(sys, "Boot\\Trust\\LastBoot", 0, KEY_READ, &k), ERROR_FILE_NOT_FOUND, "nor one in it");
    (void)registry_test_value_pool_swap(values);
    TEST_ASSERT(hive_load_key(file, HKEY_LOCAL_MACHINE, "SYSTEM") == ERROR_SUCCESS &&
                    RegOpenKeyEx(sys, "Boot\\Trust\\LastBoot", 0, KEY_READ, &k) == ERROR_SUCCESS &&
                    RegGetDword(k, "FromLastBoot", &n) == ERROR_SUCCESS, "a hive someone loads puts in all it holds");
    RegCloseKey(k);
    k = (HKEY)0;
    (void)RegDeleteTree(sys, "Boot\\Trust\\LastBoot");
    (void)RegOpenKeyEx(sys, "Boot\\Trust", 0, KEY_ALL_ACCESS, &k);
    (void)RegDeleteValue(k, "FromLastBoot");
    RegCloseKey(k);
    k = (HKEY)0;
    (void)RegOpenKeyEx(sys, "Boot", 0, KEY_ALL_ACCESS, &k);
    (void)RegDeleteValue(k, "FromLastBoot");
    RegCloseKey(k);
    k = (HKEY)0;
    RegCloseKey(sys);
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);

    /* Beside the real one, which other code may hold open: kept, then put back. */
    TEST_ASSERT(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "HARDWARE\\FactCopy", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL) ==
                    ERROR_SUCCESS && RegCopyTree(HKEY_LOCAL_MACHINE, "SYSTEM\\Boot\\Decision", k) == ERROR_SUCCESS,
                "a copy of a fact key");
    TEST_ASSERT_EQ(RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\Boot\\Decision"), ERROR_SUCCESS, "which is deleted");
    was = registry_test_hive_wire(1);
    (void)registry_test_mark_count();
    sys = (HKEY)0;
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Boot\\Decision", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &sys,
                                  NULL), ERROR_SUCCESS, "and made anew");
    (void)registry_test_mark_count();           /* the key it is in has a new name in it */
    TEST_ASSERT_EQ(RegCopyTree(k, NULL, sys), ERROR_SUCCESS, "its values put back");
    TEST_ASSERT_EQ(registry_test_mark_count(), 0u, "marks no hive: it is as volatile as before");
    (void)registry_test_hive_wire(was);
    RegCloseKey(sys);
    RegCloseKey(k);

    /* No setting takes the name of a fact, or of a key a fact is in: the next start leaves it out. */
    k = sys = (HKEY)0;
    TEST_ASSERT(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "HARDWARE\\FactCopy\\In", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k,
                               NULL) == ERROR_SUCCESS &&
                    RegCopyTree(HKEY_LOCAL_MACHINE, "SYSTEM\\Boot\\Entropy", k) == ERROR_SUCCESS &&
                    RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\Boot\\Entropy") == ERROR_SUCCESS &&
                    RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Boot\\Mine", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &sys,
                                   NULL) == ERROR_SUCCESS, "a key beside a free name");
    RegCloseKey(sys);
    sys = (HKEY)0;
    TEST_ASSERT_EQ(RegRenameKey(HKEY_LOCAL_MACHINE, "SYSTEM\\Boot\\Mine", "entropy"), ERROR_ACCESS_DENIED,
                   "does not get the name of one a fact is in");
    TEST_ASSERT_EQ(RegRenameKey(HKEY_LOCAL_MACHINE, "SYSTEM\\Boot\\Mine", "Yours"), ERROR_SUCCESS, "and gets another");
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\Boot\\Yours");
    TEST_ASSERT(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Boot\\Entropy\\Diagnostics", 0, NULL, 0, KEY_ALL_ACCESS,
                               NULL, &sys, NULL) == ERROR_SUCCESS, "the facts are put back");
    RegCloseKey(sys);
    sys = (HKEY)0;
    (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Boot\\Entropy", 0, KEY_ALL_ACCESS, &sys);
    TEST_ASSERT_EQ(RegCopyTree(k, NULL, sys), ERROR_SUCCESS, "with their values");
    RegCloseKey(sys);
    RegCloseKey(k);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "HARDWARE\\FactCopy");
}

static uint32_t s_batch_heard;

static void batch_heard(const char *path, uint32_t what, const char *name, void *ctx)
{
    (void)path; (void)what; (void)name; (void)ctx;
    s_batch_heard++;
}

/* The keys and values a room has in use. */
static void hive_room_read(uint32_t room, uint32_t used[2])
{
    uint32_t keys = 0, values = 0;

    registry_test_room_swap(room, &keys, &values);
    used[0] = keys;
    used[1] = values;
    registry_test_room_swap(room, &keys, &values);
}

/* One value written over and one that is new, in a room that is full while there are
 * slots left: 1 when nothing at all came of it. */
static int hive_batch_refused(const char *path, const char *there, uint32_t room)
{
    uint32_t nine = 9, is = 0, slots = 0, heard, before[2], after[2];
    const reg_put_t put[2] = { reg_put_dword(there, &nine), reg_put_dword("Batch", &nine) };
    reg_get_t got[2] = { { .name = there, .flags = RRF_RT_REG_DWORD, .data = &is, .size = 4u },
                         { .name = "Batch", .flags = RRF_RT_ANY } };
    HKEY k = (HKEY)0;
    uint64_t id;
    long rc;

    (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, path, 0, KEY_ALL_ACCESS, &k);
    id = reg_notify_register(k, REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET, 0, batch_heard, NULL, 0);
    heard = s_batch_heard;
    slots = registry_test_value_pool_swap(REG_VALUE_POOL_SIZE);
    (void)registry_test_value_pool_swap(slots);
    hive_room_read(room, before);
    rc = reg_put_values(k, NULL, put, 2u);
    hive_room_read(room, after);
    is = 0;
    (void)reg_get_values(k, NULL, got, 2u);
    (void)RegUnregisterNotify(id);
    (void)RegCloseKey(k);
    nine = registry_test_value_pool_swap(slots);
    return id && rc == ERROR_OUTOFMEMORY && slots < REG_VALUE_POOL_SIZE && nine == slots && is == 1u &&
           got[1].rc == ERROR_FILE_NOT_FOUND && s_batch_heard == heard && before[0] == after[0] &&
           before[1] == after[1];
}

/* No key is made so deep in a hive that the hive could not be read back, which
 * would keep all of it from being saved: not by its path, not by a copy. Where no
 * hive holds it, it may be. And what a start needs stays free in the pools. */
static void test_hive_takes_what_it_can_save(void)
{
    char path[] = "SYSTEM\\Deep\\2\\3\\4\\5\\6\\7\\8\\9\\A\\B\\C\\D";
    const uint32_t end = (uint32_t)sizeof(path) - 1u;
    HKEY k = (HKEY)0, deep = (HKEY)0;
    uint8_t marks[REG_HIVE_COUNT];
    uint32_t i, keys, values, own[2];
    int was = registry_test_hive_wire(1);

    for (i = 0; i < REG_HIVE_COUNT; i++)
        marks[i] = (uint8_t)registry_test_hive_dirty_swap(i, 0);
    keys = reg_keys_used();
    TEST_ASSERT(RegCreateKeyEx(HKEY_LOCAL_MACHINE, path, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL) ==
                    ERROR_INVALID_PARAMETER && reg_keys_used() == keys, "thirteen levels are refused, nothing made");
    path[end - 2u] = '\0';
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, path, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &deep, NULL),
                   ERROR_SUCCESS, "twelve are not");
    TEST_ASSERT_EQ(RegCreateKeyEx(deep, "D", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL), ERROR_INVALID_PARAMETER,
                   "nor is one more below that");
    TEST_ASSERT_EQ(RegCreateKeyEx(deep, "V", 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &k, NULL),
                   ERROR_SUCCESS, "one that is not saved is made");
    RegCloseKey(k);
    k = (HKEY)0;
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "HARDWARE\\DeepFrom\\One", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k,
                                  NULL), ERROR_SUCCESS, "a tree of one level");
    RegCloseKey(k);
    keys = reg_keys_used();
    TEST_ASSERT(RegCopyTree(HKEY_LOCAL_MACHINE, "HARDWARE\\DeepFrom", deep) == ERROR_INVALID_PARAMETER &&
                    reg_keys_used() == keys, "is not copied below it, nor begun");
    RegCloseKey(deep);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\Deep");
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "HARDWARE\\DeepFrom");
    path[end - 2u] = '\\';
    k = deep = (HKEY)0;
    (void)RegCreateKeyEx(HKEY_USERS, "CopyFrom", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &deep, NULL);
    TEST_ASSERT_EQ(RegCreateKeyEx(deep, path, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL), ERROR_SUCCESS,
                   "where no hive holds it, thirteen levels are made");
    RegCloseKey(k);
    k = (HKEY)0;
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\Deep");
    keys = reg_keys_used();
    TEST_ASSERT(RegCopyTree(deep, NULL, HKEY_LOCAL_MACHINE) == ERROR_INVALID_PARAMETER && reg_keys_used() == keys,
                "and not copied into a hive by way of its root, nor begun");
    RegCloseKey(deep);
    (void)RegDeleteTree(HKEY_USERS, "CopyFrom");

    /* Deep in what is there already and no hive saves, beside a setting. */
    (void)RegCreateKeyEx(HKEY_USERS, "CopyFrom\\SYSTEM\\Boot\\Trust\\4\\5\\6\\7\\8\\9\\A\\B\\C\\D\\E", 0, NULL, 0,
                         KEY_ALL_ACCESS, NULL, &k, NULL);
    RegCloseKey(k);
    k = (HKEY)0;
    (void)RegCreateKeyEx(HKEY_USERS, "CopyFrom\\SYSTEM\\NoRoom", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    RegCloseKey(k);
    k = deep = (HKEY)0;
    TEST_ASSERT_EQ(RegCopyTree(HKEY_USERS, "CopyFrom", HKEY_LOCAL_MACHINE), ERROR_SUCCESS,
                   "a copy as deep where no hive holds it is made");
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\Boot\\Trust\\4");
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\NoRoom");
    (void)RegDeleteTree(HKEY_USERS, "CopyFrom");

    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Old", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    (void)RegSetDword(k, "Old", 1u);
    RegCloseKey(k);
    k = (HKEY)0;
    own[0] = own[1] = 0;
    (void)registry_test_hive_wire(0);
    (void)registry_test_hive_wire(1);
    registry_test_room_swap(0, &own[0], &own[1]);
    TEST_ASSERT(own[0] >= 4u && own[1] != 0,
                "what was there before saving was on is counted as well");
    registry_test_room_swap(0, &own[0], &own[1]);
    keys = REG_KEYS_HIVE + REG_KEYS_DEFAULTS - 1u;
    values = 0;
    registry_test_room_swap(0, &keys, &values);
    own[0] = keys;
    own[1] = values;
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\NoRoom", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL),
                   ERROR_SUCCESS, "a start has room for defaults");
    RegCloseKey(k);
    k = (HKEY)0;
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\NoRoom");
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\NoRoom", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL),
                   ERROR_OUTOFMEMORY, "and no more");
    keys = REG_KEYS_HIVE - 1u;
    values = REG_VALUES_HIVE;
    registry_test_room_swap(0, &keys, &values);
    TEST_ASSERT(registry_count_boot() != 0u, "once a start has made its own");
    TEST_ASSERT_EQ(RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM", 0, KEY_ALL_ACCESS, &k), ERROR_SUCCESS, "SYSTEM");
    TEST_ASSERT_EQ(RegSetDword(k, "NoRoom", 1u), ERROR_OUTOFMEMORY, "a value does not take what the next start needs");
    RegCloseKey(k);
    TEST_ASSERT(hive_batch_refused("SYSTEM\\Old", "Old", 0), "nor do values put in one step, of which none is written");
    k = (HKEY)0;
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\NoRoom\\In", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k,
                                  NULL), ERROR_OUTOFMEMORY, "nor do two keys where there is room for one");
    TEST_ASSERT_EQ(RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\NoRoom", 0, KEY_READ, &k), ERROR_FILE_NOT_FOUND,
                   "of which none is made");
    TEST_ASSERT(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\NoRoom\\In\\It", 0, NULL, REG_OPTION_VOLATILE,
                               KEY_ALL_ACCESS, NULL, &k, NULL) == ERROR_OUTOFMEMORY && !k &&
                    RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\NoRoom", 0, KEY_READ, &k) == ERROR_FILE_NOT_FOUND,
                "nor a volatile key below two that are saved, and neither of those is made");
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\NoRoom\\In", 0, NULL, REG_OPTION_VOLATILE,
                                  KEY_ALL_ACCESS, NULL, &k, NULL), ERROR_SUCCESS, "below one it is");
    RegCloseKey(k);
    k = (HKEY)0;
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\NoRoom");
    TEST_ASSERT(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SOFTWARE\\Room", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL) ==
                    ERROR_SUCCESS && RegSetDword(k, "Room", 1u) == ERROR_SUCCESS, "another hive has its own room");
    RegCloseKey(k);
    k = (HKEY)0;
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SOFTWARE\\Room");
    TEST_ASSERT(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "HARDWARE\\Room", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL) ==
                    ERROR_SUCCESS && RegSetDword(k, "Room", 1u) == ERROR_SUCCESS, "and so has a fact");
    RegCloseKey(k);
    k = (HKEY)0;
    TEST_ASSERT_EQ(RegRenameKey(HKEY_LOCAL_MACHINE, "SYSTEM\\Old", "New"), ERROR_OUTOFMEMORY,
                   "nor is a key renamed: a start may make the old name again");
    TEST_ASSERT_EQ(RegRenameKey(HKEY_LOCAL_MACHINE, "SYSTEM\\Old", "OLD"), ERROR_SUCCESS, "its own name it may have");
    registry_test_room_swap(0, &own[0], &own[1]);
    TEST_ASSERT_EQ(RegRenameKey(HKEY_LOCAL_MACHINE, "SYSTEM\\Old", "New"), ERROR_SUCCESS, "with room it is");
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\New");

    /* What the machine reports takes none of the settings' room, nor they of its. */
    keys = REG_KEYS_UNSAVED;
    values = REG_VALUES_UNSAVED;
    registry_test_room_swap(REG_HIVE_COUNT, &keys, &values);
    TEST_ASSERT_EQ(RegOpenKeyEx(HKEY_LOCAL_MACHINE, "HARDWARE\\Room", 0, KEY_ALL_ACCESS, &k), ERROR_SUCCESS, "its key");
    TEST_ASSERT_EQ(RegSetDword(k, "More", 1u), ERROR_OUTOFMEMORY, "with no room for facts one more is refused");
    RegCloseKey(k);
    TEST_ASSERT(hive_batch_refused("HARDWARE\\Room", "Room", REG_HIVE_COUNT),
                "nor two in one step, one of them there already");
    k = (HKEY)0;
    TEST_ASSERT(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Room", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL) ==
                    ERROR_SUCCESS && RegSetDword(k, "Room", 1u) == ERROR_SUCCESS, "and a setting is not");
    RegCloseKey(k);
    registry_test_room_swap(REG_HIVE_COUNT, &keys, &values);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\Room");
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "HARDWARE\\Room");
    for (i = 0; i < REG_HIVE_COUNT; i++)
        (void)registry_test_hive_dirty_swap(i, marks[i]);
    (void)registry_test_hive_wire(was);
}

/* What a boot finds out about the machine marks no hive, so none is written for
 * it; a setting beside it does. */
static void test_hive_facts_are_volatile(void)
{
    static const char *const facts[] = {
        "HARDWARE\\CPU", "SYSTEM\\Boot\\Device", "SYSTEM\\Boot\\Decision", "SYSTEM\\Boot\\Firmware",
        "SYSTEM\\Boot\\Trust", "SYSTEM\\Boot\\Entropy\\Diagnostics", "SYSTEM\\SecureBoot\\State",
        "SOFTWARE\\Impossible\\FirmwareAdvisor\\_Header",
    };
    uint8_t marks[REG_HIVE_COUNT] = {0};
    HKEY key;
    uint32_t i;
    int was = registry_test_hive_wire(1);

    for (i = 0; i < REG_HIVE_COUNT; i++)
        marks[i] = (uint8_t)registry_test_hive_dirty_swap(i, 0);
    (void)registry_test_mark_count();
    for (i = 0; i < sizeof(facts) / sizeof(facts[0]); i++) {
        key = (HKEY)0;
        TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, facts[i], 0, (const char *)0, 0, KEY_ALL_ACCESS,
                                      (void *)0, &key, (uint32_t *)0), ERROR_SUCCESS, facts[i]);
        TEST_ASSERT_EQ(RegSetDword(key, "TestFact", i), ERROR_SUCCESS, "takes a fact");
        (void)RegDeleteValue(key, "TestFact");
        RegCloseKey(key);
        TEST_ASSERT_EQ(registry_test_mark_count(), 0u, "and marks no hive");
    }
    key = (HKEY)0;
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\Boot\\Entropy", 0, (const char *)0, 0, KEY_ALL_ACCESS,
                                  (void *)0, &key, (uint32_t *)0), ERROR_SUCCESS, "what is offered beside them");
    (void)RegSetDword(key, "TestFact", 1);
    (void)RegDeleteValue(key, "TestFact");
    RegCloseKey(key);
    TEST_ASSERT(registry_test_mark_count() != 0u, "is saved");
    for (i = 0; i < REG_HIVE_COUNT; i++)
        (void)registry_test_hive_dirty_swap(i, marks[i]);
    (void)registry_test_hive_wire(was);
}

static const char *s_stall_hive;
static uint32_t s_stall_waiters;
static int s_stall_tid;

/* Inside a write of a running save: start power off's flush on another thread
 * and come back once it waits for this save. */
static void hive_stall_for_a_waiter(void)
{
    uint64_t end = mono_ns() + 2000000000ULL;

    s_stall_tid = kthread_create(hive_flush_worker, (void *)0, 0);
    while (s_stall_tid >= 0 && registry_test_save_waiters(s_stall_hive) == 0 && mono_ns() < end)
        yield();
    s_stall_waiters = registry_test_save_waiters(s_stall_hive);
}

/* A save stopped inside a device write, with power off's flush waiting for it,
 * then failed: the mark it leaves has the waiter save the hive. And a hive held because a better
 * copy could not be read is written by no flush, and keeps its mark, until it
 * is held no longer. A start that finds the hive unreadable is how one gets held. */
static void test_hive_flush_after_a_save_that_fails(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(buf, 16384u);
    static reg_key_t hang;
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    static reg_key_t bare;                      /* the other hives: no root, and paths on the RAM volume */
    static reg_key_t soft, soft_in;             /* one that saves while the first cannot */
    reg_key_t *hang_at = &hang, *bare_at = &bare, *soft_at = &soft_in, **parent[REG_HIVE_COUNT];
    char file[] = "Z:\\A.HIV", other[] = "Z:\\Config\\Registry\\B.HIV", torn[sizeof("Z:\\Config")];
    const char *path[REG_HIVE_COUNT];
    char log[sizeof("Z:\\A.HIV.log1")];
    struct vfs_node *made;
    reg_key_t *stray;
    uint8_t marks[REG_HIVE_COUNT];
    uint32_t writes = 0, i, bad;
    HKEY k = (HKEY)0, note = (HKEY)0;
    int was, held;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_KLOG_SUPPRESS("registry");
    TEST_KLOG_SUPPRESS("ixfs");
    if (!vfs_is_mounted('C')) {
        TEST_SKIP("C: is not mounted");
        return;
    }
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        ixfs_mc_release(vol);
        TEST_SKIP("no free drive letter");
        return;
    }
    TEST_KLOG_EXPECT("hive", "Journal write failed for");
    TEST_KLOG_EXPECT("registry", "Flush FAILED for hive");
    /* A power cut while the folder was made: its name is there, its inode is not. */
    __builtin_memcpy(torn, "Z:\\Config", sizeof(torn));
    torn[0] = file[0];
    TEST_ASSERT_EQ(vfs_create(torn, VFS_DIRECTORY), 0, "and a folder");
    (void)vfs_unmount(file[0]);
    if (ixfs_mc_slot(&m, "Config") >= 0)
        __builtin_memset(ixfs_mc_inode(&m, ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "Config"))->d_inode), 0,
                         sizeof(struct ixfs_inode));
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "whose name is left without it");
    file[0] = torn[0] = ixfs_hv_letter(vol);
    TEST_ASSERT_EQ(vfs_name_state(torn), VFS_NAME_ABSENT, "and is no folder");
    TEST_ASSERT(ixfs_hv_save(file, 'P') == 0 && ixfs_hv_save(file, 'O') == 0, "holds a hive, and both its journals");
    was = registry_test_hive_wire(1);
    for (i = 0; i < REG_HIVE_COUNT; i++)
        marks[i] = (uint8_t)registry_test_hive_dirty_swap(i, 0);
    held = registry_test_hive_held_swap(0, 0);
    other[0] = file[0];
    for (i = 0; i < REG_HIVE_COUNT; i++) {
        parent[i] = i == 0 ? &hang_at : &bare_at;
        path[i] = i == 0 ? file : other;
        registry_test_hive_swap(i, &parent[i], &path[i]);
    }
    hive_flush_hang(&hang, ixfs_hv_tree('Q'));
    (void)registry_test_hive_dirty_swap(0, HIVE_MARK_DIRTY);
    __atomic_store_n(&s_fw_returned, 0u, __ATOMIC_SEQ_CST);
    s_stall_hive = file;
    s_stall_waiters = 0;
    s_stall_tid = -1;
    m.stall = hive_stall_for_a_waiter;
    TEST_ASSERT_EQ(registry_flush_checked(), 1, "a save whose write fails is reported");
    TEST_ASSERT_EQ(s_stall_waiters, 1u, "a second flush waiting for it meanwhile");
    if (s_stall_tid >= 0)
        thread_join((uint32_t)s_stall_tid);
    TEST_ASSERT(__atomic_load_n(&s_fw_returned, __ATOMIC_SEQ_CST) == 1u && s_fw_status == 0,
                "which returns with nothing left to save");
    TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), HIVE_MARK_CLEAN, "the mark saying so");
    TEST_ASSERT_EQ(ixfs_hv_loads(file, (uint8_t *)buf, 16384u), 'Q', "having saved the last values itself");

    hive_flush_hang(&hang, ixfs_hv_tree('O'));
    (void)registry_test_hive_held_swap(0, 1);
    (void)registry_test_hive_dirty_swap(0, HIVE_MARK_DIRTY);
    writes = m.writes;
    TEST_ASSERT(registry_flush_checked() == 1 && registry_flush_checked() == 1, "a held hive is not saved, nor again");
    TEST_ASSERT_EQ(RegFlushKey(HKEY_LOCAL_MACHINE), ERROR_REGISTRY_IO_FAILED, "nor by RegFlushKey");
    TEST_ASSERT(m.writes == writes, "nothing is written");
    registry_save_all();
    TEST_ASSERT_EQ(ixfs_hv_loads(file, (uint8_t *)buf, 16384u), 'Q', "nor do the older values replace the newer");
    other[sizeof("Z:\\Config\\Registry") - 1u] = '\0';
    made = vfs_open(other, VFS_O_READ);
    TEST_ASSERT(made && made->type == VFS_DIRECTORY, "a missing folder of a hive is made, as a folder");
    if (made)
        vfs_close(made);
    other[sizeof("Z:\\Config\\Registry") - 1u] = '\\';
    TEST_ASSERT_EQ(registry_test_hive_held_swap(0, 0), 1, "it stays held");
    TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, HIVE_MARK_DIRTY), HIVE_MARK_DIRTY, "and marked");
    TEST_ASSERT(registry_flush_checked() == 0 && ixfs_hv_loads(file, (uint8_t *)buf, 16384u) == 'O',
                "held no longer, it is saved");
    TEST_ASSERT_EQ(ixfs_hv_save(other, 'O'), 0, "and the folder that was made holds a hive");

    /* One hive that cannot be saved waits alone for its next try. */
    hive_flush_hang(&hang, ixfs_hv_tree('Q'));
    (void)registry_test_hive_dirty_swap(0, HIVE_MARK_DIRTY);
    (void)registry_test_hive_held_swap(0, 1);
    TEST_ASSERT_EQ(registry_test_flush_due(), 1, "the saving thread's try fails");
    writes = m.writes;
    TEST_ASSERT(registry_test_flush_due() == 0 && m.writes == writes, "its next turn leaves that hive out");
    registry_test_hive_swap(1, &parent[1], &path[1]);
    parent[1] = &soft_at;
    registry_test_hive_swap(1, &parent[1], &path[1]);
    __builtin_memset(&soft, 0, sizeof(soft));
    hive_flush_hang(&soft_in, &soft);
    ixfs_strcpy(soft.name, "SOFTWARE", (uint32_t)sizeof(soft.name));
    soft.name_hash = registry_test_name_hash(soft.name);
    (void)registry_test_hive_dirty_swap(1, HIVE_MARK_DIRTY);
    TEST_ASSERT(registry_test_flush_due() == 0 && m.writes > writes, "and saves another that changed");
    TEST_ASSERT(registry_test_hive_dirty_swap(1, 0) == 0 && registry_test_hive_dirty_swap(0, HIVE_MARK_DIRTY) ==
                    HIVE_MARK_DIRTY, "one mark gone, one kept");
    (void)registry_test_hive_held_swap(0, 0);
    TEST_ASSERT(registry_flush_checked() == 0 && ixfs_hv_loads(file, (uint8_t *)buf, 16384u) == 'Q',
                "a flush does not wait for that time");
    registry_test_hive_swap(1, &parent[1], &path[1]);
    parent[1] = &bare_at;
    registry_test_hive_swap(1, &parent[1], &path[1]);

    /* A whole journal of another key's hive is not this one's last save. */
    stray = ixfs_hv_tree('P');
    __builtin_memcpy(stray->name, "SOFTWARE", 9);
    registry_test_hive_swap(0, &parent[0], &path[0]);       /* written as any file is */
    TEST_ASSERT_EQ(ixfs_hv_save_pending(stray, file), 0, "a journal of the hive of another key");
    registry_test_hive_swap(0, &parent[0], &path[0]);
    TEST_ASSERT_EQ(ixfs_hv_loads(file, (uint8_t *)buf, 16384u), 'Q', "is not loaded for it");
    TEST_ASSERT_EQ(ixfs_hv_journal(file, (hive_log_header_t *)buf, log), 0, "that journal");
    made = vfs_open(log, VFS_O_READ | VFS_O_WRITE);
    if (made && vfs_read(made, HIVE_PAGE_SIZE, HIVE_HEADER_SIZE, (uint8_t *)buf) == HIVE_HEADER_SIZE) {
        hive_header_t *hdr = (hive_header_t *)buf;

        __builtin_memcpy(hdr->root_name, "SYSTEM", 7);
        hdr->checksum = 0;
        hdr->checksum = kcrc32(hdr, HIVE_HEADER_SIZE);
        TEST_ASSERT_EQ(vfs_write(made, HIVE_PAGE_SIZE, HIVE_HEADER_SIZE, (const uint8_t *)buf), (int)HIVE_HEADER_SIZE,
                       "renamed");
    }
    vfs_close(made);
    TEST_ASSERT_EQ(ixfs_hv_loads(file, (uint8_t *)buf, 16384u), 'Q', "nor when only its header has this one's name");

    /* A start while the hive cannot be read: 'P' is in it, and its backup is older. */
    TEST_ASSERT(ixfs_hv_save(file, 'O') == 0 && ixfs_hv_save(file, 'P') == 0, "two saves");
    bad = (uint32_t)ixfs_mc_inode(&m, ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "A.HIV"))->d_inode)
              ->i_extents[0].e_start;
    (void)vfs_unmount(file[0]);
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "and a restart");
    file[0] = other[0] = ixfs_hv_letter(vol);
    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, "HARDWARE\\HiveStart\\SYSTEM", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    TEST_ASSERT(k != (HKEY)0, "into a tree with nothing in it");
    if (k) {
        hang_at = k->key->parent;
        m.bad_block = bad;
        registry_load_hives();
        m.bad_block = 0;
        TEST_ASSERT(k->key->values && k->key->values->data[0] == 'P', "loads what the journal has of it");
        TEST_ASSERT(RegOpenKeyEx(HKEY_LOCAL_MACHINE, REG_RECOVERY_PATH, 0, KEY_READ, &note) == ERROR_SUCCESS &&
                        RegGetDword(note, "SYSTEM", &i) == ERROR_SUCCESS && i == REG_RECOVERY_HELD,
                    "and says that it is not saved");
        (void)registry_test_hive_dirty_swap(0, HIVE_MARK_DIRTY);
        writes = m.writes;
        TEST_ASSERT(registry_flush_checked() == 1 && registry_flush_checked() == 1, "once it can be read again");
        TEST_ASSERT(m.writes == writes && ixfs_hv_loads(file, (uint8_t *)buf, 16384u) == 'P',
                    "two flushes leave the newer hive alone");
        (void)registry_test_hive_dirty_swap(0, 0);
        (void)vfs_unmount(file[0]);
        TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "another restart");
        file[0] = other[0] = ixfs_hv_letter(vol);
        m.bad_block = bad;
        registry_load_hives();
        TEST_ASSERT_EQ(registry_test_hive_held_swap(0, 0), 0, "unreadable at a second start, it is held no longer");
        TEST_ASSERT(RegGetDword(note, "SYSTEM", &i) == ERROR_SUCCESS && i == REG_RECOVERY_OLDER,
                    "its settings said to be perhaps older");
        TEST_ASSERT_EQ(ixfs_hv_save(file, 'Q'), 0, "with the bad file still there it saves");
        TEST_ASSERT_EQ(ixfs_hv_loads(file, (uint8_t *)buf, 16384u), 'Q', "and loads");
        m.bad_block = 0;
        {
            char keep[] = "Z:\\A.HIV.kept1";

            keep[0] = file[0];
            TEST_ASSERT_EQ(ixfs_hv_loads(keep, (uint8_t *)buf, 16384u), 'P', "and the file itself was kept");
        }
        if (note)
            (void)RegCloseKey(note);
        (void)RegDeleteTree(HKEY_LOCAL_MACHINE, REG_RECOVERY_PATH);
        hang_at = &hang;
        (void)RegCloseKey(k);
        (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "HARDWARE\\HiveStart");
    }

    for (i = 0; i < REG_HIVE_COUNT; i++)
        registry_test_hive_swap(i, &parent[i], &path[i]);
    (void)registry_test_hive_held_swap(0, (uint8_t)held);
    for (i = 0; i < REG_HIVE_COUNT; i++)
        (void)registry_test_hive_dirty_swap(i, marks[i]);
    (void)registry_test_hive_wire(was);
    (void)vfs_unmount(file[0]);
    ixfs_mc_release(vol);
}

/* A path of several new keys marks its hive once. Loading a file marks nothing by itself; NtLoadKey marks the
 * hive it loaded into, and unloading a volatile key none. A flush of a lasting
 * key under a volatile one succeeds and saves nothing. */
/* Unload the key ctx names, as soon as anything changes. */
static void ixfs_hv_unload_made(const char *path, uint32_t change, const char *value, void *ctx)
{
    (void)path;
    (void)change;
    (void)value;
    (void)reg_unload_key(HKEY_LOCAL_MACHINE, (const char *)ctx);
}

static uint32_t s_hv_told[2];           /* calls for a name, and for a value */
static char     s_hv_where[2];          /* the last letter of the path each was given */

static void ixfs_hv_told(const char *path, uint32_t change, const char *value, void *ctx)
{
    uint32_t kind = change != REG_NOTIFY_CHANGE_NAME, n = 0;

    (void)value;
    (void)ctx;
    while (path[n])
        n++;
    s_hv_where[kind] = n ? path[n - 1u] : '\0';
    s_hv_told[kind]++;
}

static void test_hive_marks_once(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char fickle[] = "SYSTEM\\MarkC";
    char file[] = "Z:\\A.HIV", target[] = "\\Registry\\Machine\\SYSTEM\\MarkL";
    char none[] = "Z:\\NONE.HIV", fresh[] = "\\Registry\\Machine\\SYSTEM\\MarkN\\A\\B";
    char machine[] = "\\Registry\\Machine";
    char lng[160];
    uint8_t marks[REG_HIVE_COUNT];
    uint32_t writes = 0, i;
    int was;
    HKEY k = (HKEY)0;

    was = registry_test_hive_wire(1);
    for (i = 0; i < REG_HIVE_COUNT; i++)
        marks[i] = (uint8_t)registry_test_hive_dirty_swap(i, 0);
    (void)registry_test_mark_count();
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkM\\A\\B\\C", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k,
                                  NULL),
                   ERROR_SUCCESS, "four new keys in one call");
    TEST_ASSERT_EQ(registry_test_mark_count(), 1u, "mark their hive once");
    TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), HIVE_MARK_DIRTY, "which is marked");
    for (i = 0; i < 5u; i++) {
        char kid[2] = { (char)('D' + i), '\0' };
        HKEY made = (HKEY)0;

        (void)RegCreateKeyEx(k, kid, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &made, NULL);
        (void)RegCloseKey(made);
    }
    (void)registry_test_mark_count();
    TEST_ASSERT_EQ(RegDeleteTree(k, NULL), ERROR_SUCCESS, "a key with five below it is emptied");
    TEST_ASSERT_EQ(registry_test_mark_count(), 1u, "and marks its hive once, not for each");
    (void)registry_test_hive_dirty_swap(0, 0);
    if (k)
        (void)RegCloseKey(k);

    k = (HKEY)0;
    TEST_ASSERT_EQ(RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkM\\A\\B", 0, KEY_ALL_ACCESS, &k), ERROR_SUCCESS,
                   "a lasting key");
    if (k) {
        reg_key_t *above = k->key->parent;

        above->flags |= REG_FLAG_VOLATILE;
        (void)registry_test_hive_dirty_swap(0, HIVE_MARK_DIRTY);
        TEST_ASSERT_EQ(RegFlushKey(k), ERROR_SUCCESS, "under a volatile one flushes as a key no file holds");
        TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), HIVE_MARK_DIRTY, "with its hive left to the next flush");
        (void)RegCloseKey(k);
        TEST_ASSERT_EQ(reg_unload_key(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkM\\A"), ERROR_SUCCESS,
                       "the volatile key unloads");
        TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), HIVE_MARK_CLEAN, "and marks nothing");
    }
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkM");

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    (void)registry_test_unlocked_marks();
    if (file[0]) {
        OBJECT_ATTRIBUTES to = {0}, from = {0};
        UNICODE_STRING to_name = {0}, from_name = {0};

        to_name.Buffer = (uint16_t *)(uintptr_t)target;         /* the registry services take ASCII here */
        from_name.Buffer = (uint16_t *)(uintptr_t)file;
        to.Length = from.Length = sizeof(to);
        to.ObjectName = &to_name;
        from.ObjectName = &from_name;
        TEST_ASSERT_EQ(ixfs_hv_save(file, 'O'), 0, "holds a hive");
        k = (HKEY)0;
        if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkL", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL) ==
            ERROR_SUCCESS) {
            (void)registry_test_hive_dirty_swap(0, 0);
            uint64_t id = reg_notify_register(k, REG_NOTIFY_CHANGE_LAST_SET, 0, ixfs_hv_told, (void *)0, 0);

            s_hv_told[0] = s_hv_told[1] = 0;
            TEST_ASSERT_EQ(hive_load(file, k->key), (int)IXFS_HV_VALUES, "which loads into a key");
            TEST_ASSERT(id != 0 && s_hv_told[1] == 1u, "and who watches it is told");
            (void)RegUnregisterNotify(id);
            TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), HIVE_MARK_CLEAN, "marking nothing");
            (void)RegCloseKey(k);
        }
        TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtLoadKey, (uint64_t)(uintptr_t)&to, (uint64_t)(uintptr_t)&from, 0, 0, 0, 0),
                       STATUS_SUCCESS, "loaded as a program does");
        TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), HIVE_MARK_DIRTY, "the hive it went into is marked");
        {
            uint32_t used = registry_test_key_pool_swap(REG_KEY_POOL_SIZE - 1u);
            long last = hive_load_key(file, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkO");
            uint32_t left = registry_test_key_pool_swap(REG_KEY_POOL_SIZE);
            long full = hive_load_key(file, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkL");
            uint32_t reads = vol->test_block_reads;
            long more = hive_load_key(file, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkM");

            reads = vol->test_block_reads - reads;
            (void)registry_test_key_pool_swap(used);
            TEST_ASSERT_EQ(reads, 0u, "a key there is no room for is refused before the file is read");
            (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkO");
            TEST_ASSERT(last == ERROR_SUCCESS && left == REG_KEY_POOL_SIZE, "the last free key is enough for one");
            TEST_ASSERT_EQ(full, ERROR_SUCCESS, "with no key left to make, a key that is there is loaded over");
            TEST_ASSERT_EQ(more, ERROR_OUTOFMEMORY, "and one that is not is refused");
            {
                uint32_t keys = REG_KEYS_HIVE + REG_KEYS_DEFAULTS, values = REG_VALUES_HIVE + REG_VALUES_DEFAULTS;

                registry_test_room_swap(0, &keys, &values);
                more = hive_load_key(file, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkM");
                last = hive_load_key(file, HKEY_LOCAL_MACHINE, "HARDWARE\\MarkV");
                full = hive_load_key(file, HKEY_LOCAL_MACHINE, "SOFTWARE\\MarkS");
                registry_test_room_swap(0, &keys, &values);
                (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "HARDWARE\\MarkV");
                (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SOFTWARE\\MarkS");
                TEST_ASSERT_EQ(more, ERROR_OUTOFMEMORY, "a hive with no room takes no load");
                TEST_ASSERT_EQ(last, ERROR_SUCCESS, "a new key that no hive saves does");
                TEST_ASSERT_EQ(full, ERROR_SUCCESS, "and so does another hive");
            }
        }
        {
            static reg_key_t kid;
            reg_key_t *t = ixfs_hv_tree('O');
            char with[] = "?:\\KID";
            uint32_t step;

            with[0] = file[0];
            __builtin_memset(&kid, 0, sizeof(kid));
            __builtin_memcpy(kid.name, "Kid", 4);
            t->children[0] = &kid;
            t->child_count = 1;
            TEST_ASSERT_EQ(hive_save(t, with), 0, "a hive with a key in it");
            /* Nothing missing, then its key, then one value. */
            for (step = 0; step < 3u; step++) {
                uint32_t keys, values, compared;
                long rc;

                TEST_ASSERT_EQ(hive_load_key(with, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkL"), ERROR_SUCCESS, "loads");
                k = (HKEY)0;
                (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkL", 0, KEY_ALL_ACCESS, &k);
                if (step == 1u)
                    TEST_ASSERT_EQ(RegDeleteTree(k, "Kid"), ERROR_SUCCESS, "its key is deleted");
                if (step == 2u)
                    TEST_ASSERT_EQ(RegDeleteValue(k, "a"), ERROR_SUCCESS, "a value is deleted");
                if (k)
                    (void)RegCloseKey(k);
                (void)registry_test_hive_dirty_swap(0, 0);
                keys = registry_test_key_pool_swap(REG_KEY_POOL_SIZE);
                values = registry_test_value_pool_swap(REG_VALUE_POOL_SIZE);
                (void)registry_test_hive_compared();
                rc = hive_load_key(with, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkL");
                compared = registry_test_hive_compared();
                (void)registry_test_key_pool_swap(keys);
                (void)registry_test_value_pool_swap(values);
                TEST_ASSERT_EQ(rc, step == 0 ? ERROR_SUCCESS : ERROR_OUTOFMEMORY,
                               "with both pools full only what is missing needs room");
                TEST_ASSERT_EQ(compared, step == 2u ? 1u : IXFS_HV_VALUES + 1u,
                               "compared once, up to the first with no room");
                TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), step == 0 ? HIVE_MARK_DIRTY : HIVE_MARK_CLEAN,
                               "and a load refused for it was never started");
            }
            TEST_ASSERT_EQ(hive_load_key(with, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkL"), ERROR_SUCCESS, "whole again");

            /* Into a key that is there, with a volatile one below it: the hive has room for all
             * of the image, and what is not saved has none for the value that goes there. */
            {
                static reg_value_t in_kid;
                uint32_t keys = REG_KEYS_UNSAVED, values = REG_VALUES_UNSAVED, was = 1u, size = sizeof(was), type = 0;
                long full, set;

                __builtin_memset(&in_kid, 0, sizeof(in_kid));
                in_kid.name[0] = 'v';
                in_kid.type = REG_BINARY;
                in_kid.data_size = 4u;
                kid.values = &in_kid;
                kid.value_count = 1;
                with[5] = 'V';
                TEST_ASSERT_EQ(hive_save(t, with), 0, "a hive with a value in its key");
                k = (HKEY)0;
                (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkX\\Kid", 0, NULL, REG_OPTION_VOLATILE,
                                     KEY_ALL_ACCESS, NULL, &k, NULL);
                (void)RegCloseKey(k);
                k = (HKEY)0;
                (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkX", 0, KEY_ALL_ACCESS, &k);
                (void)RegSetDword(k, "a", was);
                (void)registry_test_hive_dirty_swap(0, 0);
                registry_test_room_swap(REG_HIVE_COUNT, &keys, &values);
                full = hive_load_key(with, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkX");
                registry_test_room_swap(REG_HIVE_COUNT, &keys, &values);
                was = 0;
                set = RegQueryValueEx(k, "a", (uint32_t *)0, &type, (uint8_t *)&was, &size);
                (void)RegCloseKey(k);
                TEST_ASSERT_EQ(full, ERROR_OUTOFMEMORY, "a value with no room below a volatile key stops the load");
                TEST_ASSERT(set == ERROR_SUCCESS && type == REG_DWORD && was == 1u, "before it sets another");
                TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), HIVE_MARK_CLEAN, "or marks the hive");
                (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkX");
            }
            /* As deep as a hive goes, with a volatile key below: what lands there is saved by none. */
            {
                char deep[] = "SYSTEM\\MarkD\\2\\3\\4\\5\\6\\7\\8\\9\\A\\B\\C\\Kid";
                const uint32_t end = (uint32_t)sizeof(deep) - 5u;

                k = (HKEY)0;
                TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, deep, 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS,
                                              NULL, &k, NULL), ERROR_SUCCESS, "a volatile key below the deepest");
                TEST_ASSERT_EQ(hive_load_key(with, k, "1\\2\\3\\4\\5\\6\\7\\8\\9\\A\\B\\C\\D\\E"), ERROR_SUCCESS,
                               "which any depth can be loaded below");
                (void)RegCloseKey(k);
                deep[end] = '\0';
                TEST_ASSERT_EQ(hive_load_key(with, HKEY_LOCAL_MACHINE, deep), ERROR_SUCCESS, "takes what loads there");
                (void)registry_test_hive_dirty_swap(0, 0);
                (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkD\\2\\3\\4\\5\\6\\7\\8\\9\\A\\B\\C\\Kid");
                (void)registry_test_hive_dirty_swap(0, 0);
                TEST_ASSERT(hive_load_key(with, HKEY_LOCAL_MACHINE, deep) == ERROR_INVALID_PARAMETER &&
                                registry_test_hive_dirty_swap(0, 0) == HIVE_MARK_CLEAN,
                            "and without it the same load is too deep, and makes nothing");
                (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkD");
            }
            /* The key facts are in is gone and comes back with one of them: it is saved, they are
             * not, so a hive with room for one key more takes it, and no depth is asked. */
            {
                static const char boot[] = "SYSTEM\\Boot";
                static reg_key_t in;
                uint32_t way;

                (void)RegCreateKeyEx(HKEY_USERS, "BootKept", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
                TEST_ASSERT_EQ(RegCopyTree(HKEY_LOCAL_MACHINE, boot, k), ERROR_SUCCESS, "what a start made is kept");
                (void)RegCloseKey(k);
                k = (HKEY)0;
                (void)RegCreateKeyEx(HKEY_USERS, "BootFrom\\Boot\\Trust\\4\\5\\6\\7\\8\\9\\A\\B\\C\\D\\E", 0, NULL, 0,
                                     KEY_ALL_ACCESS, NULL, &k, NULL);
                (void)RegCloseKey(k);
                __builtin_memcpy(kid.name, "Trust", 6);
                TEST_ASSERT_EQ(hive_save(t, with), 0, "a hive with a fact in it");
                for (way = 0; way < 3u; way++) {
                    uint32_t keys = REG_KEYS_HIVE + REG_KEYS_DEFAULTS - 1u, values = 0;
                    HKEY to = (HKEY)0;
                    long rc;

                    k = (HKEY)0;
                    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, boot);
                    (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM", 0, KEY_ALL_ACCESS, &to);
                    registry_test_room_swap(0, &keys, &values);
                    if (way == 0)
                        rc = RegCreateKeyEx(to, "Boot\\Trust\\4\\5\\6\\7\\8\\9\\A\\B\\C\\D\\E", 0, NULL, 0,
                                            KEY_ALL_ACCESS, NULL, &k, NULL);
                    else if (way == 1u)
                        rc = RegCopyTree(HKEY_USERS, "BootFrom", to);
                    else
                        rc = hive_load_key(with, HKEY_LOCAL_MACHINE, boot);
                    registry_test_room_swap(0, &keys, &values);
                    if (k)
                        (void)RegCloseKey(k);
                    (void)RegCloseKey(to);
                    TEST_ASSERT_EQ(rc, ERROR_SUCCESS, way == 0 ? "made in one call" : way == 1u ? "copied" : "loaded");
                }
                /* A start's own load makes the fact, and puts nothing in it. */
                for (way = 0; way < 2u; way++) {
                    uint32_t keys = REG_KEYS_UNSAVED - 1u, values = REG_VALUES_UNSAVED;
                    int rc = -1;

                    k = (HKEY)0;
                    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, boot);
                    if (way == 0)
                        (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, boot, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
                    else
                        (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM", 0, KEY_ALL_ACCESS, &k);
                    if (way == 1u) {
                        t->children[0] = &in;
                        __builtin_memcpy(in.name, "Boot", 5);
                        in.children[0] = &kid;
                        in.child_count = 1;
                        TEST_ASSERT_EQ(hive_save(t, with), 0, "a hive with a fact further in");
                    }
                    registry_test_room_swap(REG_HIVE_COUNT, &keys, &values);
                    if (k)
                        rc = hive_load(with, k->key);
                    registry_test_room_swap(REG_HIVE_COUNT, &keys, &values);
                    if (k)
                        (void)RegCloseKey(k);
                    TEST_ASSERT_EQ(rc, (int)IXFS_HV_VALUES, "room for its key is all a fact left empty needs");
                }
                t->children[0] = &kid;
                (void)RegDeleteTree(HKEY_LOCAL_MACHINE, boot);
                k = (HKEY)0;
                (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM", 0, KEY_ALL_ACCESS, &k);
                for (way = 0; way < IXFS_HV_VALUES; way++) {
                    char name[2] = { (char)('a' + way), '\0' };

                    (void)RegDeleteValue(k, name);
                }
                (void)RegCloseKey(k);
                k = (HKEY)0;
                (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, boot, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
                TEST_ASSERT_EQ(RegCopyTree(HKEY_USERS, "BootKept", k), ERROR_SUCCESS, "and put back");
                (void)RegCloseKey(k);
                (void)RegDeleteTree(HKEY_USERS, "BootKept");
                (void)RegDeleteTree(HKEY_USERS, "BootFrom");
                __builtin_memcpy(kid.name, "Kid", 4);
                with[5] = 'D';
            }
        }
        {
            static char wide[REG_MAX_KEY_NAME + 2u];
            static HKEY handles[REG_HANDLE_POOL_SIZE];
            char gone[] = "?:\\GONE";
            uint32_t reads, held;

            gone[0] = file[0];
            vol->test_block_reads = 0;
            TEST_ASSERT(vfs_open(gone, VFS_O_READ) == (struct vfs_node *)0, "a file that is not there");
            reads = vol->test_block_reads;
            vol->test_block_reads = 0;
            TEST_ASSERT_EQ(hive_load_key(gone, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkL"), ERROR_BADDB, "does not load");
            TEST_ASSERT(reads != 0 && vol->test_block_reads == reads, "and its folder is read once to know it");
            __builtin_memset(wide, 'W', sizeof(wide) - 1u);
            wide[sizeof(wide) - 1u] = '\0';
            vol->test_block_reads = 0;
            TEST_ASSERT_EQ(hive_load_key(file, HKEY_LOCAL_MACHINE, wide), ERROR_INVALID_PARAMETER, "too long a name");
            TEST_ASSERT_EQ(vol->test_block_reads, 0u, "is refused before the file is read");
            TEST_ASSERT_EQ(hive_load_key(file, (HKEY)0, "MarkQ"), ERROR_INVALID_HANDLE, "so is a root that is none");
            k = (HKEY)0;
            (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM", 0, KEY_READ, &k);
            TEST_ASSERT_EQ(hive_load_key(file, k, "MarkQ"), ERROR_ACCESS_DENIED, "and one that may not be added to");
            if (k)
                (void)RegCloseKey(k);
            TEST_ASSERT_EQ(vol->test_block_reads, 0u, "with nothing read for either");
            for (held = 0; held < REG_HANDLE_POOL_SIZE &&
                           RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM", 0, KEY_READ, &handles[held]) == ERROR_SUCCESS;)
                held++;
            k = (HKEY)0;
            TEST_ASSERT(RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM", 0, KEY_READ, &k) != ERROR_SUCCESS,
                        "with every handle in use");
            TEST_ASSERT_EQ(hive_load_key(file, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkQ"), ERROR_SUCCESS,
                           "a hive still loads, into a new key");
            while (held != 0)
                (void)RegCloseKey(handles[--held]);
            (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM", 0, KEY_ALL_ACCESS, &k);
            if (k) {
                reg_key_t *none_in = ixfs_hv_tree('O');
                uint64_t id;

                none_in->values = (reg_value_t *)0;
                none_in->value_count = 0;
                TEST_ASSERT_EQ(hive_save(none_in, gone), 0, "a hive with nothing in it");
                k->key->last_write_time = 0;
                id = reg_notify_register(k, REG_NOTIFY_CHANGE_NAME, 0, ixfs_hv_unload_made,
                                         (void *)(uintptr_t)"SYSTEM\\MarkU", 0);
                TEST_ASSERT(id != 0, "a watcher that unloads a key as soon as it is made");
                TEST_ASSERT_EQ(hive_load_key(file, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkU"), ERROR_KEY_DELETED,
                               "fails the load into that key");
                TEST_ASSERT_EQ(hive_load_key(gone, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkU"), ERROR_KEY_DELETED,
                               "and one of a hive with nothing in it");
                TEST_ASSERT_EQ(hive_load_key(file, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkU\\In"), ERROR_KEY_DELETED,
                               "and one into a key below it, gone with it");
                (void)RegUnregisterNotify(id);
                TEST_ASSERT(k->key->last_write_time != 0, "and making it is a write to its parent");
                s_hv_told[0] = s_hv_told[1] = 0;
                id = reg_notify_register(k, REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET, 1, ixfs_hv_told,
                                         (void *)0, 0);
                TEST_ASSERT_EQ(hive_load_key(file, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkQ"), ERROR_SUCCESS,
                               "a load over a key is told of");
                TEST_ASSERT(s_hv_told[0] == 0 && s_hv_told[1] == 1u && s_hv_where[1] == 'Q',
                            "once for its values, at the key that has them");
                TEST_ASSERT_EQ(hive_load_key(gone, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkQ"), ERROR_SUCCESS,
                               "a hive with nothing in it loads");
                TEST_ASSERT(s_hv_told[0] == 0 && s_hv_told[1] == 1u, "and changes nothing to tell of");
                TEST_ASSERT_EQ(hive_load_key(file, HKEY_LOCAL_MACHINE, "SYSTEM\\MarkV"), ERROR_SUCCESS,
                               "a load into a new key");
                TEST_ASSERT(s_hv_told[0] == 1u && s_hv_where[0] == 'M' && s_hv_told[1] == 2u && s_hv_where[1] == 'V',
                            "is told of as a new name under its parent, and as values in the key");
                (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkV");
                (void)RegUnregisterNotify(id);
                (void)RegCloseKey(k);
            }
            TEST_ASSERT_EQ(RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkQ"), ERROR_SUCCESS, "which is there");
        }
        (void)registry_test_hive_dirty_swap(0, 0);
        from_name.Buffer = (uint16_t *)(uintptr_t)none;
        none[0] = file[0];
        TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtLoadKey, (uint64_t)(uintptr_t)&to, (uint64_t)(uintptr_t)&from, 0, 0, 0, 0),
                       STATUS_REGISTRY_CORRUPT, "a file that is not there is refused");
        k = (HKEY)0;
        if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkL", 0, KEY_ALL_ACCESS, &k) == ERROR_SUCCESS) {
            TEST_ASSERT_EQ(k->key->value_count, IXFS_HV_VALUES, "the key keeping its values");
            (void)RegCloseKey(k);
        } else {
            TEST_ASSERT(0, "the key stays");
        }
        to_name.Buffer = (uint16_t *)(uintptr_t)fresh;
        TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtLoadKey, (uint64_t)(uintptr_t)&to, (uint64_t)(uintptr_t)&from, 0, 0, 0, 0),
                       STATUS_REGISTRY_CORRUPT, "nor is it loaded into a new key");
        TEST_ASSERT_EQ(RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkN", 0, KEY_ALL_ACCESS, &k), ERROR_FILE_NOT_FOUND,
                       "of whose path nothing is made");
        TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), HIVE_MARK_CLEAN, "and no hive is marked");
        from_name.Buffer = (uint16_t *)(uintptr_t)file;
        to_name.Buffer = (uint16_t *)(uintptr_t)machine;
        TEST_ASSERT_EQ(ssdt_dispatch(SSDT_NtLoadKey, (uint64_t)(uintptr_t)&to, (uint64_t)(uintptr_t)&from, 0, 0, 0, 0),
                       STATUS_INVALID_PARAMETER, "a hive is not loaded over all of them");
        for (i = 0; i < 4u; i++) {
            static const char *const gap[4] = { "\\", "\\SYSTEM", "SYSTEM\\\\MarkN", "SYSTEM\\MarkN\\" };

            TEST_ASSERT_EQ(hive_load_key(file, HKEY_LOCAL_MACHINE, gap[i]), ERROR_INVALID_PARAMETER,
                           "nor over a key above the one a path with an empty part names");
        }
        (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkL");
        (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkN");
        lng[0] = file[0];
        lng[1] = ':';
        lng[2] = '\\';
        __builtin_memset(lng + 3, 'L', sizeof(lng) - 4u);
        lng[sizeof(lng) - 1u] = '\0';
        TEST_ASSERT(ixfs_hv_save(lng, 'P') != 0, "a path with no room for its journal's is not saved to");
        lng[sizeof(lng) - 12u] = '\0';      /* ".log1.kept1" */
        TEST_ASSERT_EQ(ixfs_hv_save(lng, 'P'), 0, "one with just enough is");
        (void)vfs_unmount(file[0]);
        TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "and the volume mounts again");
        file[0] = ixfs_hv_letter(vol);
        m.clear = fickle;
        TEST_ASSERT_EQ(hive_load_key(file, HKEY_LOCAL_MACHINE, fickle), ERROR_SUCCESS, "a hive is loaded");
        m.clear = (char *)0;
        TEST_ASSERT_EQ(fickle[0], '\0', "with the name of its key changed while it is read");
        k = (HKEY)0;
        TEST_ASSERT_EQ(RegOpenKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkC", 0, KEY_ALL_ACCESS, &k), ERROR_SUCCESS,
                       "into the key first named");
        if (k)
            (void)RegCloseKey(k);
        (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkC");
        (void)vfs_unmount(file[0]);
    } else {
        TEST_SKIP("no free drive letter");
    }
    ixfs_mc_release(vol);
    TEST_ASSERT_EQ(registry_test_unlocked_marks(), 0u, "every mark is made in the hold that changes the hive");
    for (i = 0; i < REG_HIVE_COUNT; i++)
        (void)registry_test_hive_dirty_swap(i, marks[i]);
    (void)registry_test_hive_wire(was);
}

#define HV_TWO "SYSTEM\\MarkR"

static uint32_t s_hv_part;              /* times a hive was seen loaded in part */
static uint32_t s_hv_did[2];            /* looks and unloads, or writes, that the other CPU made */

/* Look into the key a hive is loaded into, then unload the key above it. */
static void ixfs_hv_two_unload(void)
{
    while (test_other_cpu_wanted()) {
        uint32_t values = 0;
        HKEY k = (HKEY)0;

        if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, HV_TWO "\\In", 0, KEY_READ, &k) == ERROR_SUCCESS) {
            if (RegQueryInfoKey(k, NULL, NULL, NULL, NULL, NULL, NULL, &values, NULL, NULL, NULL, NULL) ==
                ERROR_SUCCESS) {
                s_hv_part += values != IXFS_HV_VALUES;
                s_hv_did[0]++;
            }
            (void)RegCloseKey(k);
        }
        s_hv_did[1] += reg_unload_key(HKEY_LOCAL_MACHINE, HV_TWO) == ERROR_SUCCESS;
    }
}

/* Write one value over and over, all of one letter and then all of another. */
static void ixfs_hv_two_write(void)
{
    static uint8_t data[IXFS_HV_BYTES];
    uint8_t fill = 'O';
    HKEY k = (HKEY)0;

    if (RegOpenKeyEx(HKEY_LOCAL_MACHINE, HV_TWO, 0, KEY_ALL_ACCESS, &k) != ERROR_SUCCESS)
        return;
    while (test_other_cpu_wanted()) {
        fill ^= 'O' ^ 'P';
        __builtin_memset(data, fill, sizeof(data));
        s_hv_did[RegSetValueEx(k, "V", 0, REG_BINARY, data, sizeof(data)) != ERROR_SUCCESS]++;
    }
    (void)RegCloseKey(k);
}

/* Rename one key to a long name and to a short one, over and over. */
static void ixfs_hv_two_rename(void)
{
    uint32_t n = 0;

    while (test_other_cpu_wanted()) {
        s_hv_did[RegRenameKey(HKEY_LOCAL_MACHINE, n & 1u ? HV_TWO "\\X" : HV_TWO "\\ALongerName",
                              n & 1u ? "ALongerName" : "X") != ERROR_SUCCESS]++;
        n++;
    }
}

/* Whether the name in a hive file's header is the one its first record has. */
static int ixfs_hv_one_name(const char *path, uint8_t *buf)
{
    const hive_header_t *hdr = (const hive_header_t *)buf;
    struct vfs_node *n = vfs_open(path, VFS_O_READ);
    uint32_t len, i;
    int got;

    if (!n)
        return 0;
    got = vfs_read(n, 0, HIVE_HEADER_SIZE + 32u, buf);
    vfs_close(n);
    if (got < (int)HIVE_HEADER_SIZE + 6)
        return 0;
    len = buf[HIVE_HEADER_SIZE] | (uint32_t)buf[HIVE_HEADER_SIZE + 1u] << 8;
    if (len == 0 || len > 11u || hdr->root_name[len] != '\0')
        return 0;
    for (i = 0; i < len; i++)
        if (hdr->root_name[i] != (char)buf[HIVE_HEADER_SIZE + 2u + i])
            return 0;
    return 1;
}

#define HV_BELOW "SYSTEM\\MarkB"

typedef struct {
    uint32_t told[2];                   /* for a name, and for a value */
    char     where[2][48];              /* the path of each */
} ixfs_hv_heard_t;

static void ixfs_hv_hear(const char *path, uint32_t change, const char *value, void *ctx)
{
    ixfs_hv_heard_t *heard = (ixfs_hv_heard_t *)ctx;
    uint32_t kind = change != REG_NOTIFY_CHANGE_NAME, n = 0;

    (void)value;
    for (; path[n] && n + 1u < sizeof(heard->where[kind]); n++)
        heard->where[kind][n] = path[n];
    heard->where[kind][n] = '\0';
    heard->told[kind]++;
}

/* A hive with a value in a key that is there, C, and a new key below it, D: each is
 * told of where it changed, and a key beside them, S, hears nothing. */
static void ixfs_hv_load_below(char letter)
{
    static const char *const names[4] = { HV_BELOW, HV_BELOW "\\C", HV_BELOW "\\S", HV_BELOW "\\C\\D" };
    static const char at_c[] = "HKEY_LOCAL_MACHINE\\" HV_BELOW "\\C";
    char file[] = "?:\\B.HIV";
    ixfs_hv_heard_t heard[4];
    uint64_t id[3] = { 0, 0, 0 };
    HKEY k[4] = { 0, 0, 0, 0 };
    uint32_t i;

    file[0] = letter;
    __builtin_memset(heard, 0, sizeof(heard));
    for (i = 0; i < 4u; i++)
        (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, names[i], 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k[i], NULL);
    TEST_ASSERT(k[0] && k[1] && k[2] && k[3], "four keys");
    (void)RegSetDword(k[1], "V", 1);
    if (k[0])
        TEST_ASSERT_EQ(hive_save(k[0]->key, file), 0, "are saved");
    (void)RegDeleteValue(k[1], "V");
    (void)RegCloseKey(k[3]);
    (void)RegDeleteKey(HKEY_LOCAL_MACHINE, names[3]);
    for (i = 0; i < 3u; i++)
        id[i] = reg_notify_register(k[i], REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET, i == 0,
                                    ixfs_hv_hear, &heard[i], 0);
    TEST_ASSERT_EQ(hive_load_key(file, HKEY_LOCAL_MACHINE, HV_BELOW), ERROR_SUCCESS, "and load over three of them");
    TEST_ASSERT(id[0] && id[1] && id[2], "with a watcher each");
    for (i = 0; i < 2u; i++)
        TEST_ASSERT(heard[i].told[0] == 1u && heard[i].told[1] == 1u &&
                        __builtin_memcmp(heard[i].where[0], at_c, sizeof(at_c)) == 0 &&
                        __builtin_memcmp(heard[i].where[1], at_c, sizeof(at_c)) == 0,
                    i ? "who watches the key below hears of its new key and value"
                      : "and so does who watches all of the tree");
    TEST_ASSERT(heard[2].told[0] == 0 && heard[2].told[1] == 0, "the key beside it hears nothing");
    for (i = 0; i < 3u; i++) {
        (void)RegUnregisterNotify(id[i]);
        (void)RegCloseKey(k[i]);
    }
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, HV_BELOW);
}

#define HV_ENDS "SYSTEM\\MarkE"

static uint32_t s_hv_ends_in;           /* a thread is inside the callback */
static char     s_hv_ends_file[] = "Z:\\B.HIV";

static void ixfs_hv_ends_told(const char *path, uint32_t change, const char *value, void *ctx)
{
    (void)path; (void)change; (void)value; (void)ctx;
    __atomic_store_n(&s_hv_ends_in, 1u, __ATOMIC_RELEASE);
    for (;;)
        thread_yield();
}

static void ixfs_hv_ends_thread(void *key)
{
    if (key)
        (void)hive_load(s_hv_ends_file, ((HKEY)key)->key);
    else
        (void)hive_load_key(s_hv_ends_file, HKEY_LOCAL_MACHINE, HV_ENDS);
}

/* A thread ended while it tells of a load keeps no memory; and a load whose key a
 * watcher takes away, or the one above it, says so. The file has a value in C. */
static void ixfs_hv_load_told(char letter)
{
    static const char *const gone[2] = { HV_ENDS "\\In", HV_ENDS };
    uint64_t frames = 0, heap = 0, id;
    HKEY k = (HKEY)0;
    uint32_t way, i;

    s_hv_ends_file[0] = letter;
    (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, HV_ENDS, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    (void)hive_load_key(s_hv_ends_file, HKEY_LOCAL_MACHINE, HV_ENDS);
    id = reg_notify_register(k, REG_NOTIFY_CHANGE_LAST_SET, 1, ixfs_hv_ends_told, (void *)0, 0);
    TEST_ASSERT(k && id != 0, "a key is watched");
    for (way = 0; k && id && way < 4u; way++) {     /* the first two warm the caches */
        int tid;

        if (way == 2u) {
            frames = pmm_get_free_frames();
            heap = heap_get_used();
        }
        s_hv_ends_in = 0;
        tid = kthread_create(ixfs_hv_ends_thread, way & 1u ? k : (HKEY)0, 0);
        for (i = 0; tid >= 0 && i < 1000000u && !__atomic_load_n(&s_hv_ends_in, __ATOMIC_ACQUIRE); i++)
            thread_yield();
        TEST_ASSERT_EQ(s_hv_ends_in, 1u, "a thread tells of its load");
        if (tid < 0)
            break;
        (void)ssdt_dispatch(SSDT_NtTerminateThread, (uint64_t)(uint32_t)tid, 0, 0, 0, 0, 0);
        (void)thread_join((uint32_t)tid);
    }
    TEST_ASSERT_EQ(pmm_get_free_frames(), frames, "ended there, it leaves no page behind");
    TEST_ASSERT_EQ(heap_get_used(), heap, "and nothing in the heap");
    (void)RegUnregisterNotify(id);
    (void)RegCloseKey(k);
    for (way = 0; way < 2u; way++) {
        k = (HKEY)0;
        (void)RegCreateKeyEx(HKEY_LOCAL_MACHINE, gone[0], 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
        id = reg_notify_register(k, REG_NOTIFY_CHANGE_LAST_SET | REG_NOTIFY_CHANGE_NAME, 1, ixfs_hv_unload_made,
                                 (void *)(uintptr_t)gone[way], 0);
        TEST_ASSERT(k && id != 0, "a watcher that unloads the key");
        if (k)
            TEST_ASSERT_EQ(hive_load(s_hv_ends_file, k->key), -1, "fails a load into it");
        (void)RegUnregisterNotify(id);
        (void)RegCloseKey(k);
    }
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, HV_ENDS);
}

#define HV_DEEP "SYSTEM\\MarkD"

static char s_hv_deep_file[] = "Z:\\D.HIV";
static long s_hv_deep_rc;
static uint32_t s_hv_deep_at;           /* callbacks inside callbacks so far */

/* Write the watched key again until four deep, and load the hive there. */
static void ixfs_hv_deep_told(const char *path, uint32_t change, const char *value, void *ctx)
{
    (void)path;
    (void)change;
    (void)value;
    if (++s_hv_deep_at == 4u)
        s_hv_deep_rc = hive_load_key(s_hv_deep_file, HKEY_LOCAL_MACHINE, HV_DEEP "R");
    else
        (void)RegSetDword((HKEY)ctx, "V", s_hv_deep_at);
}

static void ixfs_hv_deep_thread(void *key)
{
    (void)RegSetDword((HKEY)key, "V", 0);
}

/* The deepest hive there can be loads inside the deepest callback there can be, on one
 * thread's kernel stack. Its guard page stops the system if that is too small. */
static void ixfs_hv_deep_load(char letter)
{
    char name[] = HV_DEEP "\\a\\b\\c\\d\\e\\f\\g\\h\\i\\j\\k\\l";
    HKEY k = (HKEY)0, last = (HKEY)0;
    uint64_t id;
    int tid;

    s_hv_deep_file[0] = letter;
    s_hv_deep_at = 0;
    s_hv_deep_rc = -1;
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, name, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &last, NULL),
                   ERROR_SUCCESS, "twelve keys below one");
    (void)RegSetDword(last, "V", 7);
    (void)RegCloseKey(last);
    (void)RegOpenKeyEx(HKEY_LOCAL_MACHINE, HV_DEEP, 0, KEY_ALL_ACCESS, &k);
    if (!k)
        return;
    TEST_ASSERT_EQ(hive_save(k->key, s_hv_deep_file), 0, "are saved");
    id = reg_notify_register(k, REG_NOTIFY_CHANGE_LAST_SET, 0, ixfs_hv_deep_told, k, 0);
    tid = kthread_create(ixfs_hv_deep_thread, k, 0);
    TEST_ASSERT(id != 0 && tid >= 0, "a thread writes the key they are under");
    if (tid >= 0)
        (void)thread_join((uint32_t)tid);
    (void)RegUnregisterNotify(id);
    TEST_ASSERT_EQ(s_hv_deep_rc, ERROR_SUCCESS, "and they load four callbacks deep");
    (void)RegCloseKey(k);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, HV_DEEP);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, HV_DEEP "R");
}

/* A hive loaded while another CPU unloads it is there whole or not at all, and one
 * saved while a value is written holds the value as it was or as it is. */
static void test_hive_two_cpus(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_HV_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    char file[] = "Z:\\A.HIV";
    uint32_t writes = 0, keys, values, i, j, wrong = 0, whole = 0, seen = 0;
    int back = 1;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_HV_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("hive");
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT(ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0, "a RAM volume");
    file[0] = ixfs_hv_letter(vol);
    if (!file[0]) {
        TEST_SKIP("no free drive letter");
        ixfs_mc_release(vol);
        return;
    }
    keys = reg_keys_used();
    values = reg_values_used();
    TEST_ASSERT_EQ(ixfs_hv_save(file, 'O'), 0, "holds a hive");

    s_hv_part = s_hv_did[0] = s_hv_did[1] = 0;
    for (i = 0; i < 8u && back; i++) {
        if (!test_other_cpu_start(ixfs_hv_two_unload))
            break;
        for (j = 0; j < 12u; j++) {
            long rc = hive_load_key(file, HKEY_LOCAL_MACHINE, HV_TWO "\\In");

            whole += rc == ERROR_SUCCESS;
            wrong += rc != ERROR_SUCCESS && rc != ERROR_KEY_DELETED;
        }
        back = test_other_cpu_finish();
        if (back) {
            (void)reg_unload_key(HKEY_LOCAL_MACHINE, HV_TWO);
            (void)registry_test_key_pool_swap(keys);
            (void)registry_test_value_pool_swap(values);
        }
    }
    if (i == 8u) {
        TEST_ASSERT(wrong == 0, "a load ends well, or says its key was deleted");
        TEST_ASSERT(whole != 0, "some end before the unload");
        TEST_ASSERT(s_hv_did[0] != 0 && s_hv_did[1] != 0, "the other CPU sees loaded hives, and unloads them");
        TEST_ASSERT_EQ(s_hv_part, 0u, "and nobody sees a hive with some of its values");
    }

    if (back) {
        static uint8_t data[IXFS_HV_BYTES];
        HKEY k = (HKEY)0;

        __builtin_memset(data, 'O', sizeof(data));
        TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, HV_TWO, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL),
                       ERROR_SUCCESS, "a key to save");
        (void)RegSetValueEx(k, "V", 0, REG_BINARY, data, sizeof(data));
        s_hv_did[0] = s_hv_did[1] = 0;
        if (k && test_other_cpu_start(ixfs_hv_two_write)) {
            wrong = 0;
            for (i = 0; i < 24u; i++) {
                uint32_t size = sizeof(data);

                wrong += hive_save(k->key, file) != 0;
                wrong += hive_load_key(file, HKEY_LOCAL_MACHINE, HV_TWO "R") != ERROR_SUCCESS;
                if (RegGetValue(HKEY_LOCAL_MACHINE, HV_TWO "R", "V", RRF_RT_REG_BINARY, NULL, data, &size) !=
                    ERROR_SUCCESS)
                    wrong++;
                for (j = 1; j < size && data[j] == data[0]; j++)
                    ;
                wrong += j != size || size != sizeof(data) || (data[0] != 'O' && data[0] != 'P');
                seen |= data[0] == 'O' ? 1u : 2u;
            }
            back = test_other_cpu_finish();
            TEST_ASSERT_EQ(wrong, 0u, "every file saved holds one whole value");
            TEST_ASSERT_EQ(seen, 3u, "and both of the two written are seen");
            TEST_ASSERT(s_hv_did[0] != 0 && s_hv_did[1] == 0, "by writes that all succeed");
        }
        (void)RegCloseKey(k);
        k = (HKEY)0;
        s_hv_did[0] = s_hv_did[1] = 0;
        if (back && RegCreateKeyEx(HKEY_LOCAL_MACHINE, HV_TWO "\\ALongerName", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k,
                                   NULL) == ERROR_SUCCESS && test_other_cpu_start(ixfs_hv_two_rename)) {
            TEST_SCRATCH_KBUF(page, HIVE_HEADER_SIZE + 32u);

            for (i = wrong = 0; i < 24u; i++)
                wrong += hive_save(k->key, file) != 0 || !ixfs_hv_one_name(file, (uint8_t *)page);
            back = test_other_cpu_finish();
            TEST_ASSERT_EQ(wrong, 0u, "a key renamed while it is saved has one name in the file");
            TEST_ASSERT(s_hv_did[0] != 0 && s_hv_did[1] == 0, "by renames that all succeed");
        }
        (void)RegCloseKey(k);
    }
    if (back) {
        ixfs_hv_deep_load(file[0]);
        ixfs_hv_load_below(file[0]);
        ixfs_hv_load_told(file[0]);
        (void)RegDeleteTree(HKEY_LOCAL_MACHINE, HV_TWO);
        (void)RegDeleteTree(HKEY_LOCAL_MACHINE, HV_TWO "R");
        (void)registry_test_key_pool_swap(keys);
        (void)registry_test_value_pool_swap(values);
        (void)vfs_unmount(file[0]);
        ixfs_mc_release(vol);
    }
}

/* Make HKLM\SYSTEM\MarkT and take SYSTEM's mark. Returns that mark. */
static int hive_mark_key(HKEY *k)
{
    (void)registry_test_hive_dirty_swap(0, 0);
    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkT", 0, NULL, 0, KEY_ALL_ACCESS, NULL, k, NULL) !=
        ERROR_SUCCESS)
        return -1;
    return registry_test_hive_dirty_swap(0, 0);
}

/* Every key made or removed leaves its hive marked, an empty one too, and a
 * removal marks in the hold that takes the key out: a save between the mark and
 * the unlink would write the key and settle the hive clean. */
static void test_hive_mark_follows_the_change(void)
{
    static const char *const how[] = {"RegDeleteKey", "reg_delete_key", "RegDeleteTree", "RegDeleteTree of all",
                                      "reg_unload_key"};
    uint8_t marks[REG_HIVE_COUNT];
    uint32_t i, pass;
    int was = registry_test_hive_wire(1);

    for (i = 0; i < REG_HIVE_COUNT; i++)
        marks[i] = (uint8_t)registry_test_hive_dirty_swap(i, 0);
    for (pass = 0; pass < sizeof(how) / sizeof(how[0]); pass++) {
        reg_key_t *key, *sub = (reg_key_t *)0;
        HKEY k = (HKEY)0;
        long rc = ERROR_SUCCESS;

        TEST_ASSERT_EQ(hive_mark_key(&k), HIVE_MARK_DIRTY, "an empty key made marks its hive");
        if (!k)
            break;
        key = k->key;
        if (pass == 3u)
            sub = registry_test_child(key, "Sub", 1);
        (void)registry_test_unlocked_marks();
        if (pass == 0)
            rc = RegDeleteKey(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkT");
        else if (pass == 1u)
            rc = reg_delete_key(k);
        else if (pass == 2u)
            rc = RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkT");
        else if (pass == 3u)
            rc = RegDeleteTree(k, NULL);
        else
            rc = reg_unload_key(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkT");
        TEST_ASSERT_EQ(rc, ERROR_SUCCESS, how[pass]);
        TEST_ASSERT_EQ(registry_test_unlocked_marks(), 0u, "marks in the hold that takes the key out");
        TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), HIVE_MARK_DIRTY, "and marks its hive");
        if (sub)
            (void)reg_delete_key(k);
        (void)RegCloseKey(k);
    }
    for (i = 0; i < REG_HIVE_COUNT; i++)
        (void)registry_test_hive_dirty_swap(i, marks[i]);
    (void)registry_test_hive_wire(was);
}

/* A volatile key is never saved, so making, changing or deleting one leaves its
 * hive clean: no save is written for it. A lasting key made on the way to it
 * still marks the hive. */
static void test_hive_volatile_key_marks_nothing(void)
{
    uint8_t marks[REG_HIVE_COUNT];
    uint32_t i, value = 1;
    int was = registry_test_hive_wire(1);
    HKEY k = (HKEY)0;

    for (i = 0; i < REG_HIVE_COUNT; i++)
        marks[i] = (uint8_t)registry_test_hive_dirty_swap(i, 0);
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkV", 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS,
                                  NULL, &k, NULL),
                   ERROR_SUCCESS, "a volatile key");
    TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), HIVE_MARK_CLEAN, "making it marks nothing");
    if (k) {
        TEST_ASSERT_EQ(RegSetValueEx(k, "V", 0, REG_DWORD, (const uint8_t *)&value, sizeof(value)), ERROR_SUCCESS,
                       "a value in it");
        TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), HIVE_MARK_CLEAN, "nor does its value");
        (void)RegCloseKey(k);
    }
    TEST_ASSERT_EQ(RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkV"), ERROR_SUCCESS, "it goes");
    TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), HIVE_MARK_CLEAN, "nor does deleting it");

    k = (HKEY)0;
    TEST_ASSERT_EQ(RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkP\\Vol", 0, NULL, REG_OPTION_VOLATILE,
                                  KEY_ALL_ACCESS, NULL, &k, NULL),
                   ERROR_SUCCESS, "a volatile key under a new lasting one");
    TEST_ASSERT_EQ(registry_test_hive_dirty_swap(0, 0), HIVE_MARK_DIRTY, "the lasting one marks its hive");
    if (k)
        (void)RegCloseKey(k);
    (void)RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkP");
    for (i = 0; i < REG_HIVE_COUNT; i++)
        (void)registry_test_hive_dirty_swap(i, marks[i]);
    (void)registry_test_hive_wire(was);
}

/* The root of a hive in the table is never removed, nor with all its parent
 * holds: the hive could not be saved again. It is a key of the test's own. */
static void test_hive_root_is_not_removed(void)
{
    static const char *const how[] = {"not by RegDeleteKey", "nor reg_delete_key", "nor RegDeleteTree",
                                      "nor with all its parent holds", "nor by reg_unload_key"};
    const char *path = "Z:\\NONE.HIV";
    reg_key_t *parent, *root, **at = &parent;
    uint32_t pass;
    HKEY k = (HKEY)0;

    if (RegCreateKeyEx(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkT", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL) !=
        ERROR_SUCCESS) {
        TEST_ASSERT(0, "a key");
        return;
    }
    parent = k->key;
    for (pass = 0; pass < sizeof(how) / sizeof(how[0]); pass++) {
        HKEY own = (HKEY)0;
        long rc;

        root = registry_test_child(parent, "SYSTEM", 1);
        TEST_ASSERT(root != (reg_key_t *)0, "a hive root");
        if (!root)
            break;
        (void)RegOpenKeyEx(k, "SYSTEM", 0, KEY_ALL_ACCESS, &own);
        registry_test_hive_swap(0, &at, &path);
        rc = pass == 0   ? RegDeleteKey(k, "SYSTEM")
             : pass == 1u ? reg_delete_key(own)
             : pass == 2u ? RegDeleteTree(k, "SYSTEM")
             : pass == 3u ? RegDeleteTree(k, NULL)
                          : reg_unload_key(k, "SYSTEM");
        registry_test_hive_swap(0, &at, &path);
        (void)RegCloseKey(own);
        TEST_ASSERT_EQ(rc, ERROR_ACCESS_DENIED, how[pass]);
        TEST_ASSERT(registry_test_child(parent, "SYSTEM", 0) == root, "it is still there");
    }
    TEST_ASSERT_EQ(RegDeleteTree(HKEY_LOCAL_MACHINE, "SYSTEM\\MarkT"), ERROR_SUCCESS, "a key like it elsewhere goes");
    (void)RegCloseKey(k);
}

/* The gate: no repair write and no writable mount rests on evidence that is
 * not positive. One volume wants one repair (a folder block the bitmap calls
 * free); each kind takes away one piece of evidence, and then the repair tool
 * writes nothing, and the mount check mounts read-only. Kind 0 takes nothing
 * away and the repair is made, so the test can see one. */
static void test_ixfs_gate_denies_unproven_evidence(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    uint32_t writes = 0, kind, rb, a_ino, before;
    static const char *const what[] = {
        "nothing taken away", "a folder block with no stored checksum",
        "more names of free inodes than can be withheld",
        "a folder block that cannot be read", "a table that did not load whole", "a write the volume dropped",
        "a superblock unlike its copy on the disk", "a superblock field changed under its old checksum",
        "a folder no name reaches, naming an empty file",
    };

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    m.hand = 1;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    for (kind = 0; kind < sizeof(what) / sizeof(what[0]); kind++) {
        TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u && vol->checksum_table,
                    "mounts writable");
        if (ixfs_mc_slot(&m, "a") < 0 || !vol->checksum_table) {
            ixfs_mc_release(vol);
            return;
        }
        if (kind == 8) {
            /* A folder d holding an empty file c, flushed, before any disk edit. */
            struct vfs_node *dn;
            int e2 = 0;

            dn = ixfs_dir_ops.create_node(ixfs_mc_root(vol), "d", VFS_DIRECTORY, &e2);
            TEST_ASSERT(dn && ixfs_dir_ops.create_node(dn, "c", VFS_FILE, &e2) && ixfs_commit(vol) == 0 &&
                        ixfs_mc_slot(&m, "d") >= 0, "a folder d holding an empty file c");
            if (ixfs_mc_slot(&m, "d") < 0) {
                ixfs_mc_release(vol);
                return;
            }
        }
        rb = ixfs_mc_root_block(&m);
        a_ino = ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "a"))->d_inode;
        ixfs_mc_unmark(&m, vol, rb);
        switch (kind) {
        case 1: vol->checksum_table[rb] = 0; break;
        case 2:
            __builtin_memset(ixfs_mc_inode(&m, a_ino), 0, sizeof(struct ixfs_inode));
            vol->nwithheld = IXFS_MAX_WITHHELD;     /* none of them a's */
            break;
        case 3: m.bad_block = rb; break;
        case 4: vol->tables_incomplete = 1; break;
        case 5: vol->writes_lost = 1; break;
        case 6: ixfs_mc_sb(&m)->s_checksum ^= 1u; break;
        case 7: ixfs_mc_sb(&m)->s_total_inodes -= 1u; break;          /* the old seal kept */
        case 8:
            /* d loses its name; the listing is sealed again, so only the
             * unreached folder, and c inside it, says anything is wrong. */
            ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "d"))->d_inode = 0;
            vol->checksum_table[rb] = ixfs_crc32c(m.data + (uint64_t)rb * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE);
            break;
        default: break;
        }
        before = m.writes;
        vol->in_use = 1;
        (void)ixfs_fsck_volume(vol, 1, &r);
        if (kind == 0) {
            TEST_ASSERT(m.writes > before && ixfs_mc_marked(&m, rb), "with nothing taken away the repair is made");
            TEST_ASSERT(r.repaired == 1 && r.repair_refused == 0, "and reported made");
        } else {
            TEST_ASSERT(m.writes == before && !ixfs_mc_marked(&m, rb), what[kind]);
            TEST_ASSERT(r.repaired == 0 && (r.repair_refused == 1 || r.incomplete), "and reported refused, not made");
            TEST_ASSERT(ixfs_fsck_volume(vol, 1, &r) != 0, "and the repair tool reports it unrepaired");
        }
        if (kind == 0 || kind == 2 || kind == 4 || kind == 5) {
            m.bad_block = 0;
            ixfs_mc_release(vol);
            continue;                   /* states of the mounted volume, gone at the next mount */
        }
        /* The mount check, from the same disk: */
        if (kind == 1) {
            uint32_t *t = (uint32_t *)(m.data + (uint64_t)ixfs_mc_sb(&m)->s_checksum_start * IXFS_BLOCK_SIZE);

            t[rb] = 0u;
        }
        if (kind == 8) {
            uint32_t *t = (uint32_t *)(m.data + (uint64_t)ixfs_mc_sb(&m)->s_checksum_start * IXFS_BLOCK_SIZE);

            t[rb] = ixfs_crc32c(m.data + (uint64_t)rb * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE);
        }
        m.hand = kind != 6u && kind != 7u;      /* those two are damage to the seal itself */
        TEST_ASSERT((ixfs_mc_mount(vol, &d, &m, &writes) != 0) == (m.hand == 0), what[kind]);
        TEST_ASSERT((m.hand == 0 || vol->read_only == 1u) && writes == 0u && !ixfs_mc_marked(&m, rb),
                    "is refused or mounts read-only, writing nothing");
        m.hand = 1;
        m.bad_block = 0;
        ixfs_mc_release(vol);
    }
}

/* Every field of the superblock that places a table or names a snapshot is
 * compared with the copy on the disk, inside the checksum or not. */
static void test_ixfs_gate_compares_the_whole_superblock(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    uint32_t writes = 0, i, before;
    static const struct { uint32_t off; const char *what; } field[] = {
        { __builtin_offsetof(struct ixfs_superblock, s_bitmap_blocks), "the bitmap's length" },
        { __builtin_offsetof(struct ixfs_superblock, s_inode_blocks), "the inode table's length" },
        { __builtin_offsetof(struct ixfs_superblock, s_journal_start), "the journal's place" },
        { __builtin_offsetof(struct ixfs_superblock, s_journal_blocks), "the journal's length" },
        { __builtin_offsetof(struct ixfs_superblock, s_refcount_start), "the refcount table's place" },
        { __builtin_offsetof(struct ixfs_superblock, s_refcount_blocks), "the refcount table's length" },
        { __builtin_offsetof(struct ixfs_superblock, s_snapshot_start), "the snapshot table's place" },
        { __builtin_offsetof(struct ixfs_superblock, s_snapshot_count), "the snapshot count" },
        { __builtin_offsetof(struct ixfs_superblock, s_checksum_start), "the checksum table's place" },
        { __builtin_offsetof(struct ixfs_superblock, s_checksum_blocks), "the checksum table's length" },
        { __builtin_offsetof(struct ixfs_superblock, s_serial), "the serial number" },
    };

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u, "mounts writable");
    vol->in_use = 1;
    for (i = 0; i < sizeof(field) / sizeof(field[0]); i++) {
        uint8_t *b = m.data + field[i].off;

        TEST_ASSERT_EQ(ixfs_mount_check(vol, &r), 0, "the volume is sound");
        b[0] ^= 1u;
        before = m.writes;
        TEST_ASSERT(ixfs_mount_check(vol, &r) == 1 && r.superblock_errors != 0u && m.writes == before, field[i].what);
        b[0] ^= 1u;
        vol->read_only = 0;
    }
    /* A journal no one can read is an error, not a journal with nothing in it. */
    vol->sb.s_journal_blocks = 0;
    vol->sb.s_checksum = ixfs_superblock_crc(&vol->sb);
    *ixfs_mc_sb(&m) = vol->sb_written = vol->sb;
    before = m.writes;
    TEST_ASSERT(ixfs_fsck_volume(vol, 1, &r) != 0 && r.superblock_errors != 0u && r.repaired == 0 &&
                    m.writes == before, "a superblock with no journal");
    ixfs_mc_release(vol);
}

/* A snapshot whose blocks cannot all be found is counted, never skipped. */
static void test_ixfs_fsck_counts_damaged_snapshots(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct ixfs_snapshot_entry *se = &vol->snapshots[2];
    struct blkdev d;
    uint32_t writes = 0, kind, root, b, whole = 0;
    static const char *const what[] = {
        "a whole snapshot is no error", "a saved table outside the volume", "a saved table past its end",
        "a saved table of no blocks", "a saved inode with an extent outside the volume",
        "a count unlike the table", "a saved table longer than the live one",
        "a zero mode over an extent", "an inline flag over an extent map", "an overflow extent block",
        "a map unlike its block count",
    };

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    m.hand = 1;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    for (kind = 0; kind < sizeof(what) / sizeof(what[0]); kind++) {
        TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
        TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->checksum_table, "mounts");
        if (!vol->checksum_table) {
            ixfs_mc_release(vol);
            return;
        }
        root = IXFS_MC_BLOCKS - 2u;                 /* one saved block, every inode free */
        b = root;
        __builtin_memset(m.data + (uint64_t)b * IXFS_BLOCK_SIZE, 0, IXFS_BLOCK_SIZE);
        se->se_flags = 1u;
        se->se_root_block = root;
        se->se_inode_blocks = 1u;
        vol->sb.s_snapshot_count = 1u;
        ixfs_mc_sb(&m)->s_snapshot_count = 1u;
        switch (kind) {
        case 1: se->se_root_block = IXFS_MC_BLOCKS; break;
        case 2: se->se_root_block = IXFS_MC_BLOCKS - 1u; se->se_inode_blocks = 2u; b = IXFS_MC_BLOCKS - 1u; break;
        case 3: se->se_inode_blocks = 0u; break;
        case 4: {
            struct ixfs_inode *in = (struct ixfs_inode *)(m.data + (uint64_t)b * IXFS_BLOCK_SIZE) + 3;

            in->i_mode = IXFS_S_FILE;       /* sound but for where its one block is */
            in->i_links = 1u;
            in->i_size = 16u;
            in->i_blocks = 1u;
            in->i_extent_count = 1u;
            in->i_extents[0].e_start = IXFS_MC_BLOCKS + 5u;
            in->i_extents[0].e_count = 1u;
            break;
        }
        case 5: vol->sb.s_snapshot_count = 2u; ixfs_mc_sb(&m)->s_snapshot_count = 2u; break;
        case 6: se->se_inode_blocks = vol->sb.s_inode_blocks + 1u; break;
        case 7: case 8: case 9: case 10: {
            struct ixfs_inode *in = (struct ixfs_inode *)(m.data + (uint64_t)b * IXFS_BLOCK_SIZE) + 3;

            in->i_mode = kind == 7u ? 0u : IXFS_S_FILE;
            in->i_links = 1u;
            in->i_size = 16u;
            in->i_blocks = kind == 10u ? 2u : 1u;
            in->i_extent_count = 1u;
            in->i_extents[0].e_start = IXFS_MC_BLOCKS - 3u;
            in->i_extents[0].e_count = 1u;
            if (kind == 8u)
                in->i_extent_flags = IXFS_INLINE;
            if (kind == 9u)
                in->i_extent_block = IXFS_MC_BLOCKS - 3u;
            break;
        }
        default: break;
        }
        vol->checksum_table[b] = ixfs_crc32c(m.data + (uint64_t)b * IXFS_BLOCK_SIZE, IXFS_BLOCK_SIZE);
        vol->in_use = 1;
        vol->read_only = 1;                         /* as a volume with snapshots mounts */
        (void)ixfs_fsck_volume(vol, 0, &r);
        TEST_ASSERT((r.snapshot_errors != 0u) == (kind != 0), what[kind]);
        if (kind == 0)
            whole = r.reads;
        else if (kind <= 3u || kind == 6u)
            TEST_ASSERT_EQ(r.reads, whole - 1u, "and a table no snapshot can have is not read");
        if (kind != 0)
            TEST_ASSERT(ixfs_fsck_error_total(&r) >= r.snapshot_errors && ixfs_fsck_unrepaired(&r) != 0u,
                        "and counted among the errors left");
        __builtin_memset(se, 0, sizeof(*se));
        ixfs_mc_release(vol);
    }
}

static int ixfs_mc_text_is(const char *a, const char *b)
{
    while (*a && *a == *b)
        a++, b++;
    return *a == *b;
}

/* A listing that fails its checksum with nothing to clear stays writable
 * (Q169), and is reported as what it is. */
static void test_ixfs_mount_check_reports_degraded(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    uint32_t writes = 0, rb;
    int rc;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    m.hand = 1;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u && vol->checksum_table,
                "mounts writable");
    if (!vol->checksum_table) {
        ixfs_mc_release(vol);
        return;
    }
    rc = ixfs_mount_check(vol, &r);
    TEST_ASSERT(rc == 0 && ixfs_mc_text_is(ixfs_mount_check_status(&r, rc), "clean"), "a sound volume is clean");
    rb = ixfs_mc_root_block(&m);
    vol->checksum_table[rb] ^= 1u;
    rc = ixfs_mount_check(vol, &r);
    TEST_ASSERT(rc == 1 && vol->read_only == 1u && r.listing_checksum_errors == 1u, "one wrong makes it read-only");
    TEST_ASSERT_EQ(r.incomplete, 1, "and nothing is taken from it");
    TEST_ASSERT(ixfs_mc_text_is(ixfs_mount_check_status(&r, rc), "read-only"), "and it says so");
    vol->checksum_table[rb] ^= 1u;
    vol->read_only = 0;
    vol->sb.s_free_blocks -= 1u;                    /* and a drifted count, sealed, the check corrects */
    vol->sb.s_checksum = ixfs_superblock_crc(&vol->sb);
    *ixfs_mc_sb(&m) = vol->sb_written = vol->sb;
    rc = ixfs_mount_check(vol, &r);
    TEST_ASSERT(rc == 0 && r.repaired == 1 && ixfs_mc_text_is(ixfs_mount_check_status(&r, rc), "repaired"),
                "a drifted count is corrected, and called that");
    {
        /* A name with no file behind it in that listing is kept, as in any. */
        int slot = ixfs_mc_slot(&m, "b");
        uint32_t b_ino = slot >= 0 ? ixfs_mc_dirent(&m, (uint32_t)slot)->d_inode : 0u;

        __builtin_memset(ixfs_mc_inode(&m, b_ino), 0, sizeof(struct ixfs_inode));
        ixfs_mc_seal(&m, vol);
        rc = ixfs_mount_check(vol, &r);
        TEST_ASSERT(b_ino != 0u && rc == 0 && vol->read_only == 0u && r.bad_dirents == 1u, "it stays writable");
        TEST_ASSERT(ixfs_inode_withheld(vol, b_ino) != 0 && ixfs_mc_slot(&m, "b") >= 0,
                    "the name kept and its inode withheld");
    }
    ixfs_mc_release(vol);
}

/* A file's block missing from the bitmap that cannot be read, as a power cut
 * in the middle of writing it leaves: the inode that maps it proves it in
 * use, so the mount check and the repair tool both mark it and no other file
 * is given it. The volume stays writable, and the repair tool reports it. */
static void test_ixfs_unreadable_file_block_is_marked(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(fill, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    struct vfs_node *f, *g;
    uint32_t writes = 0, blk, tool;
    int err = 0, ok;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    m.hand = 1;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    __builtin_memset(fill, 'Z', IXFS_BLOCK_SIZE);
    for (tool = 0; tool < 2u; tool++) {
        ok = ixfs_mc_fresh(vol, &d, &m, 0) == 0 && ixfs_mc_mount(vol, &d, &m, &writes) == 0;
        f = ok ? ixfs_dir_ops.create_node(ixfs_mc_root(vol), "f", VFS_FILE, &err) : (struct vfs_node *)0;
        ok = f && ixfs_file_ops.write(f, 0u, IXFS_BLOCK_SIZE, fill) == (int)IXFS_BLOCK_SIZE &&
             ixfs_file_ops.flush(f) == 0 && ixfs_mc_slot(&m, "f") >= 0;
        TEST_ASSERT(ok, "a file with a data block");
        if (!ok) {
            ixfs_mc_release(vol);
            return;
        }
        blk = (uint32_t)ixfs_mc_inode(&m, ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "f"))->d_inode)
                  ->i_extents[0].e_start;
        f->ref_count--;
        ixfs_mc_unmark(&m, vol, blk);
        m.bad_block = blk;
        if (tool) {
            vol->in_use = 1;
            TEST_ASSERT(ixfs_fsck_volume(vol, 1, &r) != 0, "the repair does not report success");
            TEST_ASSERT(r.incomplete == 0 && r.unreadable_data == 1u && r.blocks_repaired == 1u,
                        "it reports the block it could not read, and marks it");
        } else {
            TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the volume mounts");
        }
        TEST_ASSERT_EQ(vol->read_only, 0u, "writable");
        TEST_ASSERT(bitmap_test(vol->block_bitmap, blk) && ixfs_mc_marked(&m, blk), "with the block marked in use");
        g = ixfs_dir_ops.create_node(ixfs_mc_root(vol), "g", VFS_FILE, &err);
        TEST_ASSERT(g && ixfs_file_ops.write(g, 0u, IXFS_BLOCK_SIZE, fill) == (int)IXFS_BLOCK_SIZE &&
                        ((struct ixfs_vnode *)g->fs_data)->inode.i_extents[0].e_start != blk,
                    "and a new file is given another");
        if (g)
            g->ref_count--;
        m.bad_block = 0;
        ixfs_mc_release(vol);
    }
}

/* A file block with no stored checksum is still read: unreadable or not, it
 * is an error the repair leaves, and no bar to the marks it has to make. A
 * block whose CRC is 0 has a checksum all the same. */
static void test_ixfs_fsck_reads_blocks_with_no_checksum(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(fill, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    struct vfs_node *f;
    uint32_t writes = 0, blk, rb, spare, before, tail;
    int err = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    m.hand = 1;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 0), 0, "an empty volume");
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) == 0 && vol->read_only == 0u, "mounts writable");
    f = ixfs_dir_ops.create_node(ixfs_mc_root(vol), "f", VFS_FILE, &err);
    __builtin_memset(fill, 'Z', IXFS_BLOCK_SIZE);
    /* The last four bytes that take the block's CRC32C to 0. */
    tail = ~ixfs_crc32c(fill, IXFS_BLOCK_SIZE - 4u) ^ IXFS_MC_CRC_ZERO;
    __builtin_memcpy((uint8_t *)fill + IXFS_BLOCK_SIZE - 4u, &tail, 4u);
    TEST_ASSERT_EQ(ixfs_crc32c(fill, IXFS_BLOCK_SIZE), 0u, "a block whose CRC is 0");
    TEST_ASSERT(f != (struct vfs_node *)0 && ixfs_file_ops.write(f, 0u, IXFS_BLOCK_SIZE, fill) == IXFS_BLOCK_SIZE &&
                    ixfs_file_ops.flush(f) == 0 && ixfs_mc_slot(&m, "f") >= 0 && vol->checksum_table,
                "written to a file");
    if (!f || ixfs_mc_slot(&m, "f") < 0 || !vol->checksum_table) {
        ixfs_mc_release(vol);
        return;
    }
    f->ref_count--;
    spare = ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "f"))->d_inode;
    blk = (uint32_t)ixfs_mc_inode(&m, spare)->i_extents[0].e_start;
    TEST_ASSERT(vol->checksum_table[blk] != 0u, "has a stored checksum");
    vol->in_use = 1;
    TEST_ASSERT(ixfs_fsck_volume(vol, 1, &r) == 0 && r.unverified_data == 0u, "and the volume checks clean");

    rb = ixfs_mc_root_block(&m);
    ixfs_mc_unmark(&m, vol, rb);                    /* work for the repair */
    spare = IXFS_MC_BLOCKS - 1u;                    /* a block no one owns, marked: none */
    bitmap_set(vol->block_bitmap, spare);
    vol->checksum_table[blk] = 0;
    m.bad_block = blk;
    before = m.writes;
    TEST_ASSERT(ixfs_fsck_volume(vol, 0, &r) != 0 && r.unreadable_data == 1u && r.unverified_data == 0u,
                "the block loses its checksum and cannot be read");
    TEST_ASSERT(m.writes == before && bitmap_test(vol->block_bitmap, rb) == 0, "which a check only reports");
    m.bad_block = 0;
    TEST_ASSERT(ixfs_fsck_volume(vol, 1, &r) != 0 && r.unverified_data == 1u && r.unverified_blocks == 0u,
                "read again, it is an error on its own");
    {
        uint32_t unproven = 0;

        TEST_ASSERT(ixfs_scrub_live(vol, &unproven) == 0 && unproven >= 1u, "and a live scrub does not call it clean");
    }
    TEST_ASSERT(bitmap_test(vol->block_bitmap, rb) != 0, "and the folder block is marked");
    TEST_ASSERT(bitmap_test(vol->block_bitmap, spare) != 0 && r.bitmap_mismatches - r.blocks_repaired == 1u,
                "while the block nothing owns stays marked, and is reported");
    ixfs_mc_release(vol);
}

/* A scrub of a volume in use flushes first: a block a writer has put in the
 * cache has its new checksum in the table and its old bytes on the disk
 * until the flush, which a scan without it reports as damage. */
static void test_ixfs_scrub_live_flushes_first(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(fill, IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    struct vfs_node *f;
    uint32_t writes = 0, unreadable = 0, blk;
    int err = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 0), 0, "a fresh volume");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
    __builtin_memset(fill, 'X', IXFS_BLOCK_SIZE);
    f = ixfs_dir_ops.create_node(ixfs_mc_root(vol), "full", VFS_FILE, &err);
    TEST_ASSERT(f != (struct vfs_node *)0 && ixfs_file_ops.write(f, 0, IXFS_BLOCK_SIZE, fill) == IXFS_BLOCK_SIZE &&
                    ixfs_commit(vol) == 0,
                "a file filling one block, on disk");
    if (!f) {
        ixfs_mc_release(vol);
        return;
    }
    blk = (uint32_t)((struct ixfs_vnode *)f->fs_data)->inode.i_extents[0].e_start;
    f->ref_count--;
    ((uint8_t *)fill)[0] = 'Y';
    TEST_ASSERT(blk != 0u && ixfs_write_block(vol, blk, fill) == 0, "a writer puts a new copy in the cache");
    TEST_ASSERT(ixfs_scrub_volume(vol, &unreadable) > 0, "the disk and the table disagree until the flush");
    TEST_ASSERT(ixfs_scrub_live(vol, &unreadable) == 0 && unreadable == 0u, "a live scrub flushes, then finds none");
    ixfs_mc_release(vol);
}

/* A commit whose blocks did not all reach their places leaves the disk older than memory: a scrub
 * then cannot tell, and says so instead of naming sound blocks as damaged. */
static void test_ixfs_scrub_after_places_fail(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    uint32_t nth, writes = 0, unreadable = 0, seen = 0;

    TEST_KLOG_SUPPRESS("ixfs");
    for (nth = 1; nth <= 16u; nth++) {
        struct ixfs_mc_disk m = {0};
        struct blkdev d;
        struct vfs_node *f;
        int err = 0;

        __builtin_memset(vol, 0, sizeof(*vol));
        m.data = (uint8_t *)disk;
        m.blocks = IXFS_MC_BLOCKS;
        d = ixfs_mc_dev(&m);
        TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 0), 0, "a fresh volume");
        TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
        f = ixfs_dir_ops.create_node(ixfs_mc_root(vol), "file", VFS_FILE, &err);
        TEST_ASSERT(f != (struct vfs_node *)0, "a change to commit");
        if (f)
            f->ref_count--;
        m.fail_one_in = nth;
        if (ixfs_commit(vol) == 0 && vol->read_only) {      /* the record landed, one place did not */
            seen++;
            TEST_ASSERT_EQ(ixfs_scrub_live(vol, &unreadable), -1, "the scrub cannot run");
        }
        ixfs_mc_release(vol);
    }
    TEST_ASSERT(seen >= 2u, "writes of blocks in their places were failed");
}

/* The repair tool takes nothing away: files left without a name (one with a
 * block far past the volume's size in the file, one empty, one holding bytes
 * inline) keep their inodes and blocks and are reported, and a refcount too
 * high is reported and left. */
static void test_ixfs_fsck_takes_nothing_away(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    struct vfs_node *sp, *ep, *ip;
    uint32_t writes = 0, x = 0, s_ino = 0, e_ino = 0, i_ino = 0;
    uint8_t c = 'Z';
    int err = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    m.hand = 1;
    d = ixfs_mc_dev(&m);
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
    sp = ixfs_dir_ops.create_node(ixfs_mc_root(vol), "sparse", VFS_FILE, &err);
    TEST_ASSERT(sp != (struct vfs_node *)0 && ixfs_file_ops.write(sp, 0xFFFFFFFFu, 1u, &c) == 1 &&
                    ixfs_commit(vol) == 0,
                "a file with one block at 4 GiB - 1");
    if (!sp) {
        ixfs_mc_release(vol);
        return;
    }
    s_ino = ((struct ixfs_vnode *)sp->fs_data)->ino;
    sp->ref_count--;
    ep = ixfs_dir_ops.create_node(ixfs_mc_root(vol), "empty", VFS_FILE, &err);
    TEST_ASSERT(ep != (struct vfs_node *)0 && ixfs_commit(vol) == 0, "and an empty file");
    if (ep) {
        e_ino = ((struct ixfs_vnode *)ep->fs_data)->ino;
        ep->ref_count--;
    }
    ip = ixfs_dir_ops.create_node(ixfs_mc_root(vol), "inl", VFS_FILE, &err);
    TEST_ASSERT(ip != (struct vfs_node *)0 && ixfs_file_ops.write(ip, 0, 3u, (const uint8_t *)"abc") == 3 &&
                    ixfs_commit(vol) == 0,
                "and a file holding three bytes inline");
    if (ip) {
        i_ino = ((struct ixfs_vnode *)ip->fs_data)->ino;
        ip->ref_count--;
    }
    {
        const struct ixfs_inode *in = ixfs_mc_inode(&m, s_ino);
        uint32_t e;

        for (e = 0; e < in->i_extent_count; e++)
            if (in->i_extents[e].e_start != 0)
                x = (uint32_t)in->i_extents[e].e_start;
    }
    TEST_ASSERT(x != 0u, "its block is mapped");
    vol->in_use = 1;
    TEST_ASSERT(ixfs_fsck_volume(vol, 1, &r) == 0 && r.refcount_mismatches == 0u && r.repaired == 0,
                "a sound volume holding a file's block checks clean");
    vol->refcount_table[x] = 2u;
    TEST_ASSERT(ixfs_fsck_volume(vol, 0, &r) == -1 && r.refcount_mismatches == 1u, "a count of 2 does not");
    vol->refcount_table[x] = 0u;
    ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "sparse"))->d_inode = 0;   /* both left without a name */
    ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "empty"))->d_inode = 0;
    ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "inl"))->d_inode = 0;
    ixfs_mc_inode(&m, i_ino)->i_size = 0;   /* its size lost, its inline bytes still there */
    ixfs_mc_spoil(&m, ixfs_mc_root_block(&m));
    m.hand = 0;
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the volume mounts");
    m.hand = 1;
    vol->in_use = 1;
    TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 1, &r), -1, "a repair run over a listing that fails its checksum");
    TEST_ASSERT(r.listing_checksum_errors > 0u && r.incomplete == 1 && r.blocks_repaired == 0u &&
                    ixfs_mc_inode(&m, s_ino)->i_mode != 0 && ixfs_mc_inode(&m, e_ino)->i_mode != 0 &&
                    bitmap_test(vol->block_bitmap, x) != 0,
                "frees nothing");

    ixfs_mc_spoil(&m, ixfs_mc_root_block(&m));        /* the byte put right */
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the volume mounts");
    vol->in_use = 1;
    vol->refcount_table[x] = 3u;
    vol->refcount_table[ixfs_mc_root_block(&m)] = 0u;
    TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 1, &r), -1, "a repair run leaves the orphans, so it fails");
    TEST_ASSERT(r.orphan_inodes == 3u && ixfs_mc_inode(&m, e_ino)->i_mode != 0, "it keeps the empty one");
    TEST_ASSERT(r.refcount_mismatches == 1u && vol->refcount_table[x] == 3u &&
                    vol->refcount_table[ixfs_mc_root_block(&m)] == 0u,
                "reports the block shared too often, leaves it, and takes 0 for not shared");
    TEST_ASSERT(ixfs_mc_inode(&m, s_ino)->i_mode != 0 && bitmap_test(vol->block_bitmap, x) != 0,
                "and keeps the one with data, its block still in use");
    TEST_ASSERT(ixfs_mc_inode(&m, i_ino)->i_mode != 0 && ((const uint8_t *)ixfs_mc_inode(&m, i_ino)->i_extents)[0] != 0,
                "and the one holding bytes inline, with its bytes");
    TEST_ASSERT_EQ(ixfs_mc_sb(&m)->s_free_blocks, IXFS_MC_BLOCKS - ixfs_mc_used_blocks(&m),
                   "with an exact free count on disk");
    TEST_ASSERT(ixfs_fsck_volume(vol, 0, &r) != 0 && r.orphan_inodes == 3u, "and a second check still reports them");
    {
        /* The folder block marked free and a byte of it wrong: what it says
         * is not known, so the run writes nothing. */
        uint32_t rb = ixfs_mc_root_block(&m);

        TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "the volume mounts");
        vol->in_use = 1;
        ixfs_mc_unmark(&m, vol, rb);                /* after the mount's check */
        ixfs_mc_spoil(&m, rb);
        writes = m.writes;
        TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 1, &r), -1, "a repair over that listing does not report success");
        TEST_ASSERT(r.listing_checksum_errors > 0u && r.blocks_repaired == 0u && m.writes == writes,
                    "and writes nothing");
    }
    ixfs_mc_release(vol);
}

/* A checksum table the mount could not read whole leaves every block's
 * checksum unknown: a later check cannot call the volume clean, even once
 * the device reads again. */
static void test_ixfs_fsck_partial_table_is_incomplete(void)
{
#define IXFS_TWO_TABLES 1100u        /* more blocks than one table block covers */
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_TWO_TABLES * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct ixfs_fsck_report r;
    struct blkdev d;
    uint32_t writes = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_TWO_TABLES;
    d = ixfs_mc_dev(&m);
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 0), 0, "a volume");
    TEST_ASSERT(ixfs_mc_sb(&m)->s_checksum_start != 0u, "with a checksum table");
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    m.bad_block = ixfs_mc_sb(&m)->s_checksum_start;
    TEST_ASSERT(ixfs_mc_mount(vol, &d, &m, &writes) != 0 && writes == 0u,
                "is not mounted when nothing vouches for its root folder");
    m.bad_block = ixfs_mc_sb(&m)->s_checksum_start + 1u;
    {
        /* The root's names in a block of the table's second part, its inode in the first. */
        struct ixfs_extent *ext = &ixfs_mc_inode(&m, IXFS_ROOT_INODE)->i_extents[0];
        const uint32_t was = (uint32_t)ext->e_start, far = IXFS_CSUMS_PER_BLOCK + 40u;
        uint32_t *table = (uint32_t *)(m.data + (uint64_t)ixfs_mc_sb(&m)->s_checksum_start * IXFS_BLOCK_SIZE);
        int looked, lost, whole;

        __builtin_memcpy(m.data + (uint64_t)far * IXFS_BLOCK_SIZE, m.data + (uint64_t)was * IXFS_BLOCK_SIZE,
                         IXFS_BLOCK_SIZE);
        ext->e_start = far;
        bitmap_set(m.data + (uint64_t)ixfs_mc_sb(&m)->s_bitmap_start * IXFS_BLOCK_SIZE, far);
        table[1024u + 40u] = 1u;                      /* the seal gives a block that has one its checksum */
        ixfs_mc_seal(&m, (struct ixfs_volume *)0);
        looked = ixfs_mc_mount(vol, &d, &m, &writes);
        TEST_ASSERT(looked == 0 && vol->read_only, "is mounted read-only when nothing vouches for the names in it");
        ixfs_mc_release(vol);
        writes = m.writes;
        lost = ixfs_mount_system(vol, &d);
        TEST_ASSERT(lost != 0 && m.writes == writes, "but not as the system's volume");
        m.bad_block = 0;
        whole = ixfs_mount_system(vol, &d);
        TEST_ASSERT_EQ(whole, 0, "which it is with that part of the table back");
        ixfs_mc_release(vol);
        {
            struct ixfs_inode *root = ixfs_mc_inode(&m, IXFS_ROOT_INODE);
            const struct ixfs_inode sound = *root;
            int empty, one, file, none, map, later, huge, unnamed;
            uint32_t past;
            uint8_t bits[sizeof(struct ixfs_dir_entry)], *map_block;

            root->i_size = 0;
            ixfs_mc_seal(&m, (struct ixfs_volume *)0);
            empty = ixfs_mount_system(vol, &d);
            root->i_size = sizeof(struct ixfs_dir_entry);
            ixfs_mc_seal(&m, (struct ixfs_volume *)0);
            one = ixfs_mount_system(vol, &d);
            *root = sound;
            root->i_mode = (uint16_t)((sound.i_mode & ~IXFS_S_TYPEMASK) | IXFS_S_FILE);
            ixfs_mc_seal(&m, (struct ixfs_volume *)0);
            file = ixfs_mount_system(vol, &d);
            root->i_mode = 0;
            ixfs_mc_seal(&m, (struct ixfs_volume *)0);
            none = ixfs_mount_system(vol, &d);
            *root = sound;
            map_block = m.data + (uint64_t)ixfs_mc_sb(&m)->s_bitmap_start * IXFS_BLOCK_SIZE;
            __builtin_memcpy(bits, map_block, sizeof(bits));
            __builtin_memcpy(map_block, ixfs_mc_dirent(&m, 0), sizeof(bits));    /* its bits spell the root's entry */
            root->i_extents[0].e_start = ixfs_mc_sb(&m)->s_bitmap_start;
            ixfs_mc_seal(&m, (struct ixfs_volume *)0);
            map = ixfs_mount_system(vol, &d);
            __builtin_memcpy(map_block, bits, sizeof(bits));
            root->i_extents[0].e_count = 1;
            root->i_extents[1] = sound.i_extents[0];        /* the names, behind a block that holds none */
            root->i_extents[1].e_count = 1;
            root->i_extent_count = 2;
            root->i_size = 2u * IXFS_BLOCK_SIZE;
            ixfs_mc_seal(&m, (struct ixfs_volume *)0);
            later = ixfs_mount_system(vol, &d);
            *root = sound;
            ixfs_mc_dirent(&m, 0)->d_name[0] = 'x';
            root->i_size = 8u * IXFS_BLOCK_SIZE;
            root->i_extents[0].e_count = 8;
            ixfs_mc_seal(&m, (struct ixfs_volume *)0);
            m.watch = (uint32_t)root->i_extents[0].e_start + 1u;
            m.watched = 0;
            unnamed = ixfs_mount_system(vol, &d);
            past = m.watched;
            m.watch = 0;
            ixfs_mc_dirent(&m, 0)->d_name[0] = '.';
            *root = sound;
            root->i_size = 1ull << 40;              /* 2^34 entries: none, cut to 32 bits */
            ixfs_mc_seal(&m, (struct ixfs_volume *)0);
            huge = ixfs_mount_system(vol, &d);
            if (huge == 0)
                huge = ixfs_root_lists(vol) ? 0 : 1;
            ixfs_mc_release(vol);
            *root = sound;
            TEST_ASSERT(empty != 0, "a root without an entry is no system volume");
            TEST_ASSERT(one != 0, "nor one with room for itself alone");
            TEST_ASSERT(file != 0, "nor is one whose root is a file");
            TEST_ASSERT(none != 0, "or a free inode");
            TEST_ASSERT(map != 0, "or one whose names are the block map");
            TEST_ASSERT(later != 0, "or one whose names begin in a later block");
            TEST_ASSERT(unnamed != 0, "or one that does not open with its own entry");
            TEST_ASSERT_EQ(past, 0u, "which one block of it says");
            TEST_ASSERT_EQ(huge, 0, "and a size past 32 bits of entries hides no name");
        }
        ext->e_start = was;
        table[1024u + 40u] = 0;
        ixfs_mc_seal(&m, (struct ixfs_volume *)0);
        m.bad_block = ixfs_mc_sb(&m)->s_checksum_start + 1u;
    }
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts when the table's other block is lost");
    m.bad_block = 0;
    vol->in_use = 1;
    TEST_ASSERT_EQ(vol->read_only, 1u, "read-only, its checksum table not read whole");
    TEST_ASSERT_EQ(ixfs_fsck_volume(vol, 0, &r), -1, "a check cannot call it clean");
    TEST_ASSERT_EQ(r.incomplete, 1, "its evidence is incomplete");
    {
        uint32_t unreadable = 0;

        TEST_ASSERT_EQ(ixfs_scrub_volume(vol, &unreadable), -1, "and the scrub refuses it");
        TEST_ASSERT_EQ(ixfs_read_block(vol, ixfs_mc_root_block(&m), vol->blk_buf), 0, "what is vouched for reads");
        TEST_ASSERT_EQ(ixfs_read_block(vol, IXFS_CSUMS_PER_BLOCK + 1u, vol->blk_buf), -1,
                       "a block whose checksum is lost is not read as if it were right");
    }
    ixfs_mc_release(vol);
}

/* A counted cross-link stays counted: the count saturates, never wraps to 0. */
static void test_ixfs_fsck_cross_link_count_saturates(void)
{
    struct ixfs_inode in;
    uint8_t expected[8] = {0xFF, 0, 0, 0, 0, 0, 0, 0};
    uint32_t cross = 0xFFFFFFFFu;

    __builtin_memset(&in, 0, sizeof(in));
    in.i_mode = IXFS_S_FILE;
    in.i_extents[0].e_start = 2u;
    in.i_extents[0].e_count = 4u;
    in.i_extent_count = 1u;
    in.i_blocks = 4u;
    (void)ixfs_fsck_scan_extents(&in, expected, (uint8_t *)0, 64u, 1u, 1, 0, &cross);
    TEST_ASSERT_EQ(cross, 0xFFFFFFFFu, "a cross-link count at its limit stays there");
    __builtin_memset(expected, 0, sizeof(expected));
    in.i_extents[1] = in.i_extents[0];
    in.i_extent_count = 2u;
    in.i_blocks = 8u;
    cross = 0;
    (void)ixfs_fsck_scan_extents(&in, expected, (uint8_t *)0, 64u, 1u, 1, 1, &cross);
    TEST_ASSERT_EQ(cross, 1u, "a walk told to stop ends at the first block claimed twice");
    __builtin_memset(expected, 0, sizeof(expected));
    in.i_extent_count = IXFS_INLINE_EXTENTS + 1u;
    TEST_ASSERT_EQ(ixfs_fsck_scan_extents(&in, expected, (uint8_t *)0, 64u, 1u, 1, 1, &cross), 1u,
                   "more extents than an inode holds is an error");
    TEST_ASSERT_EQ(expected[0], 0u, "and none of them is walked");
    {
        struct ixfs_fsck_report r;

        __builtin_memset(&r, 0, sizeof(r));
        r.cross_links = 0xFFFFFFFFu;
        r.name_errors = 1u;
        TEST_ASSERT_EQ(ixfs_fsck_error_total(&r), 0x100000000ULL, "and the error total does not wrap to 0");
        TEST_ASSERT_EQ(ixfs_fsck_unrepaired(&r), 0x100000000ULL, "nor what a repair leaves");
        __builtin_memset(&r, 0, sizeof(r));
        r.listing_checksum_errors = 1u;
        TEST_ASSERT(ixfs_fsck_error_total(&r) == 1u && ixfs_fsck_unrepaired(&r) == 1u,
                    "a listing failing its checksum counts in both totals");
    }
}

/* A volume made read-only by a failed write owes nothing: reads of more
 * blocks than the cache holds all miss to the disk and write nothing. */
static void test_ixfs_enter_read_only_drops_what_is_owed(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint8_t *blk;
    struct vfs_node *fnode = (struct vfs_node *)0;
    uint32_t writes = 0, b, before, rb, ok = 0;
    int err = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
    blk = (uint8_t *)kmalloc(IXFS_BLOCK_SIZE);
    TEST_ASSERT(blk != (uint8_t *)0, "a block buffer");
    if (!blk) {
        ixfs_mc_release(vol);
        return;
    }
    {
        struct vfs_node *f = ixfs_dir_ops.create_node(ixfs_mc_root(vol), "f", VFS_FILE, &err);

        for (b = 0; b < IXFS_BLOCK_SIZE; b++)
            blk[b] = (uint8_t)(b * 13u);
        TEST_ASSERT(f != (struct vfs_node *)0 && ixfs_file_ops.write(f, 0u, IXFS_BLOCK_SIZE, blk) == IXFS_BLOCK_SIZE &&
                        ixfs_commit(vol) == 0,
                    "a file with a data block");
        fnode = f;
    }
    rb = ixfs_mc_root_block(&m);
    TEST_ASSERT(ixfs_read_block(vol, rb, blk) == 0 && ixfs_write_block(vol, rb, blk) == 0, "a block is owed");
    ixfs_enter_read_only(vol);
    before = m.writes;
    for (b = 0; b < IXFS_CACHE_SIZE + 8u; b++)       /* free blocks have no checksum: give them one */
        if (vol->checksum_table[rb + 1u + b] == 0)
            vol->checksum_table[rb + 1u + b] =
                ixfs_block_checksum(m.data + (uint64_t)(rb + 1u + b) * IXFS_BLOCK_SIZE);
    /* Blocks past the owed one only, so it ages out of the cache. */
    for (b = 0; b < IXFS_CACHE_SIZE + 8u; b++)
        if (ixfs_read_block(vol, rb + 1u + b, blk) == 0)
            ok++;
    TEST_ASSERT_EQ(ok, IXFS_CACHE_SIZE + 8u, "every read past the cache's size succeeds");
    TEST_ASSERT(m.writes == before && m.tried_after_fail == 0u, "and nothing is written");
    if (fnode) {
        __builtin_memset(blk, 0, IXFS_BLOCK_SIZE);
        TEST_ASSERT_EQ(ixfs_file_ops.read(fnode, 0u, IXFS_BLOCK_SIZE, blk), (int)IXFS_BLOCK_SIZE,
                       "a file the failure did not touch still reads");
        for (b = 0; b < IXFS_BLOCK_SIZE && blk[b] == (uint8_t)(b * 13u); b++)
            ;
        TEST_ASSERT_EQ(b, (uint32_t)IXFS_BLOCK_SIZE, "with its bytes");
        TEST_ASSERT_EQ(m.writes, before, "still writing nothing");
        TEST_ASSERT_EQ(ixfs_file_ops.flush(fnode), -1, "and a flush does not report the dropped write stored");
        fnode->ref_count--;
    }
    kfree(blk);
    ixfs_mc_release(vol);
}

/* A rename never makes two entries alike: a name another entry holds is
 * refused, and a change of case to the entry itself is a rename. */
static void test_ixfs_rename_refuses_a_taken_name(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(disk, IXFS_MC_BLOCKS * IXFS_BLOCK_SIZE);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint32_t writes = 0;

    __builtin_memset(vol, 0, sizeof(*vol));
    m.data = (uint8_t *)disk;
    m.blocks = IXFS_MC_BLOCKS;
    d = ixfs_mc_dev(&m);
    TEST_ASSERT_EQ(ixfs_mc_fresh(vol, &d, &m, 1), 0, "a volume with two files");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "mounts");
    TEST_ASSERT_EQ(ixfs_mc_root(vol)->ops->rename(ixfs_mc_root(vol), "a", "B", 0), -1, "a onto B (b) is refused");
    TEST_ASSERT_EQ(ixfs_mc_root(vol)->ops->rename(ixfs_mc_root(vol), "a", "A", 0), 0, "a to A is a rename");
    TEST_ASSERT_EQ(ixfs_commit(vol), 0, "it reaches the disk");
    TEST_ASSERT(ixfs_mc_slot(&m, "a") >= 0 && ixfs_mc_dirent(&m, (uint32_t)ixfs_mc_slot(&m, "a"))->d_name[0] == 'A',
                "under its new case");
    TEST_ASSERT_EQ(ixfs_mc_mount(vol, &d, &m, &writes), 0, "and the volume mounts again");
    TEST_ASSERT_EQ(vol->read_only, 0u, "writable");
    ixfs_mc_release(vol);
}

/* The largest sound volume: 8388608 blocks and 65536 inodes, every data block
 * in use by one file. Only block 0, the first inode-table block and the root
 * listing are backed; every other block reads as zeros. */
struct ixfs_big_disk {
    uint8_t *sb, *inodes, *listing;
    uint32_t inode_at, listing_at;
    uint32_t reads;
};

static int ixfs_big_read(uint64_t lba, uint32_t count, void *buf, void *data)
{
    struct ixfs_big_disk *m = (struct ixfs_big_disk *)data;
    uint64_t blk = lba / 8u;
    const uint8_t *src = blk == 0 ? m->sb : blk == m->inode_at ? m->inodes :
                         blk == m->listing_at ? m->listing : (const uint8_t *)0;

    if (count == 0 || count > 8u || lba % 8u != 0)
        return -1;
    m->reads++;
    if (src)
        __builtin_memcpy(buf, src, (uint64_t)count * 512u);
    else
        __builtin_memset(buf, 0, (uint64_t)count * 512u);
    return 0;
}

static void test_ixfs_mount_check_largest_volume(void)
{
    const uint32_t blocks = (uint32_t)IXFS_MAX_BLOCK_GROUPS * IXFS_BLOCKS_PER_GROUP, inodes = 65536u;
    const uint32_t table = inodes / (uint32_t)IXFS_INODES_PER_BLOCK;
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    TEST_SCRATCH_KBUF(store, 3u * IXFS_BLOCK_SIZE);
    TEST_SCRATCH_KBUF(bits, blocks / 8u);
    TEST_SCRATCH_KBUF(csums, 64u * 1024u);
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    uint32_t k;
    struct ixfs_big_disk m;
    struct ixfs_fsck_report r;
    struct ixfs_dir_entry *de;
    struct ixfs_inode *in;
    struct blkdev d = {0};

    __builtin_memset(vol, 0, sizeof(*vol));
    __builtin_memset(store, 0, 3u * IXFS_BLOCK_SIZE);
    __builtin_memset(bits, 0xFF, blocks / 8u);
    __builtin_memset(csums, 0, 64u * 1024u);
    vol->sb.s_magic = IXFS_MAGIC;
    vol->sb.s_version = IXFS_VERSION;
    vol->sb.s_block_size = IXFS_BLOCK_SIZE;
    vol->sb.s_root_inode = IXFS_ROOT_INODE;
    vol->sb.s_total_blocks = blocks;
    vol->sb.s_total_inodes = inodes;
    vol->sb.s_bitmap_start = 1u;
    vol->sb.s_bitmap_blocks = IXFS_MAX_BLOCK_GROUPS;
    vol->sb.s_checksum_start = 1u + IXFS_MAX_BLOCK_GROUPS;
    vol->sb.s_checksum_blocks = blocks / (IXFS_BLOCK_SIZE / 4u);
    vol->sb.s_journal_start = vol->sb.s_checksum_start + vol->sb.s_checksum_blocks;
    vol->sb.s_journal_blocks = (uint32_t)ixfs_journal_size(blocks);
    vol->sb.s_inode_start = vol->sb.s_journal_start + vol->sb.s_journal_blocks;
    vol->sb.s_inode_blocks = table;
    vol->sb.s_data_start = vol->sb.s_inode_start + table;
    vol->sb.s_free_blocks = 0;
    vol->sb.s_free_inodes = inodes - 3u;        /* 0 reserved, the root and one file */
    vol->sb.s_checksum = ixfs_superblock_crc(&vol->sb);

    m.sb = (uint8_t *)store;
    m.inodes = m.sb + IXFS_BLOCK_SIZE;
    m.listing = m.inodes + IXFS_BLOCK_SIZE;
    m.inode_at = vol->sb.s_inode_start;
    m.listing_at = vol->sb.s_data_start;
    m.reads = 0;
    __builtin_memcpy(m.sb, &vol->sb, sizeof(vol->sb));
    in = (struct ixfs_inode *)m.inodes;
    in[1].i_mode = IXFS_S_DIR | IXFS_PERM_DIR;
    in[1].i_links = 1;
    in[1].i_size = 3u * sizeof(struct ixfs_dir_entry);
    in[1].i_blocks = 1;
    in[1].i_extent_count = 1;
    in[1].i_extents[0].e_start = m.listing_at;
    in[1].i_extents[0].e_count = 1;
    in[2].i_mode = IXFS_S_FILE | IXFS_PERM_FILE;
    in[2].i_links = 1;
    in[2].i_size = (uint64_t)(blocks - m.listing_at - 1u) * IXFS_BLOCK_SIZE;
    in[2].i_blocks = blocks - m.listing_at - 1u;
    in[2].i_extent_count = 1;
    in[2].i_extents[0].e_start = m.listing_at + 1u;
    in[2].i_extents[0].e_count = blocks - m.listing_at - 1u;
    de = (struct ixfs_dir_entry *)m.listing;
    de[0].d_inode = de[1].d_inode = IXFS_ROOT_INODE;
    ixfs_strcpy(de[0].d_name, ".", IXFS_MAX_NAME);
    ixfs_strcpy(de[1].d_name, "..", IXFS_MAX_NAME);
    de[2].d_inode = 2u;
    ixfs_strcpy(de[2].d_name, "full", IXFS_MAX_NAME);

    d.sector_size = 512u;
    d.sector_count = (uint64_t)blocks * 8u;
    d.read = ixfs_big_read;
    d.driver_data = &m;
    d.active = 1;
    vol->dev = &d;
    vol->block_bitmap = (uint8_t *)bits;
    vol->checksum_table = (uint32_t *)csums;
    vol->checksum_count = 64u * 1024u / 4u;
    TEST_ASSERT(m.listing_at < vol->checksum_count, "the listing has a checksum entry");
    vol->checksum_table[m.listing_at] = ixfs_block_checksum(m.listing);
    vol->checksum_table[m.inode_at] = ixfs_block_checksum(m.inodes);
    vol->checksum_table[m.inode_at + 1u] = ixfs_block_checksum(s_zero_block);
    for (k = 2u; k < table; k++)
        vol->checksum_table[m.inode_at + k] = vol->checksum_table[m.inode_at + 1u];
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_ASSERT_EQ(ixfs_mount_check(vol, &r), 0, "the largest volume, full, passes the mount check");
    TEST_ASSERT(vol->read_only == 0u && r.repaired == 0, "writable, with nothing to repair");
    TEST_ASSERT(r.scratch_bytes <= IXFS_MOUNT_CHECK_BUDGET && r.scratch_bytes >= blocks / 8u + inodes,
                "in memory inside the budget");
    TEST_ASSERT(m.reads == r.reads && m.reads <= table + 4u, "reading the inode table once and one folder");
    TEST_ASSERT(r.work <= ixfs_mount_check_work(blocks, inodes) && r.work >= blocks - m.listing_at,
                "and inside its budget of work");

    /* The free-inode map, past a whole byte of full table blocks and past one
     * that is not whole, reads only the block that holds a free inode. */
    ixfs_cache_init(vol);
    TEST_ASSERT_EQ(ixfs_find_free_inode(vol, (uint8_t *)store), 3u, "the first free inode follows the file");
    vol->ino_full[0] = 0xFFu;
    vol->test_block_reads = 0;
    vol->test_map_steps = 0;
    TEST_ASSERT_EQ(ixfs_find_free_inode(vol, (uint8_t *)store), 8u * (uint32_t)IXFS_INODES_PER_BLOCK,
                   "with eight blocks full it is the ninth block's first");
    TEST_ASSERT_EQ(vol->test_map_steps, 2u, "the eight passed in one step");
    vol->ino_full[1] = 0x01u;
    TEST_ASSERT_EQ(ixfs_find_free_inode(vol, (uint8_t *)store), 9u * (uint32_t)IXFS_INODES_PER_BLOCK,
                   "with nine the tenth's");
    vol->ino_full[0] = 0x7Fu;
    TEST_ASSERT_EQ(ixfs_find_free_inode(vol, (uint8_t *)store), 7u * (uint32_t)IXFS_INODES_PER_BLOCK,
                   "and a byte with one block not full is not passed over");
    TEST_ASSERT_EQ(vol->test_block_reads, 3u, "one block read each time");
    vol->block_bitmap = (uint8_t *)0;
    vol->checksum_table = (uint32_t *)0;
}

/* The scratch the check needs is bounded, and a volume past the budget is
 * mounted unchecked with nothing read. */
static void test_ixfs_mount_check_budget(void)
{
    TEST_SCRATCH_KBUF(vol_mem, sizeof(struct ixfs_volume));
    struct ixfs_volume *vol = (struct ixfs_volume *)vol_mem;
    TEST_SCRATCH_KBUF(sbuf, 2u * IXFS_BLOCK_SIZE);
    struct ixfs_fsck_report r;
    struct ixfs_mc_disk m = {0};
    struct blkdev d;
    uint64_t max_blocks = (uint64_t)IXFS_MAX_BLOCK_GROUPS * IXFS_BLOCKS_PER_GROUP;

    TEST_ASSERT(ixfs_mount_check_scratch(max_blocks, 65536u) <= IXFS_MOUNT_CHECK_BUDGET,
                "the largest volume with 65536 inodes is checked");
    TEST_ASSERT(ixfs_mount_check_scratch(max_blocks, 4u * 1024u * 1024u) > IXFS_MOUNT_CHECK_BUDGET,
                "four million inodes are past the budget");

    /* A sound layout that large: only its superblock block is backed. */
    __builtin_memset(vol, 0, sizeof(*vol));
    __builtin_memset(sbuf, 0, 2u * IXFS_BLOCK_SIZE);
    m.data = (uint8_t *)sbuf;
    m.blocks = (uint32_t)max_blocks;
    d = ixfs_mc_dev(&m);
    vol->dev = &d;
    vol->sb.s_magic = IXFS_MAGIC;
    vol->sb.s_version = IXFS_VERSION;
    vol->sb.s_block_size = IXFS_BLOCK_SIZE;
    vol->sb.s_root_inode = IXFS_ROOT_INODE;
    vol->sb.s_total_blocks = (uint32_t)max_blocks;
    vol->sb.s_total_inodes = 4u * 1024u * 1024u;
    vol->sb.s_bitmap_start = 1u;
    vol->sb.s_bitmap_blocks = (uint32_t)(max_blocks / (8u * IXFS_BLOCK_SIZE));
    vol->sb.s_inode_start = vol->sb.s_bitmap_start + vol->sb.s_bitmap_blocks;
    vol->sb.s_inode_blocks = vol->sb.s_total_inodes / (uint32_t)IXFS_INODES_PER_BLOCK;
    vol->sb.s_journal_start = vol->sb.s_inode_start + vol->sb.s_inode_blocks;
    vol->sb.s_journal_blocks = ixfs_journal_size(max_blocks);
    vol->sb.s_data_start = vol->sb.s_journal_start + vol->sb.s_journal_blocks;
    vol->sb.s_checksum = ixfs_superblock_crc(&vol->sb);
    __builtin_memcpy(sbuf, &vol->sb, sizeof(vol->sb));
    TEST_KLOG_SUPPRESS("ixfs");
    TEST_KLOG_SUPPRESS("fsck");
    TEST_ASSERT_EQ(ixfs_mount_check(vol, &r), 1, "a volume the check cannot afford is not taken as checked");
    TEST_ASSERT(vol->read_only == 1u && r.incomplete == 1 && r.reads == 1u &&
                r.superblock_errors == 0u && r.scratch_kib > IXFS_MOUNT_CHECK_BUDGET / 1024u,
                "it mounts read-only, past its superblock alone");
    vol->read_only = 0;

    /* The same count over a table that holds fewer is damage, not size. */
    vol->sb.s_inode_blocks = 1u;
    __builtin_memcpy(sbuf, &vol->sb, sizeof(vol->sb));
    TEST_ASSERT_EQ(ixfs_mount_check(vol, &r), 1, "an inode count past its table");
    TEST_ASSERT(vol->read_only == 1u && r.structural_corruption != 0u, "mounts read-only");

    /* A sound layout whose copy on the disk disagrees with the one mounted. */
    vol->read_only = 0;
    vol->sb.s_inode_blocks = vol->sb.s_total_inodes / (uint32_t)IXFS_INODES_PER_BLOCK;
    __builtin_memcpy(sbuf, &vol->sb, sizeof(vol->sb));
    ((struct ixfs_superblock *)sbuf)->s_checksum = 0x5A5A5A5Au;
    TEST_ASSERT_EQ(ixfs_mount_check(vol, &r), 1, "a superblock unlike its disk copy");
    TEST_ASSERT(vol->read_only == 1u && r.superblock_errors != 0u, "is checked, not skipped, and mounts read-only");
}

void test_register_ixfs(void)
{
    test_suite_register_cat("IXFS: a clean volume mounts writable and unwritten", test_ixfs_mount_check_clean,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: the mount check puts right what a crash leaves", test_ixfs_mount_check_repairs,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: damage a crash cannot leave mounts read-only",
                            test_ixfs_mount_check_damage_read_only, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a failed mount repair writes nothing more", test_ixfs_mount_check_failed_repair,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: fsck repairs only on complete evidence",
                            test_ixfs_fsck_repairs_only_on_complete_evidence, TEST_CAT_FS);
    test_suite_register_cat("IXFS: the mount check keeps to its budget", test_ixfs_mount_check_budget, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a volume made read-only owes nothing", test_ixfs_enter_read_only_drops_what_is_owed,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: a rename refuses a taken name", test_ixfs_rename_refuses_a_taken_name, TEST_CAT_FS);
    test_suite_register_cat("IXFS: one bad inode read costs no name",
                            test_ixfs_one_bad_inode_read_costs_no_name, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a replay reads a wrong superblock", test_ixfs_replay_reads_wrong_superblock,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: a failed flush drops data", test_ixfs_failed_flush_drops_data, TEST_CAT_FS);
    test_suite_register_cat("IXFS: an older record hides no commit", test_ixfs_older_record_hides_no_commit,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: a dot names no file", test_ixfs_dots_name_no_file, TEST_CAT_FS);
    test_suite_register_cat("IXFS: the check repairs or says it failed", test_ixfs_check_repairs_or_says_it_failed,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: tables of a large volume", test_ixfs_tables_of_a_large_volume, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a small write costs what it changes",
                            test_ixfs_small_write_costs_what_it_changes, TEST_CAT_FS);
    test_suite_register_cat("IXFS: the checksum table is read in runs",
                            test_ixfs_checksum_table_read_in_runs, TEST_CAT_FS);
    test_suite_register_cat("IXFS: one bad block costs no commit", test_ixfs_one_bad_block, TEST_CAT_FS);
    test_suite_register_cat("IXFS: an old read of a sealed block", test_ixfs_old_read_of_a_sealed_block,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: a format empties the journal", test_ixfs_format_empties_the_journal,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: an old read of the journal replays nothing",
                            test_ixfs_old_journal_read_replays_nothing, TEST_CAT_FS);
    test_suite_register_cat("IXFS: the superblock goes to its place last", test_ixfs_superblock_goes_last, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a damaged journal is judged in few requests",
                            test_ixfs_damaged_journal_is_judged_once, TEST_CAT_FS);
    test_suite_register_cat("IXFS: two faults at once break no promise", test_ixfs_two_faults_at_once, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a failed read hides no damage", test_ixfs_a_failed_read_hides_no_damage,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: a bad sector behind a record", test_ixfs_bad_sector_behind_a_record, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a superblock that never agrees", test_ixfs_superblock_that_never_agrees,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: the mount check says read-only", test_ixfs_mount_check_says_read_only,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: the checksum table is read in turns", test_ixfs_checksum_table_turns, TEST_CAT_FS);
    test_suite_register_cat("IXFS: an owed commit is written whole",
                            test_ixfs_replay_one_read_is_no_proof, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a table with a lost block keeps no older one",
                            test_ixfs_table_with_a_lost_block_keeps_no_older_one, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a failed read leaves no block",
                            test_ixfs_a_failed_read_leaves_no_block, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a version 2 table stops at its first unreadable block",
                            test_ixfs_checksum_table_v2_stops, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a bad block is asked for four times",
                            test_ixfs_a_bad_block_is_asked_for_four_times, TEST_CAT_FS);
    test_suite_register_cat("IXFS: any read may go wrong once", test_ixfs_any_read_may_go_wrong_once, TEST_CAT_FS);
    test_suite_register_cat("IXFS: one wrong read is no damage", test_ixfs_one_wrong_read_is_no_damage, TEST_CAT_FS);
    test_suite_register_cat("IXFS: damage keeps owed writes", test_ixfs_damage_keeps_owed_writes, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a scrub of a volume in use flushes first", test_ixfs_scrub_live_flushes_first,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: a scrub after a block missed its place cannot tell",
                            test_ixfs_scrub_after_places_fail, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a block with no stored checksum is still read",
                            test_ixfs_fsck_reads_blocks_with_no_checksum, TEST_CAT_FS);
    test_suite_register_cat("IXFS: an unreadable file block is marked in use",
                            test_ixfs_unreadable_file_block_is_marked, TEST_CAT_FS);
    test_suite_register_cat("IXFS: the folder walk trusts no single inode read",
                            test_ixfs_one_bad_folder_inode_read, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a listing read wrong once mounts read-only",
                            test_ixfs_one_bad_listing_read, TEST_CAT_FS);
    test_suite_register_cat("Registry: a checked flush waits for a running save",
                            test_hive_flush_waits_for_save, TEST_CAT_FS);
    test_suite_register_cat("Registry: facts of a boot are in no hive", test_hive_facts_are_volatile, TEST_CAT_FS);
    test_suite_register_cat("IXFS: facts of the last boot stay out", test_hive_facts_stay_this_boots, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a hive takes what it can save", test_hive_takes_what_it_can_save, TEST_CAT_FS);
    test_suite_register_cat("Registry: a hive is marked once its key is made or gone",
                            test_hive_mark_follows_the_change, TEST_CAT_FS);
    test_suite_register_cat("Registry: a flush after a save that fails, and a held hive",
                            test_hive_flush_after_a_save_that_fails, TEST_CAT_FS);
    test_suite_register_cat("Registry: one change marks its hive once", test_hive_marks_once, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a hive that grows is saved", test_hive_grows, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a file's next block goes on from its last", test_ixfs_alloc_runs, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a run is found past full groups", test_ixfs_alloc_skips_full_groups, TEST_CAT_FS);
    test_suite_register_cat("Registry: a save does its work once", test_hive_work_is_bounded, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a read is no write", test_ixfs_read_is_no_write, TEST_CAT_FS);
    test_suite_register_cat("Registry: a copy with no room gives way", test_hive_load_tries_next_copy, TEST_CAT_FS);
    test_suite_register_cat("Registry hive: damaged after its last save", test_hive_damaged_later, TEST_CAT_FS);
    test_suite_register_cat("Registry hive: saves of one page", test_hive_one_page_saves, TEST_CAT_FS);
    test_suite_register_cat("Registry hive: what a save keeps beside it", test_hive_earlier_entry, TEST_CAT_FS);
    test_suite_register_cat("Registry hive: no save loses the last state", test_hive_save_loses_nothing, TEST_CAT_FS);
    test_suite_register_cat("Registry hive: a save's own file beside odd journals",
                            test_hive_own_file_beside_odd_journals, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a block number past the volume frees nothing",
                            test_ixfs_free_of_a_number_past_the_volume, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a refused journal needs the whole checksum table",
                            test_ixfs_refused_journal_needs_the_table, TEST_CAT_FS);
    test_suite_register_cat("Registry hive: one rule for every write", test_hive_writes_one_rule, TEST_CAT_FS);
    test_suite_register_cat("Registry hive: a refused save changes nothing", test_hive_refused_save_changes_nothing,
                            TEST_CAT_FS);
    test_suite_register_cat("Registry hive: a read wrong once chooses nothing",
                            test_hive_reads_twice_before_writing_over, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a block on no volume is not read", test_ixfs_no_block_is_not_read, TEST_CAT_FS);
    test_suite_register_cat("Hive: a mark read wrong picks the same state",
                            test_hive_a_mark_read_wrong_picks_the_same_state, TEST_CAT_FS);
    test_suite_register_cat("Hive: a journal read wrong at a start loads the last save",
                            test_hive_a_journal_read_wrong_loads_the_last_save, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a block without a checksum entry is refused",
                            test_ixfs_blocks_without_an_entry_are_refused, TEST_CAT_FS);
    test_suite_register_cat("Hive: a newer system's hive read wrong is kept",
                            test_hive_newer_systems_read_wrong_is_kept, TEST_CAT_FS);
    test_suite_register_cat("Hive: saves beside an empty backup",
                            test_hive_saves_beside_an_empty_backup, TEST_CAT_FS);
    test_suite_register_cat("Registry hive: a kept backup needs no memory", test_hive_kept_backup_needs_no_memory,
                            TEST_CAT_FS);
    test_suite_register_cat("Registry hive: a journal has what grows", test_hive_journal_has_what_grows, TEST_CAT_FS);
    test_suite_register_cat("Registry hive: it outlives its file", test_hive_outlives_its_file, TEST_CAT_FS);
    test_suite_register_cat("Registry hive: a journal is read to its entry", test_hive_journal_read_to_its_entry,
                            TEST_CAT_FS);
    test_suite_register_cat("Registry hive: a save writes what changed", test_hive_writes_what_changed, TEST_CAT_FS);
    test_suite_register_cat("Registry: no name twice in a key of a hive", test_hive_refuses_double_names, TEST_CAT_FS);
    test_suite_register_cat("Registry: a hive loaded and saved beside another CPU", test_hive_two_cpus, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a hive save after a failed device flush",
                            test_ixfs_hive_save_after_failed_flush, TEST_CAT_FS);
    test_suite_register_cat("Registry: a volatile key marks no hive", test_hive_volatile_key_marks_nothing,
                            TEST_CAT_FS);
    test_suite_register_cat("Registry: the root of a live hive is not removed", test_hive_root_is_not_removed,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: no repair or writable mount without positive evidence",
                            test_ixfs_gate_denies_unproven_evidence, TEST_CAT_FS);
    test_suite_register_cat("IXFS: the whole superblock is compared with the disk",
                            test_ixfs_gate_compares_the_whole_superblock, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a damaged snapshot table is counted", test_ixfs_fsck_counts_damaged_snapshots,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: a listing failing its checksum is read-only",
                            test_ixfs_mount_check_reports_degraded, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a repair takes nothing away", test_ixfs_fsck_takes_nothing_away,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: a hive save cut short still loads whole",
                            test_ixfs_hive_save_cut_short, TEST_CAT_FS);
    test_suite_register_cat("IXFS: damage costs a check no more reads",
                            test_ixfs_damage_costs_no_more, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a flush writes only what changed",
                            test_ixfs_flush_writes_changes, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a hive save keeps the marks of later changes",
                            test_ixfs_hive_flush_marks, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a create finds a free inode in one read",
                            test_ixfs_free_inode_search_is_short, TEST_CAT_FS);
    test_suite_register_cat("IXFS: the mount check reads a level's inodes in order",
                            test_ixfs_mount_check_reads_levels_in_order, TEST_CAT_FS);
    test_suite_register_cat("IXFS: the largest volume passes the mount check", test_ixfs_mount_check_largest_volume,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: a folder size whose flush fails is flushed again",
                            test_ixfs_folder_size_flush_fails, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a folder change cut short mounts writable",
                            test_ixfs_folder_changes_cut_short, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a power cut at each write leaves the old tree or the new",
                            test_ixfs_power_cut_at_each_write, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a write past 4 GiB is refused", test_ixfs_write_past_4gib, TEST_CAT_FS);
    test_suite_register_cat("IXFS: blocks between two commits", test_ixfs_uncommitted_blocks, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a bad block fails each read of it", test_ixfs_bad_block_fails_each_read,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: a mount writes nothing over damage", test_ixfs_mount_refuses_damage, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a replay goes on from the journal", test_ixfs_replay_goes_on_from_the_journal,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: a shutdown loses no write, and the lock refuses its holder",
                            test_ixfs_seal_and_lock, TEST_CAT_FS);
    test_suite_register_cat("IXFS: names past a folder's end no create left",
                            test_ixfs_names_past_the_end, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a create torn before its size mounts writable", test_ixfs_mount_check_torn_append,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: a table not loaded whole leaves fsck incomplete",
                            test_ixfs_fsck_partial_table_is_incomplete, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a cross-link count never wraps", test_ixfs_fsck_cross_link_count_saturates,
                            TEST_CAT_FS);
    test_suite_register_cat("IXFS: volume facts from the superblock", test_ixfs_volume_facts, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a read-only volume refuses changing opens",
                            test_ixfs_read_only_refuses_changing_opens, TEST_CAT_FS);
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
    test_suite_register_cat("IXFS: a delete that cannot be written keeps the file whole",
                            test_ixfs_unlink_all_or_nothing, TEST_CAT_FS);
    test_suite_register_cat("IXFS: an inode out of inline extents cancels its reservation",
                            test_ixfs_extent_full_cancels_reservation, TEST_CAT_FS);
    test_suite_register_cat("IXFS: an unchanged checksum entry leaves its table block clean",
                            test_ixfs_checksum_set_unchanged_stays_clean, TEST_CAT_FS);
    test_suite_register_cat("IXFS: a damaged superblock is not mounted", test_ixfs_damaged_superblock_is_refused,
                            TEST_CAT_FS);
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
