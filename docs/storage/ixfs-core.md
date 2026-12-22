<!-- docs: covers=todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md sources=include/kernel/fs/ixfs.h,src/kernel/fs/ixfs/ixfs_internal.h,src/kernel/fs/ixfs/ixfs_core.c,src/kernel/fs/ixfs/ixfs_inode.c,src/kernel/fs/ixfs/ixfs_format.c,src/kernel/fs/ixfs/ixfs_ops.c,src/kernel/fs/ixfs/ixfs_fsck.c,src/kernel/fs/partition.c,tools/mkfs-ixfs.c,src/kernel/test/test_ixfs.c reviewed=2026-12-18 order=6 -->
# IXFS Core

## What is it?

IXFS is Impossible OS's own filesystem and the one `C:` runs on. It uses 4 KiB blocks, extents, a write-ahead journal, CRC32C checksums on data blocks and a copy-on-write block path (snapshots themselves are switched off until blocks carry an ownership model). This roadmap first verifies each of those subsystems, then grows the inode from 128 to 256 bytes (format version 3) so IXFS can carry what Windows programs expect from NTFS: alternate data streams, security descriptors, hard links, symbolic links, extended attributes and object IDs. None of its eleven sections is complete; the shipped format is version 2.

## How does it work?

**On-disk layout.** [`ixfs.h`](../../include/kernel/fs/ixfs.h) defines it. Block 0 holds a 512-byte superblock (magic `0x49584653`, "IXFS") whose first 112 bytes are covered by a CRC32C; past them, outside the checksum, sit the volume serial (`s_serial`, offset 132) and its creation time in Unix seconds (`s_create_time`, offset 136), which both formatters write and an older volume reads as 0. After it come the block bitmap, the checksum table, the inode table, the 16-block journal, the reference-count table and the snapshot table, and then the data blocks; each region's start is recorded in the superblock (`s_bitmap_start`, `s_checksum_start`, `s_inode_start`, `s_journal_start`, `s_refcount_start`, `s_snapshot_start`, `s_data_start`). An inode is 128 bytes, 32 to a block: size, times in seconds, four inline extents and a pointer to an overflow extent block. A directory entry is 256 bytes (a 4-byte inode number and a 252-byte name), so names are up to 251 characters; a longer name is cut short rather than refused. The inode count is fixed at format time: the host tool that builds the boot images writes 128 inodes, and the kernel formatter, which nothing calls yet, writes 256 (`IXFS_DEFAULT_INODES` in [`mkfs-ixfs.c`](../../tools/mkfs-ixfs.c) and [`ixfs_internal.h`](../../src/kernel/fs/ixfs/ixfs_internal.h)).

**Mounting `C:`.** At boot, `try_mount_ixfs_as_c()` in [`partition.c`](../../src/kernel/fs/partition.c) calls `ixfs_init()` in [`ixfs_format.c`](../../src/kernel/fs/ixfs/ixfs_format.c) on the active A/B slot. `ixfs_init()` checks the magic and version: a version 2 volume mounts read-write, a version 1 volume is flagged read-only, and any other version is refused. Every mutation, snapshot operations included, refuses a read-only volume. `ixfs_init()` then checks the metadata geometry (no two metadata extents may share a block), loads the bitmap and block groups, checks the journal (a non-empty interval is never replayed and makes the mount read-only) and loads the refcount, snapshot and checksum tables (`ixfs_mount_tables()`): a snapshot or checksum table that cannot be read whole makes the mount read-only. One lock per volume serialises every file and directory operation. A truncate that shrinks a file records the shortened inode before it frees a block and never writes inside the old file; the cut tail of the last block is cleared only when EOF later moves past it. A damaged extent map is not shrunk, and a write that moves no byte changes neither size nor timestamps. The open durability work (device write order, one handle position across CPUs, caller-owned directory entries) is [IXFS advanced section 17](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#17-write-truncate-snapshot-checksum-and-mount-durability). A superblock whose checksum does not match mounts read-only. Up to four IXFS volumes can mount at once, each with a 64-block cache.

**The mount check.** Before a volume is used for writing, `ixfs_mount_check()` in [`ixfs_fsck.c`](../../src/kernel/fs/ixfs/ixfs_fsck.c) reads its inode table and every folder. What a crash leaves is put right by adding only: blocks in use are marked and the free counts taken again, while a name with no file behind it is kept and its inode withheld until the next mount. A folder no name reaches is left as lost space when it holds nothing but its own two dot entries. Creating a folder, or growing one by a block, writes the new listing block and its checksum to the medium before an inode maps it, so a power cut there still mounts writable. A folder's size covers its whole last block, free slots included, before a name is written there, so a name never lies past the folder's end. Damage that leaves ownership in doubt, or a check that could not finish, mounts the volume read-only, and the check stops at the first such damage. Its work is also bounded as a whole: past the blocks a sound volume of that size can need read and claimed (`ixfs_mount_check_work()`), the volume counts as damaged, so damage does not cost a longer boot. A folder block that fails its checksum is reported as degraded and stays writable. `ixfs_fsck_volume()` runs the same passes to the end and reports all it finds. A file block the repair tool cannot read is reported and still marked in use, since the inode that maps it proves it so; the mount check reads no file data.

**Which faults are covered.** A device may fail a read with an error, and may lose, tear or reorder writes at a power cut; IXFS is built for both. Wrong bytes returned as if the read had worked are caught only where a block has a stored checksum, which the inode table and the checksum table do not have yet: that is part of [the redo journal work](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#1-crash-safety-the-redo-journal-and-metadata-checksums). Until then the mount check, which runs once, reads the inode table twice and a listing again when its checksum fails, and two reads that differ mount the volume read-only.

**Names.** `ixfs_strcmp()` in [`ixfs_core.c`](../../src/kernel/fs/ixfs/ixfs_core.c) compares names case-insensitively (ASCII only) and returns 1 when they are equal, and the directory hash in [`ixfs_inode.c`](../../src/kernel/fs/ixfs/ixfs_inode.c) folds to lower case, so `C:\Readme.txt` and `C:\README.TXT` are the same file. There is no per-volume case-sensitive switch.

**What version 2 cannot hold.** The inode has no room for Windows attributes, a creation time separate from change time, streams, a security descriptor ID or an object ID. Every file has a link count of 1 and there is no hard-link call. `rename` with replace-existing is refused (`rename: REPLACE_EXISTING not supported (refused)` in [`ixfs_ops.c`](../../src/kernel/fs/ixfs/ixfs_ops.c)).

**Building images.** The host tool [`mkfs-ixfs.c`](../../tools/mkfs-ixfs.c) writes version 2 images for the boot disk; the kernel's `ixfs_format()` writes the same layout.

```mermaid
flowchart LR
    SB[superblock + CRC32C] --> BM[block bitmap]
    BM --> CK[checksum table]
    CK --> IT[inode table, 128 B inodes]
    IT --> J[journal]
    J --> RS[refcount + snapshot tables]
    RS --> D[data blocks via extents]
```

## What are its interfaces?

| Interface | Purpose |
| --- | --- |
| `ixfs_init()`, `ixfs_get_driver()`, `ixfs_get_root()` | Mount and VFS registration ([`ixfs_format.c`](../../src/kernel/fs/ixfs/ixfs_format.c)) |
| `ixfs_format()` | Create a version 2 volume |
| `struct ixfs_superblock`, `struct ixfs_inode`, `struct ixfs_dir_entry` | On-disk structures, size-checked by `_Static_assert` ([`ixfs.h`](../../include/kernel/fs/ixfs.h)) |
| `mkfs-ixfs -o <img> -s <size> [-l <label>] [--populate <dir>]` | Host image builder ([`mkfs-ixfs.c`](../../tools/mkfs-ixfs.c)) |

## How do I use it?

Every boot mounts `C:` from IXFS. The serial log shows `A/B: mounted slot <n> as C:`, and at debug level the volume summary `IXFS: "<label>" v2, <n> MiB, <free>/<total> blocks free, <k> inodes`. `make test-fs` runs the IXFS layout suites in [`test_ixfs.c`](../../src/kernel/test/test_ixfs.c) (superblock size and offsets, inode size) and the repair-pass suites described in [IXFS Advanced Storage](ixfs-advanced.md).

## What is not implemented yet?

- **A redo journal and a checksum on every metadata block** ([Crash Safety](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#1-crash-safety-the-redo-journal-and-metadata-checksums)), and giving back the space a crash leaked ([Space a Crash Leaked](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#15-space-a-crash-leaked)).
- **Several mounted volumes, a rename that replaces, and two stale comments in `ixfs.h`** ([IXFS Volume Basics](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#12-ixfs-volume-basics)).
- **A file of more than four runs of blocks** ([Extents Past the Inode](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#13-extents-past-the-inode)) and **snapshots** ([Block Reference Counts and Snapshots](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#14-block-reference-counts-and-snapshots)).
- **The 256-byte version 3 inode** ([Extended Inode v3](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#2-extended-inode-v3)) and its **format tool** ([Format Tool v3](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#10-format-tool-v3)).
- **A named case-folding compare with a per-mount override** ([Case-Insensitive Paths](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#3-case-insensitive-paths)).
- **Windows file features**: [alternate data streams](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#4-alternate-data-streams-ads), [security descriptors](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#5-security-descriptors), [hard links](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#6-hard-links), [symbolic links and reparse points](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#7-symbolic-links--reparse-points), [extended attributes](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#8-extended-attributes) and [object IDs](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#9-object-ids).
- **A parity gate** that checks all of it against NTFS behaviour ([Parity Gate](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#11-parity-gate)).

## How does it compare with Windows 11 and Linux?

NTFS on Windows 11 has streams, `$Secure` descriptors, hard links, reparse points, extended attributes and object IDs, but no per-block checksums. Btrfs on Linux checksums data and metadata by default (CRC32C unless another algorithm is chosen) and scrubs, and ext4 offers optional per-directory case folding. IXFS already checksums data blocks and folds case, and plans to carry the NTFS feature set in one 256-byte inode.

## See also

- [IXFS core roadmap](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md)
- [IXFS Advanced Storage](ixfs-advanced.md)
- [Volume Management and Auto-mount](volume-management.md)
- [A/B Boot and Rollback](../boot/ab-boot-rollback.md)
- [Storage](index.md)
