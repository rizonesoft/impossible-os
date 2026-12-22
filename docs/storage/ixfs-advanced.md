<!-- docs: covers=todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md sources=include/kernel/fs/ixfs.h,src/kernel/fs/ixfs/ixfs_core.c,src/kernel/fs/ixfs/ixfs_journal.c,src/kernel/fs/ixfs/ixfs_cow.c,src/kernel/fs/ixfs/ixfs_extent.c,src/kernel/fs/ixfs/ixfs_format.c,src/kernel/fs/ixfs/ixfs_fsck.c,src/kernel/fs/ixfs/ixfs_ops.c,src/kernel/test/test_ixfs_fsck.c reviewed=2026-12-22 order=7 -->
# IXFS Advanced Storage

## What is it?

This roadmap adds the features meant to put IXFS ahead of NTFS: sparse files, TRIM, transparent compression, deduplication, reflink copies, online defragmentation and resize, self-healing metadata, scheduled snapshots, per-file encryption, a change journal, quotas, storage tiering and a health dashboard. None of its sixteen sections is complete. What IXFS has today for reliability is a small write-ahead journal, copy-on-write snapshots, a checksum scrub and a repair pass, all built into the version 2 format described in [IXFS Core](ixfs-core.md).

## How does it work?

**Journal.** [`ixfs_journal.c`](../../src/kernel/fs/ixfs/ixfs_journal.c) is a redo journal for all metadata: a change is on the disk whole or not at all, also after a power cut. How it works is described in [IXFS Core](ixfs-core.md).

**Snapshots.** [`ixfs_cow.c`](../../src/kernel/fs/ixfs/ixfs_cow.c) keeps a per-block reference count and a table of up to eight snapshots (`IXFS_MAX_SNAPSHOTS` in [`ixfs.h`](../../include/kernel/fs/ixfs.h)), but snapshots are switched off: `ixfs_snapshot_create()`, `_restore()` and `_delete()` refuse, and a volume that already carries a snapshot mounts read-only. A block's reference count does not yet follow it from allocation, so a truncate or delete could free a block a snapshot still holds; the ownership model that would make snapshots safe is filed under [Block Reference Counts and Snapshots](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#14-block-reference-counts-and-snapshots) (decision Q94 in `todo/answers.md`). `ixfs_cow_block()` still copies a block whose count is above one before writing it.

**Checksums and scrub.** Every block but the superblock, the journal and the checksum table itself has a CRC32C in the table, and `ixfs_read_block()` in [`ixfs_core.c`](../../src/kernel/fs/ixfs/ixfs_core.c) checks each block it reads: one that does not match fails the read. `ixfs_scrub()` in [`ixfs_format.c`](../../src/kernel/fs/ixfs/ixfs_format.c) commits what is owed, reads every block in use and reports each that does not match, with its number; it does not repair them, and the volume stays writable while it runs.

**Repair pass.** `ixfs_fsck()` in [`ixfs_fsck.c`](../../src/kernel/fs/ixfs/ixfs_fsck.c) checks the superblock, directory entries, orphaned and cross-linked blocks, the bitmap against the inode table, and the journal as the next mount would read it, in check-only or repair mode, and downgrades to check-only on a read-only volume.

**Files in few pieces.** An inode maps four extents and the overflow block is not written yet, so `ixfs_alloc_block_after()` in [`ixfs_alloc.c`](../../src/kernel/fs/ixfs/ixfs_alloc.c) gives a file the block after its last one when that is free, and else starts it in a free run long enough for the whole write.

**Sparse files, in part.** An extent starting at block 0 reads as a hole ([`ixfs_extent.c`](../../src/kernel/fs/ixfs/ixfs_extent.c)), and a write past the end of a file leaves a gap rather than zero-filling it. There is no hole punching and no sparse-file attribute.

Nothing in the shell or the desktop calls the scrub, the repair pass or the snapshot functions yet; they run from kernel tests.

```mermaid
flowchart LR
    W[metadata change] --> T[ixfs_op_begin, ixfs_op_end]
    T --> C[ixfs_commit: journal, commit record, blocks in their places]
    M[mount] --> R[ixfs_journal_recover]
    S[snapshot] --> RC[refcount + inode table copy]
    RC --> CoW[later writes copy the block]
    SC[ixfs_scrub] --> CK[CRC32C table]
```

## What are its interfaces?

| Interface | Purpose |
| --- | --- |
| `ixfs_op_begin()`, `ixfs_op_end()`, `ixfs_commit()`, `ixfs_journal_recover()` | Journal ([`ixfs_journal.c`](../../src/kernel/fs/ixfs/ixfs_journal.c)) |
| `ixfs_snapshot_list()`; `_create()`, `_restore()`, `_delete()` refuse (Q94) | Snapshots ([`ixfs.h`](../../include/kernel/fs/ixfs.h)) |
| `ixfs_scrub()`, `ixfs_fsck()`, `struct ixfs_fsck_report` | Integrity scan and repair |
| `ixfs_stat()` | Logical size and blocks actually used, for sparse files |

## How do I use it?

There is no user command yet, and nothing calls the full repair pass: `make test-fs` runs the suites in [`test_ixfs_fsck.c`](../../src/kernel/test/test_ixfs_fsck.c), which test its checking helpers (superblock checks, bitmap reconciliation on small in-memory arrays) one at a time, not `ixfs_fsck()` on a damaged volume. When the repair pass does run, the serial log brackets it:

```text
IXFS fsck starting (read-only mode)
IXFS fsck done: <n> errors (orphans=<a> bad-dirents=<b> cross=<c> bitmap=<d> journal=<e>) -- clean
```

## What is not implemented yet?

- **Storage efficiency**: [sparse files](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#1-sparse-file-support), [TRIM](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#2-real-time-trim), [compression](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#3-transparent-lz4zstd-compression), [deduplication](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#4-inline-block-deduplication) and [reflink copies](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#5-reflink-instant-copy).
- **Maintenance while mounted**: [defragmentation](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#6-online-defragmentation), [resize](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#7-online-volume-resize) and [self-healing metadata](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#8-self-healing-metadata).
- **Protection and accounting**: [scheduled snapshots](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#9-automatic-scheduled-snapshots), [per-file encryption](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#10-per-file-aes-256-xts-encryption), [a change journal](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#11-usn-change-journal), [quotas](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#12-volume-quotas) and [tiering](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#13-filesystem-native-storage-tiering).
- **Visibility and tests**: [a health dashboard](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#14-volume-health-dashboard) and [a test suite](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#15-comprehensive-test-suite).
- **Mount-time validation of the inode table and layout**, plus the ignored write results in unlink and snapshot restore ([Inode-Table + On-Disk-Layout Hardening](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md#16-inode-table--on-disk-layout-hardening)).

## How does it compare with Windows 11 and Linux?

NTFS on Windows 11 has sparse files, compression, EFS encryption, the USN change journal, quotas and Volume Shadow Copy snapshots; ReFS adds block cloning and integrity streams. Btrfs on Linux has compression, reflinks, snapshots, scrub and online resize, and ZFS adds deduplication. IXFS has a checksum on every block, a redo journal and a repair pass today, and none of the efficiency, encryption or accounting features yet.

## See also

- [IXFS advanced storage roadmap](../../todo/05-storage-filesystems/TODO-07-ixfs-advanced-enterprise.md)
- [IXFS Core](ixfs-core.md)
- [Partition Management and Storage Tools](partition-tools.md)
- [Storage](index.md)
