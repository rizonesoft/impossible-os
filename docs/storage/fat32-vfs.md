<!-- docs: covers=todo/05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md sources=src/kernel/fs/fat32/fat32_core.c,src/kernel/fs/fat32/fat32_parse.c,src/kernel/fs/fat32/fat32_ops.c,src/kernel/fs/fat32/fat32_dir.c,src/kernel/fs/fat32/fat32_write.c,src/kernel/fs/fat32/fat32_fsck.c,src/kernel/fs/fat32/fat32_internal.h,src/kernel/fs/vfs.c,include/kernel/fs/vfs.h,src/kernel/nt/nt_syscall.c,src/kernel/test/test_ixfs.c,src/kernel/test/test_vfs.c reviewed=2026-12-14 order=4 -->
# FAT32 and VFS Semantics

## What is it?

FAT32 is the read-write filesystem for the BlackBox partition, USB sticks and any FAT32 data disk, and the VFS is the layer every filesystem sits under. This roadmap hardened FAT32 (strict boot-sector checks, free-space recovery, FAT mirror repair, long-name writes, timestamps, a repair pass) and added the Windows file semantics the VFS owes every driver (case-insensitive names, share modes, delete-on-close, byte-range locks, opportunistic locks). Most of its 18 sections are shipped; the repair pass, truncate-on-open and atomic replace are partly done, and two sections are open.

## How does it work?

**Mounting.** `fat32_init()` in [`fat32_ops.c`](../../src/kernel/fs/fat32/fat32_ops.c) reads the boot sector and validates it strictly in [`fat32_parse.c`](../../src/kernel/fs/fat32/fat32_parse.c), the one decoder of the on-disk boot sector, FSInfo and long-name entries, which the host fuzzer runs: jump instruction, sector size, cluster size, FAT count, root cluster and region sizes, each failure logged as `BPB validation failed: ...` and refused. Only 512-byte sectors are accepted, because the driver addresses the disk in 512-byte units; 4 KiB-sector (4Kn) volumes are refused rather than misread until [4 KiB sector support](../../todo/05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md#18-post-ship-follow-up-backfill-orphan-cohort-2026-07-31) lands. It then loads FSInfo, which is only a hint: a next-free hint outside the data clusters is ignored and a free count larger than the volume is treated as unknown, and the FAT is rescanned when the free count is unknown, and compares FAT1 with FAT2 on every mount, rewriting FAT2 where they differ.

**Dirty volumes.** A volume whose clean bit is cleared is repaired by `fat32_fsck()` in [`fat32_fsck.c`](../../src/kernel/fs/fat32/fat32_fsck.c) before it mounts; if errors remain, the mount is refused rather than exposing a damaged volume as writable. The repair pass finds cross-linked and truncated chains, drops the second name when an interrupted rename left two entries in one directory on the same chain, and reports lost chains without freeing them, as chkdsk does without `/f`: data a torn directory write left unnamed stays on the disk, and only its space is lost until a repair that can prove what each chain is recovers it. Such a volume mounts and works normally, but it is not marked clean, so each mount checks it again. It skips the lost-cluster count when its directory walk was incomplete, because a partial walk would count live clusters as lost. A FAT entry that cannot be read counts as an incomplete walk, never as the end of a chain (`fat32_read_fat_entry()`), and a FAT sector that cannot be read during the mirror comparison stops fsck before it repairs anything. The comparison of FAT1 with its mirror (`fat32_compare_repair_fats()`) rewrites FAT2 only in repair mode; read-only mode (`fat32_fsck(vol, 0)`) reports a stale mirror as an error and writes nothing. Every mount still repairs the mirror. The BlackBox `X:` volume is marked in use at mount, every other volume before its first write, and an orderly shutdown marks a volume clean unless something on it still needs repair.

**Names.** New files get long-name entries and a unique short name (`~1` to `~99`) from [`fat32_dir.c`](../../src/kernel/fs/fat32/fat32_dir.c). Every operation on a name goes through `fat32_dir_lookup()`, and listing, `stat` and lookup all bind a long name the same way (`fat32_lfn_run_feed()` / `fat32_lfn_run_bind()`): a complete run in descending order whose checksum matches the short entry that follows, so a stale or orphaned run names nothing anywhere. Lookup never guesses a short name, because the numeric tail depends on what the directory held at create time. Long names are written one byte per UTF-16 unit, so names are only correct for ASCII; a non-ASCII name is stored garbled. Lookups compare case-insensitively inside each driver. A directory lists at most 128 entries (`FAT32_MAX_DIR_ENTRIES` in [`fat32_internal.h`](../../src/kernel/fs/fat32/fat32_internal.h)).

**Writes.** A write counts only once the directory entry records it. `fat32_file_write_vfs()` reports just the bytes below the size the entry holds when updating that size fails (`size update failed for <name>; write cut to the recorded size`), and refuses the first write to a chainless file whose entry cannot be pointed at the new cluster. That cluster stays allocated, because a failed multi-sector write may still have landed the entry, and freeing a referenced cluster would hand it to a second file; at worst it is a lost cluster that fsck reclaims. A full byte count still means only that the data reached the sector cache: `vfs_flush()` is the durability boundary (cache, FSInfo and the device's own cache), and the BlackBox boot-audit counter calls it before it treats a copy as written. `vfs_open()` still reports every failure as NULL, so a missing file and an unreadable directory look the same; [the file I/O roadmap](../../todo/05-storage-filesystems/TODO-05-win32-file-io-api.md#3-file-handle-table) owns separating them.

**Locking.** Each FAT32 volume has one lock, a sleepable mutex taken through `fat32_lock()` in [`fat32_ops.c`](../../src/kernel/fs/fat32/fat32_ops.c) and held across a whole operation, device I/O included, with interrupts on, so a disk that completes by interrupt can finish and timer ticks keep counting during a large delete. Reads, lookups, directory listings, `stat`, free-space counts and fsck take it too. A caller that cannot wait for it (a panic, a CPU other than the boot CPU, IRQL above APC, or the holder itself, such as a log line whose disk copy goes to the same volume) is refused before any I/O, and its operation fails as on an I/O error. Once shutdown has staged the clean marker the volume is sealed: reads still work, but every change to its metadata is refused until the volume is marked in use again, so nothing reaches the next mount behind a marker that no longer describes it. A close writes FSInfo and then the cached sectors back, and reports a refused lock or a failed write-back. A volume mounted without a write path keeps a recounted FSInfo hint in memory instead of failing every flush over it; one forced read-only later still fails a close whose FSInfo write was pending. A half-written allocation, a failed cluster release or a truncate cut that may land late marks the volume as needing repair, so shutdown does not write a clean marker over lost clusters.

**Limits.** Writes and truncates past 4 GiB are refused with `4 GiB file size limit: <name>`. File times are written on create and modify, but `stat` on FAT32 returns zero times, so the encoded times are not visible to callers.

**VFS semantics.** [`vfs.c`](../../src/kernel/fs/vfs.c) enforces share modes per file (up to four open handles each, `VFS_MAX_HANDLES` in [`vfs.h`](../../include/kernel/fs/vfs.h)), unlinks a delete-on-close file on its last close, keeps up to four byte-range locks per file, and grants Level 1 and Level 2 opportunistic locks with break-on-conflict. `vfs_rename_ex()` can replace an existing file in the same directory. Two gaps limit what user programs see: `NtCreateFile` in [`nt_syscall.c`](../../src/kernel/nt/nt_syscall.c) ignores the requested share mode, so user handles always open share-all, and a sharing violation reaches the caller as a plain failure rather than `STATUS_SHARING_VIOLATION`. Byte-range locks are advisory: `vfs_write()` does not check them.

## What are its interfaces?

| Interface | Purpose |
| --- | --- |
| `fat32_init()`, `fat32_get_driver()`, `fat32_run_fsck()`, `fat32_format()` | Mount, driver table, repair and format ([`fat32_ops.c`](../../src/kernel/fs/fat32/fat32_ops.c)) |
| `vfs_open()`, `vfs_close()`, `vfs_rename_ex()`, `vfs_unlink()` | Share checks, delete-on-close and replace ([`vfs.h`](../../include/kernel/fs/vfs.h)) |
| `vfs_lock_file()`, `vfs_unlock_file()` | Byte-range locks, reached from `NtLockFile` and `NtUnlockFile` |
| `vfs_request_oplock()`, `vfs_break_oplock()` | Level 1 and 2 oplocks, not yet reachable from user mode |

## How do I use it?

A FAT32 volume mounts automatically at boot (see [Volume Management](volume-management.md)); the serial log shows `FAT32: "<label>" <n> MiB, <k> sectors/cluster, root cluster <c>`. A dirty volume adds:

```text
auto-fsck: dirty volume detected; running repair before mount
auto-fsck: repair completed; volume now clean
```

`make test-fs` (or `bash scripts/test.sh SUITE=fs`) runs the FAT32 boot-sector suites in [`test_ixfs.c`](../../src/kernel/test/test_ixfs.c), the VFS suites in [`test_vfs.c`](../../src/kernel/test/test_vfs.c), including truncate-on-open, and the directory-entry suites in [`test_fat32.c`](../../src/kernel/test/test_fat32.c). Those format a RAM disk with one-sector clusters and cover long names across cluster boundaries, rename and replace at a simulated crash on every write, injected read and write failures, and the duplicate-name repair. No suite covers share modes, locks or oplocks.

## What is not implemented yet?

- **The rest of the repair pass**: cycle guard, geometry checks and error propagation ([FAT32 fsck](../../todo/05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md#6-fat32-fsck)); there is no `chkdsk` command to run it.
- **Truncate-on-open everywhere** ([VFS_O_TRUNC End-to-End](../../todo/05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md#15-vfs_o_trunc-end-to-end)) and **device-level write ordering**: replace keeps the destination as the old file or the new one across any lost write, but a disk's volatile cache can still reorder writes, because the device sync is not taken under the volume lock ([VFS Rename Replace-Existing](../../todo/05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md#16-vfs-rename-replace-existing----atomic-temp-file-durable-write-primitive)).
- **A looked-up file node held until the VFS takes its reference**: a lookup's node can still be reused by another lookup first ([A FAT32 node found by lookup stays that file](../../todo/05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md#23-a-fat32-node-found-by-lookup-stays-that-file-until-the-vfs-claims-it)).
- **Follow-ups filed after shipping**, including long-name validation in directory listing ([Post-Ship Follow-Up Backfill](../../todo/05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md#18-post-ship-follow-up-backfill-orphan-cohort-2026-07-31)).
- **Share modes and oplocks from user mode**, which wait on the Win32 file layer ([Win32 File I/O](win32-file-io.md)).

## How does it compare with Windows 11 and Linux?

Windows 11's `fastfat` validates strictly, writes long names, checks share modes per file and offers every oplock level; `chkdsk` repairs. Linux's `vfat` writes long names and timestamps, uses POSIX locks and leases, and `fsck.fat` repairs. Impossible OS matches the FAT32 on-disk behaviour for ASCII names and adds automatic repair at mount, but its share-mode and oplock support is not yet reachable from user programs.

## See also

- [FAT32 hardening and VFS semantics roadmap](../../todo/05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md)
- [Volume Management and Auto-mount](volume-management.md)
- [Win32 File I/O](win32-file-io.md)
- [BlackBox Service Partition](../boot/blackbox-service-partition.md)
- [FILETIME and Kernel Time](../kernel/time-filetime.md)
- [Storage](index.md)
