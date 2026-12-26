<!-- docs: covers=todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md sources=include/kernel/fs/ixfs.h,include/kernel/fs/ixfs_disk.h,src/kernel/fs/ixfs/ixfs_internal.h,src/kernel/fs/ixfs/ixfs_core.c,src/kernel/fs/ixfs/ixfs_inode.c,src/kernel/fs/ixfs/ixfs_format.c,src/kernel/fs/ixfs/ixfs_journal.c,src/kernel/fs/ixfs/ixfs_ops.c,src/kernel/fs/ixfs/ixfs_fsck.c,src/kernel/fs/partition.c,tools/mkfs-ixfs.c,src/kernel/test/test_ixfs.c reviewed=2026-12-26 order=6 -->
# IXFS Core

## What is it?

IXFS is Impossible OS's own filesystem and the one `C:` runs on. It uses 4 KiB blocks, extents, a redo journal for all metadata, a CRC32C checksum on every block and a copy-on-write block path (snapshots themselves are switched off until blocks carry an ownership model). This roadmap first makes the volume safe against a power cut, then grows the inode from 128 to 256 bytes (format version 4) so IXFS can carry what Windows programs expect from NTFS: alternate data streams, security descriptors, hard links, symbolic links, extended attributes and object IDs. The shipped format is version 3: the journal and the checksums.

## How does it work?

**On-disk layout.** [`ixfs_disk.h`](../../include/kernel/fs/ixfs_disk.h) defines it, with the rules for a sound layout, journal and transaction; the kernel and the host reader compile the same file. Block 0 holds a 512-byte superblock (magic `0x49584653`, "IXFS") all of it covered by a CRC32C. It also holds the volume serial (`s_serial`, offset 132) and its creation time in Unix seconds (`s_create_time`, offset 136), which both formatters write and an older volume reads as 0. After it come the block bitmap, the checksum table, the inode table, the journal, the reference-count table and the snapshot table, and then the data blocks; each region's start is recorded in the superblock (`s_bitmap_start`, `s_checksum_start`, `s_inode_start`, `s_journal_start`, `s_refcount_start`, `s_snapshot_start`, `s_data_start`). An inode is 128 bytes, 32 to a block: size, times in seconds, four inline extents and a pointer to an overflow extent block. A directory entry is 256 bytes (a 4-byte inode number and a 252-byte name), so names are up to 251 characters; a longer name is cut short rather than refused. The inode count is fixed at format time: the host tool that builds the boot images and the kernel formatter, which nothing calls yet, both write 256 (`IXFS_DEFAULT_INODES` in [`mkfs-ixfs.c`](../../tools/mkfs-ixfs.c) and [`ixfs_internal.h`](../../src/kernel/fs/ixfs/ixfs_internal.h)).

**Mounting `C:`.** At boot, `try_mount_ixfs_as_c()` in [`partition.c`](../../src/kernel/fs/partition.c) calls `ixfs_init()` in [`ixfs_format.c`](../../src/kernel/fs/ixfs/ixfs_format.c) on the active A/B slot. `ixfs_init()` checks the magic and version: a version 3 volume mounts read-write, a version 1 or 2 volume read-only with a line that says why, and any other version is refused. Every mutation, snapshot operations included, refuses a read-only volume. `ixfs_init()` then checks the metadata geometry (no two metadata extents may share a block), replays the last commit where its blocks are not in their places yet, goes on from the superblock that commit holds, and loads the bitmap, block groups and the refcount, snapshot and checksum tables: a table that cannot be read whole, or does not match its checksum, makes the mount read-only. One lock per volume serialises every file and directory operation. A truncate that shrinks a file records the shortened inode before it frees a block and never writes inside the old file; the cut tail of the last block is cleared only when EOF later moves past it. A damaged extent map is not shrunk, and a write that moves no byte changes neither size nor timestamps. The open durability work (device write order, one handle position across CPUs, caller-owned directory entries) is [IXFS advanced section 17](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#17-write-truncate-snapshot-checksum-and-mount-durability). A superblock whose checksum does not match is not mounted, whatever version it names. Up to four IXFS volumes can mount at once, each with a 64-block cache.

**Crash safety.** Every change to metadata goes through [`ixfs_journal.c`](../../src/kernel/fs/ixfs/ixfs_journal.c). An operation changes memory only and joins the running transaction when it ends; one that fails leaves nothing behind. A commit writes new file data and the changed blocks to one of two journal areas, flushes the device, writes a commit record in one sector, flushes again, and only then writes the blocks in their places. The superblock goes last, after one more flush, so the number in it proves that the rest of that commit is in place. A mount therefore asks only that number whether the last commit is owed. A mount writes a commit from the journal only when two reads in a row gave the same blocks, because a checksum alone cannot tell an old block from a new one when each ends in its own CRC32C. The two areas take turns, so the last commit is never written over by the next. After a power cut the volume holds the state before the change or the state after it, and it mounts writable without a repair. Commits run when a program flushes, about every 5 seconds, before an operation that would not fit, and at shutdown, which also closes the volume to writes. `vfs_flush()` returns 0 only once the device itself was flushed. A device that fails a flush may have dropped earlier writes, so the volume is read-only after one; the next mount starts from the last commit.

**The mount check.** Before a volume is used for writing, `ixfs_mount_check()` in [`ixfs_fsck.c`](../../src/kernel/fs/ixfs/ixfs_fsck.c) reads its inode table and every folder. What a crash leaves is put right by adding only: blocks in use are marked and the free counts taken again, while a name with no file behind it is kept and its inode withheld until the next mount. A folder no name reaches is left as lost space when it holds nothing but its own two dot entries. A folder's size covers its whole last block, free slots included, before a name is written there, so a name never lies past the folder's end. Damage that leaves ownership in doubt, or a check that could not finish, mounts the volume read-only, and the check stops at the first such damage. Its work is also bounded as a whole: past the blocks a sound volume of that size can need read and claimed (`ixfs_mount_check_work()`), the volume counts as damaged, so damage does not cost a longer boot. A folder block or an inode-table block that fails its checksum is damage. `ixfs_fsck_volume()` runs the same passes to the end and reports all it finds. A file block the repair tool cannot read is reported and still marked in use, since the inode that maps it proves it so; the mount check reads no file data.

**Which faults are covered.** A device may fail a read or a write with an error, and may lose, tear at a sector or reorder writes at a power cut; IXFS is built for both. Wrong bytes returned as if the read had worked are caught by the checksum that every block has. The block is read again, at most four times in all, since a read can go wrong once with the disk sound; only when no read meets the checksum does the read fail, and then what the volume owed is committed and the volume is read-only from then on. The superblock, the checksum table and the journal are read again in the same way before they are called damaged. The superblock and the two journal records, which no table covers, are used only when two reads in a row agree: an older one is whole too, and would hide the last commit. The repair pass and the scrub hold to this too: a superblock, a checksum table or an unfinished change counts as damaged or owed only when every read says so. When a mount's repair cannot be written whole, the mount reports the volume as read-only. A damaged journal is never guessed at: nothing of it is replayed and nothing is written. If it may hold a commit that is not in its place yet, the mount is refused with a message, so the other boot slot can be taken; if no commit waits in it, the volume mounts read-only. Where part of the checksum table itself is lost, the blocks it covers fail to read, and a volume whose root folder nothing vouches for is not mounted.

**The fault model.** What IXFS promises after a power cut at any write, in the kernel and in the host reader:

- **One read that goes wrong** (an error, half a block, zeros, or content the block had before) costs nothing: the volume mounts writable with every commit.
- **One block that never reads again** costs what stands in it. The volume mounts with every commit; if the block holds metadata, it takes no more changes, and if it holds file data, only reads of that data fail. Some things stand on the disk once and a mount cannot start without them: the superblock, the block bitmap, the root folder's inode, the checksums of that inode, and the journal while its last commit is not in its place. The journal's copy of such a block is not used in its stead. If the bad block holds one of these, the mount is refused with a message and the commit stays on the disk. A mount refused over the journal writes nothing; one refused over another of these blocks may have finished the last commit first, which loses nothing. The host reader needs no bitmap. Second copies are planned in [Self-Healing Metadata](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#8-self-healing-metadata).
- **Two or more faults at once** may refuse the mount or leave the volume read-only, with a message. They never write over good data, never drop a commit in silence, and never let a damaged volume call itself well.
- **Outside the model** is a device that gives the same wrong content for the same place twice, or that reports a flush it did not do: nothing on the disk tells either from the truth.

The suites `IXFS: any read may go wrong once`, `IXFS: one bad block costs no commit` and `IXFS: two faults at once break no promise` try these cases on the kernel, and [`test_ixfs_host_tools.py`](../../scripts/tests/test_ixfs_host_tools.py) tries them on the host reader.

**Names.** `ixfs_strcmp()` in [`ixfs_core.c`](../../src/kernel/fs/ixfs/ixfs_core.c) compares names case-insensitively (ASCII only) and returns 1 when they are equal, and the directory hash in [`ixfs_inode.c`](../../src/kernel/fs/ixfs/ixfs_inode.c) folds to lower case, so `C:\Readme.txt` and `C:\README.TXT` are the same file. There is no per-volume case-sensitive switch.

**What version 3 cannot hold.** The inode has no room for Windows attributes, a creation time separate from change time, streams, a security descriptor ID or an object ID. Every file has a link count of 1 and there is no hard-link call. `rename` with replace-existing is refused (`rename: REPLACE_EXISTING not supported (refused)` in [`ixfs_ops.c`](../../src/kernel/fs/ixfs/ixfs_ops.c)).

**Building images.** The host tool [`mkfs-ixfs.c`](../../tools/mkfs-ixfs.c) writes version 3 images for the boot disk; the kernel's `ixfs_format()` writes the same layout. It writes the superblock last, so a run cut short leaves no volume, and it fails when a file it was to copy cannot be read. [`tools/ixfs-mount`](../../tools/ixfs-mount/) reads a version 3 image on a Linux host, read-only and with every block checked, and version 2 as before.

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
| `ixfs_format()` | Create a version 3 volume |
| `struct ixfs_superblock`, `struct ixfs_inode`, `struct ixfs_dir_entry` | On-disk structures, size-checked by `_Static_assert` ([`ixfs_disk.h`](../../include/kernel/fs/ixfs_disk.h)) |
| `mkfs-ixfs -o <img> -s <size> [-l <label>] [--populate <dir>]` | Host image builder ([`mkfs-ixfs.c`](../../tools/mkfs-ixfs.c)) |

## How do I use it?

Every boot mounts `C:` from IXFS. The serial log shows `A/B: mounted slot <n> as C:`, and at debug level the volume summary `IXFS: "<label>" v3, <n> MiB, <free>/<total> blocks free, <k> inodes`. `make test-fs` runs the IXFS layout suites in [`test_ixfs.c`](../../src/kernel/test/test_ixfs.c) (superblock size and offsets, inode size) and the repair-pass suites described in [IXFS Advanced Storage](ixfs-advanced.md).

## What is not implemented yet?

- **Giving back the space a crash leaked** ([Space a Crash Leaked](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#15-space-a-crash-leaked)).
- **Several mounted volumes, a rename that replaces, and two stale comments in `ixfs.h`** ([IXFS Volume Basics](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#12-ixfs-volume-basics)).
- **A file of more than four runs of blocks** ([Extents Past the Inode](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#13-extents-past-the-inode)) and **snapshots** ([Block Reference Counts and Snapshots](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#14-block-reference-counts-and-snapshots)).
- **The 256-byte version 4 inode** ([Extended Inode v3](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#2-extended-inode-v3)) and its **format tool** ([Format Tool v3](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#10-format-tool-v3)).
- **A named case-folding compare with a per-mount override** ([Case-Insensitive Paths](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#3-case-insensitive-paths)).
- **Windows file features**: [alternate data streams](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#4-alternate-data-streams-ads), [security descriptors](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#5-security-descriptors), [hard links](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#6-hard-links), [symbolic links and reparse points](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#7-symbolic-links--reparse-points), [extended attributes](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#8-extended-attributes) and [object IDs](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#9-object-ids).
- **A parity gate** that checks all of it against NTFS behaviour ([Parity Gate](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#11-parity-gate)).

## How does it compare with Windows 11 and Linux?

NTFS on Windows 11 has streams, `$Secure` descriptors, hard links, reparse points, extended attributes and object IDs, but no per-block checksums. Btrfs on Linux checksums data and metadata by default (CRC32C unless another algorithm is chosen) and scrubs, and ext4 offers optional per-directory case folding. IXFS checksums every block, journals whole metadata blocks and folds case, and plans to carry the NTFS feature set in one 256-byte inode.

## See also

- [IXFS core roadmap](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md)
- [IXFS Advanced Storage](ixfs-advanced.md)
- [Volume Management and Auto-mount](volume-management.md)
- [A/B Boot and Rollback](../boot/ab-boot-rollback.md)
- [Storage](index.md)
