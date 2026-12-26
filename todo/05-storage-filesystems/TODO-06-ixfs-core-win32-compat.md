---
schema_version: 1
id: ixfs-core-win32-compat
domain: 05-storage-filesystems
status: active
title: "TODO-06 -- IXFS Core Foundation & Win32 Compatibility"
---

# TODO-06 -- IXFS Core Foundation & Win32 Compatibility

> **Goal:** First verify every IXFS subsystem is correct against its spec (and fix two known doc bugs), then upgrade inodes from 128-byte v2 to 256-byte v3, and finally implement the complete Win32 compatibility layer -- case-insensitive paths, ADS, security descriptors, hard links, symlinks, EAs, object IDs, and a v3 format tool. **This is the P0 blocker for all Win32 apps that touch the filesystem.**

> [!IMPORTANT]
> IXFS is on format version 3 with 128-byte inodes, 32 per block. Two known doc bugs in `ixfs.h`: (1) line ~14 stale comment "indirect block pointers" -- IXFS uses extent trees, not indirect blocks; (2) line ~163 dir-entry comment "64 bytes each" -- actual struct is `d_inode(4) + d_name[252] = 256 bytes, 16 per block`. Fix both in §12 before any structural work. §2 (v3 inode) is a **breaking on-disk format change** -- bump `IXFS_VERSION → 3`, update `IXFS_INODES_PER_BLOCK` from 32 to 16, and make v2 volumes mount read-only. All subsequent sections (§3–§10) depend on v3 inodes being in place. Do **not** delete `todo-old/010-Kernel-Foundations/TODO-040-Filesystem/TODO-040.11-IXFS.md` yet -- TODO-07 still consumes its remaining sections.

## Inputs

- `include/kernel/fs/ixfs.h` -- `struct ixfs_inode` (128 bytes); `struct ixfs_dir_entry` (actually 256B but comment says 64B); `IXFS_VERSION=3`; snapshot/scrub API stubs; §1–2 extend it
- `src/kernel/fs/ixfs/ixfs_internal.h` -- `ixfs_strcmp()` declared (line 121); §3 adds `ixfs_name_cmp()`
- `src/kernel/fs/ixfs/ixfs_core.c`, `ixfs_alloc.c`, `ixfs_inode.c`, `ixfs_extent.c`, `ixfs_journal.c`, `ixfs_cow.c`, `ixfs_format.c`, `ixfs_ops.c`, `ixfs_test.c` -- working v2 implementation; §1 and §12 to §15 check each; §2–10 extend them
- → XREF: `05-storage-filesystems/TODO-05-win32-file-io-api.md §2` -- `FILE_OBJECT`/`HANDLE` table must exist before §3 (ADS `CreateFile` path) and §9 (`OpenFileById`) can wire up
- → XREF: `05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md §11` -- Win32 feature stubs that return empty ADS, default ACL are superseded here by real IXFS implementations
- → XREF: `10-platform-services` Object Manager + Security TODO -- §5 security descriptors wire into `SeAccessCheck`; coordinate on `SECURITY_DESCRIPTOR` binary format and well-known SID constants
- Legacy reference (not an XREF target): `todo-old/010-Kernel-Foundations/TODO-040-Filesystem/TODO-040.11-IXFS.md` -- **do not delete**; advanced storage features (compression, encryption, dedup, tiering) remain there for TODO-07

## Outcome

- All eight IXFS subsystems verified correct; two header doc bugs fixed.
- 256-byte inodes on disk in format version 4; older volumes mount read-only; `IXFS_INODES_PER_BLOCK = 16`; `IXFS_VERSION = 4`.
- Case-insensitive path resolution via `ixfs_name_cmp()` in all directory lookups.
- ADS via `i_ads_first` inode chain; `filename:streamname` path syntax; `FindFirstStreamW` enumeration.
- Security descriptors: hash-deduped table in reserved inodes; `GetFileSecurity`/`SetFileSecurity`; parent DACL inheritance.
- Hard links: `CreateHardLink`, `i_links` refcount, cascade-free on last unlink.
- Symlinks: `IXFS_S_SYMLINK` inode type; path resolution with max-8-hop loop guard; `CreateSymbolicLink`.
- Extended attributes: EA block referenced by `i_ea_block`; `NtQueryEaFile`/`NtSetEaFile`; WSL interop EAs.
- Object IDs: `i_file_id` 16-byte UUID; `FSCTL_CREATE_OR_GET_OBJECT_ID`; `OpenFileById`; persists across rename.
- v3 format tool: 256-byte inodes, security descriptor table, USN journal region, quota table region.
- Full `ixfs_test.c` suite passes; `bash scripts/build.sh clean run` succeeds.

## Implementation Order

| ⭐  | Order | Deliverable                                                                            | Depends On                                                     | Status |
| --- | :---: | -------------------------------------------------------------------------------------- | -------------------------------------------------------------- | :----: |
| 💎  |   1   | §1 Crash safety -- one redo journal for all metadata, every block read checked (Q172)  | Working v2 foundation                                          |  [x]   |
| ⭐  |   2   | §2 Extended inode v3 -- 256B, 10 new fields, older volumes read-only, `IXFS_VERSION=4`      | §1 (subsystems verified before on-disk format change)          |  [ ]   |
| ⭐  |   3   | §3 Case-insensitive paths -- `ixfs_name_cmp()`, FNV1a fold-to-lower, per-mount override | §1 (crash safety before any new IXFS feature, Q164)            |  [ ]   |
| 💎  |   4   | §4 Alternate Data Streams -- `i_ads_first` chain, `filename:stream` syntax, `FindFirstStreamW` | §2 (`i_ads_first` in v3 inode)                          |  [ ]   |
| 💎  |   5   | §5 Security descriptors -- hash-deduped table, `i_security_id`, `GetFileSecurity`, DACL inherit | §2 (`i_security_id` in v3 inode)                       |  [ ]   |
| 💎  |   6   | §6 Hard links -- `CreateHardLink`, `i_links`, cascade-free on last unlink               | §2 (`i_links` already in v2; this section wires the Win32 API)              |  [ ]   |
| 💎  |   7   | §7 Symbolic links + reparse points -- `IXFS_S_SYMLINK`, path follow, `CreateSymbolicLink` | §2 (new inode type in `i_mode`)                             |  [ ]   |
| 💎  |   8   | §8 Extended attributes -- EA block, `NtQueryEaFile`/`NtSetEaFile`, WSL interop EAs     | §2 (`i_ea_block` in v3 inode)                                  |  [ ]   |
| ⭐  |   9   | §9 Object IDs -- `i_file_id` UUID, `FSCTL_CREATE_OR_GET_OBJECT_ID`, `OpenFileById`     | §2 (`i_file_id` in v3 inode)                                   |  [ ]   |
| ⭐  |  10   | §10 Format tool v3 -- `ixfs_format()` v3: 256B inodes, SD table, USN region, quota region | §2–9 all stable                                             |  [ ]   |
| 💎  |  11   | §11 Parity gate -- `ixfs_test.c` full suite, `bash scripts/build.sh clean run` passes  | §1–10 all complete                                             |  [ ]   |
| ⭐  |  12   | §12 IXFS volume basics -- several volumes, long names refused, rename that replaces    | §1 (a replacing rename is one transaction)                     |  [ ]   |
| ⭐  |  13   | §13 Extents past the inode -- a file grows past four runs                              | §1                                                             |  [ ]   |
| ⭐  |  14   | §14 Block reference counts and snapshots                                               | §1                                                             |  [ ]   |
| ⭐  |  15   | §15 Space a crash leaked is given back                                                 | §1                                                             |  [ ]   |
| ⭐  |  16   | §16 File data moves in runs: one request for sixteen blocks, and a scrub that lets others in| §1                                                             |  [ ]   |
| 💎 | 17 | §17 Review follow-up: Crash Safety: the Redo Journal and Metadata Checksums -- 13 left at the review cap | §1 | [ ] |

> §2 (v3 inode), §3 (case-insensitive paths in-filesystem), §9 (object IDs), and §10 (v3 format tool) are `⭐` exclusive: no Linux native filesystem offers an in-kernel, casefold-at-lookup, Win32-compatible ADS+SD+EA+ObjectID-aware filesystem that is also the system volume. NTFS on Windows comes closest, but is closed-source and not redesignable. IXFS v3 is purpose-built for the Win32 semantic surface.

---

## 1. Crash Safety: the Redo Journal and Metadata Checksums

**Release:** 1

> **Spawned-by:** root

> **Order (2026-12-18, `todo/answers.md` Q164):** IXFS stays the system file system and crash safety comes first: this section is built before any new IXFS feature (sections 2 to 10 depend on it).

> **Split (2026-12-22, Q172):** this was Subsystem Verification, 14 items over four subsystems. The volume basics are [section 12](#12-ixfs-volume-basics), the extent engine [section 13](#13-extents-past-the-inode), snapshots and reference counts [section 14](#14-block-reference-counts-and-snapshots), and the space a crash leaked [section 15](#15-space-a-crash-leaked).

**Fault model (Q189):** after a power cut at any write, one read that goes wrong costs nothing, and one block that never reads costs what stands in it: a mount is refused only when that is something the disk holds once. Two or more faults may end in a refusal or a read-only volume with a message, but never write over good data, drop a commit in silence or report success. The full text is in [IXFS Core](../../docs/storage/ixfs-core.md).

**Approach:** the design is Q172: every changed metadata block, bitmap block, checksum block and the superblock go whole into one transaction, committed before any of them reaches its place; recovery replays whole transactions only; every read into the cache is checked. Its mechanics are Q183:

- **One running transaction for each volume.** An operation changes memory only and joins the running transaction when it ends, under the volume lock, so a commit never holds half an operation. What it changes is its own until then: on success its blocks replace the transaction's copies, on a failure they are dropped and the transaction holds what it held before, an earlier operation's write to the same block included.
- **What goes where.** A block is written in place before the commit only by the operation that allocated it, because nothing on the disk or in the transaction names it yet. Every other write goes into the transaction's own store and reaches its place only after the commit, an overwrite of a block allocated earlier in the same transaction too. The volume keeps the bitmap as of its last commit, and a block that map calls used is not handed out until the next one.
- **The store is not the cache.** It has 64 slots (16 on a volume under 32 MiB) and one for each block a single operation may change, allocated at mount, and a read looks there first. Bitmap and checksum blocks and the superblock need none: the commit makes them from memory. The 64-block cache then holds only clean blocks and new data written in place, so an eviction can never put uncommitted metadata on the disk.
- **Two journal areas in turn.** Transaction `n` uses area `n & 1`: a commit record in one 512-byte sector, a descriptor (volume serial, number, each target and its CRC32C), then the whole blocks. The order is new data, descriptor and blocks, device flush, commit record, device flush, blocks in place, device flush, superblock. The superblock is in every transaction, as its last block.
- **An area's size** is every bitmap block of the volume, their checksum block, and 64 more (16 on a volume under 32 MiB). No single operation needs more, and neither does a mount repair that touches every group.
- **Recovery** runs before the bitmap is read, and never guesses. A sector is written whole or not at all, so a commit record that fails its checksum is damage and not a cut. The higher of the two numbers is the last commit, because the area it is not in is the only one ever written over. It is owed when the superblock has a lower number, because that block goes to its place last. Then its descriptor and blocks must all agree in two reads in a row, and are written whole.
- **When recovery refuses.** A read error in either area, a damaged record, a damaged last transaction, or a superblock with a higher number than both: nothing is replayed or written. The mount is refused when a commit may be in the journal alone (Q189), and is read-only when none waits there (`ixfs_record_waits`, `ixfs_desc_waits`). The older transaction is never used instead.
- **Failures.** A write that fails before the commit record leaves everything owed, for the next try. A device flush that fails makes the volume read-only: the device may have dropped earlier writes, and a later flush that works says nothing about those. A failure of the commit record or its flush makes the volume read-only. A failure in place after the commit makes it read-only too, with nothing lost: the journal holds it.
- **Room.** A commit runs before an operation that might not fit, before one that needs blocks the last commit still calls used, at a flush, at shutdown, and about every 5 seconds. Every write is split into parts that fit, new data and overwrites alike; each part is whole or absent after a crash.
- **Mount repairs commit first.** The bitmap rule holds only when the committed bitmap covers every block a file owns, so what the mount check marks used is committed before the volume is writable; if that fails it stays read-only.
- **Checksums.** Every block but the superblock, the journal and the checksum table has an entry. A table block holds 1,023 entries and its own CRC32C, seeded with its number. The superblock holds one CRC32C over all the table blocks' own, so an older copy of a table block is caught at mount, which is then read-only. Its own covers all 512 bytes.
- **A failed check** (a mismatch or a missing entry) fails the read. The running transaction is committed when the operation ends, then the volume is read-only.
- **The superblock cannot tear:** its 512 bytes are one sector. A damaged one is not mounted; the copy that repairs it is [TODO-07 section 8](TODO-07-ixfs-advanced-enterprise.md#8-self-healing-metadata).
- **The volume lock refuses its own holder,** as FAT32's does (`fat32_lock`). A log line written under it can drain the disk log back into the same volume; today `mutex_lock` returns, the inner operation runs inside the outer one, and its unlock releases the outer's lock. Refused, the log keeps its cursor and writes the lines at the next flush.
- **Shutdown** commits and closes the volume to writes under one hold of its lock, so no write is acknowledged after the last commit.

**Files:** `src/kernel/fs/ixfs/` (`ixfs_journal.c`, `ixfs_core.c`, `ixfs_alloc.c`, `ixfs_format.c`, `ixfs_ops.c`, `ixfs_fsck.c`), `include/kernel/fs/ixfs.h`, `src/kernel/acpi.c` (shutdown), `src/kernel/klog_disk.c`, `tools/mkfs-ixfs.c`, `tools/ixfs-mount/`

- [x] **Format version 3** from the kernel's formatter and `mkfs-ixfs` alike: two journal areas, a checksum for every block, and one over the checksum table; a version 2 volume mounts read-only, and a device too small for the layout is refused
- [x] **The redo journal**: `ixfs_op_begin()`, `ixfs_op_end()`, `ixfs_commit()` and `ixfs_journal_recover()` in `ixfs_journal.c`; an operation that fails leaves nothing behind, and the old header and `ixfs_txn_*` are gone
- [x] **Every block read is checked** (`ixfs_read_block()`): a mismatch or a missing entry fails the read, what is owed is committed, and the volume is read-only; two swapped listing entries are damage at mount
- [x] **`ixfs_scrub()`** reports every used block that fails its checksum, with its number, and leaves the volume writable
- [x] **Flush reaches the device**: a zero from `vfs_flush()` means a synced commit, and the crash record is now retired durably behind it (`panic_evidence_consume_at()`)
- [x] **Commits nobody asked for**: `ixfs_start_committer()` about every 5 seconds; shutdown and restart commit and close every volume (`ixfs_seal_mounted()`) before the storage closes
- [x] **The disk log's cursors pass only lines on the medium** (`klog_lines_durable()`), for `kernel.log` and `events.jsonl`
- [x] **The volume lock refuses its own holder**: `ixfs_vol_lock()` fails for the thread that holds it, and the operation fails as on an I/O error
- [x] **Host tools on version 3**: `tools/ixfs-mount` reads it with the last commit's blocks laid over their places; it writes nothing (`todo/answers.md` Q186)
    - Writing version 3 from a host -> XREF: `14-host-tools/TODO-02-ixfs-mount.md` §6 (item: "A host writer for version 3 that goes through the volume's journal")
- [x] `mkfs-ixfs` refuses a size or an offset it cannot read whole; `--offset 0x100000` was taken as 0 and replaced the disk image it was to write into (`test_mkfs_takes_no_offset_it_misreads`)
- [x] The mount check counts a version 3 superblock with the wrong journal length as damage, and the host tool reads 128-byte inodes (its mirror was 92 bytes)
- [x] A write that crosses 4 GiB is refused whole; it carried on at the front of the file
- [x] A log chunk that landed only in part passes no line before its flush (`klog_chunks_durable()`)
- [x] A mount goes on from the superblock its journal proves, never from a second read of the disk (`IXFS: a replay goes on from the journal`)
- [x] A lost part of the checksum table fails the reads it covers; a volume whose root folder nothing vouches for is not mounted, and `ixfs_scrub()` checks the table itself
- [x] A failed device flush ends writing (`ixfs_sync()`); a failed write while a damaged volume settles keeps what is owed and tries again
- [x] VirtIO block requests are cut to the device's own limit (`virtio_blk_piece()`)
- [x] A disk log flush holds the file from its first size to its rollback, and copies each ring entry whole (`klog_copy_entry()`)
- [x] The host reader checks every version 3 block and the table; a version number changed by damage opens nothing to writes
- [x] `mkfs-ixfs` writes the superblock last and synced, refuses more than 32 GiB, and fails when a file cannot be copied
- [x] Plan pass after the rebase: a version 3 bitmap whose checksums need a second table block is refused at mount and counted by fsck; a transaction has room for one
- [x] Plan pass after the rebase: a scrub after a commit whose blocks missed their places says it cannot tell, and names no sound block as damaged
- [x] Plan pass after the rebase: the host reader names a checksum table with an older part, and a damaged journal length vouches for no data block
- [x] Round 5: a table of sound blocks that is not the one the superblock names proves nothing: nothing says which block is older
- [x] Round 5: the host reader opens nothing under a damaged superblock, a layout the kernel refuses, or a damaged journal over an older table
- [x] Round 5: the host reader reads no file, folder or inode from the table, the journal or past the last inode, and bounds extent counts and names
- [x] Round 6: with the journal refused, or the superblock damaged, a checksum table with a bad block vouches for nothing, and the volume is not mounted
- [x] Round 6: an extent whose block number passes 32 bits is on no volume; freeing it frees no other file's block (kernel and host reader)
- [x] Round 6: the host reader reads a folder no further than its extents, and changes none it cannot see whole
- [x] Round 6: the host reader refuses version 0, a volume longer than its partition, and each layout `ixfs_bitmap_geometry_ok` refuses
- [x] Round 7: the kernel and the host reader compile one set of rules for a sound layout, journal and transaction (`ixfs_disk.h`), in place of two copies
- [x] Round 7: a block number on no volume is refused before the cache, whose empty slots bear the same number (`IXFS: a block on no volume is not read`)
- [x] Round 7: a host tool that lists the longest folder comes to its end (`test_ixfs_host_tools.py`)
- [x] Rounds 7 to 9 on the order and the failures of the host tool's writes: superseded, the tool has no writer any more (`todo/answers.md` Q186)
- [x] Round 9: tests refuse another block size and a volume with more blocks than a block number reaches
- [x] Round 8: a block with no checksum entry is neither read nor written on a version 3 volume (`IXFS: a block without a checksum entry is refused`)
- [x] Round 8: the shared rules refuse another block size, and the check a volume of more blocks than 32 bits count (`ixfs_layout_sound`)
- [x] Round 9: the superblock and both journal records are used only when two reads agree (`IXFS: an older record hides no commit`)
- [x] Round 10 at `c812eb4f1`: "." and ".." name no file to a delete, a rename or a path, and a lookup of one renames nothing (`IXFS: a dot names no file`)
- [x] Round 10: one wrong read is no damage to the repair pass, the scrub or a read-only recovery (`IXFS: one wrong read is no damage`)
- [x] Round 10: a mount check whose repair is not written whole says the volume is read-only (`IXFS: the mount check says read-only`)
- [x] Round 10: a volume's slot is published by one store with release order and read with acquire order; the unused lock word is gone
- [x] Checksum, refcount, and bitmap tables use kmalloc, refusing to format or mount healthy 16 to 32 GiB IXFS v3 volumes
  - Round 11 at `3f92a7a0a`; fixed in `bcb4c3667`: past one page they are page runs, not the boot heap's 16 MiB (`IXFS: tables of a large volume`).
- [x] Round 11: a full check whose repair missed its places says it failed, and that the volume is read-only (`IXFS: the check repairs or says it failed`)
- [x] ixfs_read_superblock returns success when ixfs_disk_read_twice never gets two matching reads
  - Round 11; fixed in `bcb4c3667`: such a superblock is not mounted (`IXFS: a superblock that never agrees`).
- [x] Round 11: the kernel and the host reader share the rule for which blocks have a checksum (`ixfs_block_has_checksum`)
- [x] Performance pass at `c35456bbf`: a write reserves room for the blocks it touches, and reads no block it replaces whole (`IXFS: a small write costs what it changes`)
- [x] Performance pass: a commit copies only the bitmap blocks that changed, and stops at the last changed table block
- [x] Performance pass: the checksum table is read and formatted sixteen blocks to a request (`IXFS: the checksum table is read in runs`)
- [x] Performance pass: the host reader sums by table, reads a folder block once, and a mounted file is found once, at its open; `mkfs-ixfs` does not search again for its next free block
- [x] Commit: `"ixfs: one redo journal for all metadata, and every block read is checked"`

**Test checkpoint:** a RAM volume loses power at each device write of a create, a growth, a shrink, an unlink, a rename and a write over existing data (a rename that replaces is section 12), with the unsynced writes before the cut kept, lost, reordered and torn at a sector. The same cuts are made after a failed and retried write into a journal area, during a recovery and during a mount repair. After each cut the volume mounts writable, the mount check finds nothing, and the tree is the one before the change or the one after it: the one before for every cut before the commit record is written, the one after for every cut past that record's flush, and between the two whichever the disk kept, whichever area is in use. A second overwrite of a new block that fails, with its cache slot evicted first, leaves the first overwrite's bytes after a flush and a remount. A mount after a finished commit replays nothing. One wrong byte in each kind of block fails the read and the next read of it, and what was owed is on the disk. An older copy of a checksum block mounts read-only, and a read error or a damaged record in the journal replays nothing. A version 2 volume mounts read-only, a volume `mkfs-ixfs` made passes the kernel's check, and the host tool reads one the kernel wrote. Test on: QEMU TCG, QEMU KVM, bare metal.

> **Test runner:** `scripts/debug/kernel/run-fs-tests.bat`; all PASS. Host tools: `python3 -m pytest scripts/tests/test_ixfs_host_tools.py`; 42 PASS, 1 skipped.
> **Notes:**
> - Every change to metadata is one transaction in a redo journal of two areas; the superblock goes to its place last, so its number alone says whether a commit is owed.
> - Every metadata block has a checksum and is read again when it does not meet it; a replay needs two reads that agree.
> - Which disk faults cost nothing, which make the volume read-only and which refuse the mount is written in Q189; no fault writes over good data.
> - The host reader and `mkfs-ixfs` follow the same rules, and every smoke boot has the reader open `C:` as the kernel left it.
> - Docs: `docs/storage/ixfs-core.md` and `docs/host-tools/ixfs-mount.md`.
> - Open: 13 review findings are section 17's, one of them P1 (two contents with one CRC32C and one old read); the costs of single blocks are section 16's.
> **Verified:** 2026-12-26 | commit `fc47bed37` | 120/120 items | build OK | tests 122150 kernel PASS, CI parity 122118 PASS on its second run: in the first the 48 ms bound of the timed-wait test failed on a busy host (03-memory-concurrency/TODO-03 owns it) | boot matrix 51/53 legs PASS; `map:tcg-96M` fails its wallpaper decode for want of one 14 MiB run (03-memory-concurrency/TODO-03 section 3), and `map:abandon-ap` read its 150 ms window as 130 ms once and passed when booted again (timer calibration, 02-kernel-core/TODO-08 section 23)
> **Fallback review:** gemini-4-neon-high read the plan on `f4f945315`: the provider refused it by its content rules; no plan pass followed.
> **Fallback review:** gemini-4-neon-high read the round on `8a0785ed1`: the provider refused it by its content rules; the next one was the fallback's too.
> **Fallback review:** gemini-4-neon-high read the round on `6fb5c9edd`: the provider refused it by its content rules; the next one was the fallback's too.
> **Fallback review:** gemini-4-neon-high read the round on `912083d52`: the provider refused it by its content rules; the next one was the fallback's too.
> **Fallback review:** gemini-4-neon-high read the round on `889c168eb`: the provider refused it by its content rules; the next one was the fallback's too.
> **Fallback review:** gemini-4-neon-high read the round on `c812eb4f1`: the provider refused it by its content rules; the next one was the fallback's too.
> **Fallback review:** gemini-4-neon-high read the round on `3f92a7a0a`: the provider refused it by its content rules; no later round ran.
> **Fallback review:** gemini-4-neon-high read the reconciliation on `3678338e5`: the provider refused it by its content rules; every later reconciliation but the one on `2b1b4e41f` is Astra's.
> **Fallback review:** gemini-4-neon-high read the reconciliation on `2b1b4e41f`: the provider refused it by its content rules; every later reconciliation is Astra's.
> **Quality reviewed:** 2026-12-26 | Astra, 58 passes with a verdict (3 plan, 8 round, 28 performance, 1 completion, 18 reconciliation; nine of them the fallback's) | pass cap 55 and 3 closing passes spent; the last performance and reconciliation passes, both on `fc47bed37`, ended at P2 | what is open is section 17 | scope: kernel-code-quality

- [x] [plan-delivery] One stale host read can hide a durable transaction
  - P2, completion pass at `34624b1e5`, `tools/ixfs-mount/ixfs-core.c:116-124`
  - Fixed: the superblock and both journal records count once two reads of the device in a row agree (`test_one_stale_read_hides_no_commit`). Those reads go past the host's cache since the reconciliation on aecc9e068, below.
- [x] [plan-delivery] An unverifiable root listing can still mount as C:
  - P2, completion pass at `34624b1e5`, `src/kernel/fs/ixfs/ixfs_format.c:510-524`
  - Fixed: a volume whose root folder's first block of names does not read is not taken as `C:` (`ixfs_mount_system`), so an A/B boot fails there, and the loader's own rules choose the slot of the next boot. It still mounts read-only to be looked at, and one that loses a later block keeps the names before it (`IXFS: a table not loaded whole leaves fsck incomplete`).
- [x] [plan-delivery] The host interoperability checkpoint uses a synthetic transaction
  - P3, completion pass at `34624b1e5`, `scripts/tests/test_ixfs_host_tools.py:69-97`
  - Fixed: every healthy smoke boot has the host reader read `C:` as the kernel left it, and a boot that shuts down has to leave a commit it finds (`host_reader_check` in `scripts/test-smoke.sh`).
- [x] [record] Checked host-writer items cite removed behavior and tests
  - P3, completion pass at `34624b1e5`, `todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md:130-137`
  - Fixed: those six items are one now, and the page says the tool only reads.
- [x] [record] The filesystem guide describes the obsolete recovery sequence
  - P3, completion pass at `34624b1e5`, `docs/storage/ixfs-core.md:10-12`
  - Fixed: the guide names the transaction's superblock and both formatters' 256 inodes.

- [x] One stale cache fill can still hide a durable commit
  - P2, reconciliation pass at `aecc9e068`, `tools/ixfs-mount/ixfs-disk.c:184-190`
  - Fixed: the superblock and journal records are read with direct I/O (`disk_read_device`), so no cache answers the second read. Without direct reads the ordinary read stands, and the guide says so (`test_one_stale_read_hides_no_commit`).
- [x] A malformed root can still be published as C:
  - P2, reconciliation pass at `aecc9e068`, `src/kernel/fs/ixfs/ixfs_format.c:552-557`
  - Fixed: `ixfs_mount_system` takes a volume only when its root is a live directory whose own entry its listing gives; the final form is the item on the metadata block, below.
- [x] The smoke reader rejects a sound image on its first stale sector read
  - P3, reconciliation pass at `aecc9e068`, `tools/ixfs-mount/test_ixfs_core.c:45-64`
  - Fixed: the separate read of sector zero is gone; `ixfs_open` judges the superblock.
- [x] The host guide still says no test reads the built system image
  - P3, reconciliation pass at `aecc9e068`, `docs/host-tools/ixfs-mount.md:73`
  - Fixed: the guide names the smoke check and keeps the FUSE front end as untested.

- [x] A metadata block can pass as the root directory listing
  - P2, reconciliation pass at `649e3cdc0`, `src/kernel/fs/ixfs/ixfs_format.c:556-559`
  - Fixed as a class: the mount as C: no longer judges the root by its parts. `ixfs_root_lists` reads the first block of names, which has to open with the root's own entry.
- [x] An oversized root passes validation but exposes zero entries
  - P2, reconciliation pass at `649e3cdc0`, `src/kernel/fs/ixfs/ixfs_format.c:555-559`
  - Fixed: `ixfs_dir_entries` counts in 64 bits for every reader of a folder, the listing, the lookup, the index and the check that a folder is empty before it is deleted.
- [x] Direct I/O failures silently downgrade agreeing reads to cached reads
  - P2, reconciliation pass at `649e3cdc0`, `tools/ixfs-mount/ixfs-disk.c:183-191`
  - Fixed: only EINVAL, a file system without direct reads, goes to the ordinary read; every other failure is one (`test_a_failed_direct_read_is_not_asked_of_the_cache`).
- [x] Reopening the image path can combine two different disk images
  - P2, reconciliation pass at `649e3cdc0`, `tools/ixfs-mount/ixfs-disk.c:151-154`
  - Fixed: the direct handle is opened from the handle already held (`/proc/self/fd`), never by the path (`test_an_image_replaced_while_it_is_opened_is_read_whole_or_not_at_all`).
- [x] The completion record still claims cache eviction
  - P3, reconciliation pass at `649e3cdc0`, `todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md:156`
  - Fixed: that item says what replaced it.

- [x] A later self-entry can validate a metadata-backed root
  - P2, reconciliation pass at `58d2e4d84`, `src/kernel/fs/ixfs/ixfs_ops.c:705-707`
  - Fixed: the root's own entry has to be the folder's first, where both formatters write it.
- [x] A root shortened to its self-entry now passes system mounting
  - P2, reconciliation pass at `58d2e4d84`, `src/kernel/fs/ixfs/ixfs_ops.c:705-707`
  - Fixed: the root has room for itself and its parent; the one-entry case is back in the test beside the empty one.
- [x] Failure to open the direct handle silently disables independent reads
  - P2, reconciliation pass at `58d2e4d84`, `tools/ixfs-mount/ixfs-disk.c:115-121`
  - Fixed: only EINVAL, a file system without direct reads, leaves the image open without that handle (`test_no_direct_handle_is_a_failure_unless_there_are_no_direct_reads`).

- [x] A bitmap matching the self-entry still passes root validation
  - P2, reconciliation pass at `19c359521`, `src/kernel/fs/ixfs/ixfs_ops.c:705-708`
  - Fixed: the block of the root's first names lies in the data area. The test gives the block map the very bytes of the root's entry.
- [x] The completion record promises immediate A/B fallback
  - P3, reconciliation pass at `19c359521`, `todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md:159`
  - Fixed: the record and the comment on `ixfs_mount_system` say that the boot fails and leave the slot of the next one to the loader's rules.

- [x] Next-boot rollback is still incorrectly guaranteed
  - P3, reconciliation pass at `fa0e87d8a`, `src/kernel/fs/ixfs/ixfs_format.c:542-545`
  - Fixed: the record, the comments and the log line of `mount_active_ixfs` leave the slot of the next boot to the loader's rules.
- [x] The check of the root reads one block (performance pass on fa0e87d8a)
  - It scanned the whole folder for an entry that has to stand first; the test counts the reads past it.

- [x] Direct reads make a healthy partition depend on adjacent sectors
  - P2, reconciliation pass at `a21588110`, `tools/ixfs-mount/ixfs-disk.c:193-204`
  - Fixed: the exact bytes are asked for first, the pages around them only where the device takes nothing smaller (`test_a_bad_sector_before_the_partition_is_not_read`).
- [x] The rollback correction leaves conflicting recovery guarantees
  - P3, reconciliation pass at `a21588110`, `src/kernel/fs/partition.c:834-838`
  - Fixed: the comments, the log line and the record leave the slot of the next boot to the loader's rules.

- [x] Direct-read fallback still depends on unrelated sectors
  - P2, reconciliation pass at `c859d5385`, `tools/ixfs-mount/ixfs-disk.c:194-211`
  - Fixed: units of 512, 1,024, 2,048 and 4,096 bytes are tried in turn, so nothing outside the device's own unit is read (same test, three units).
- [x] Rollback comments still assume every failed boot consumes a try
  - P3, reconciliation pass at `c859d5385`, `src/kernel/fs/partition.c:934-939`
  - Fixed: no comment predicts the loader any more; they name its rules (`docs/boot/ab-boot-rollback.md`).

- [x] A bad padding sector can hide a durable journal commit
  - P2, reconciliation pass at `afe03d40d`, `tools/ixfs-mount/ixfs-core.c:102-115`
  - Fixed: the superblock and the commit records are read by their own 512 bytes (`test_a_bad_sector_behind_a_record_takes_nothing_away`).
- [x] The reconciliation record still claims the mount diagnostic names slot tries
  - P3, reconciliation pass at `afe03d40d`, `todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md:216-218`
  - Fixed: that entry says what the code does now.

- [x] An unreadable superblock padding sector prevents boot
  - P1, reconciliation pass at `baf3392ee`, `src/kernel/fs/ixfs/ixfs_format.c:377-388`
  - Fixed: the superblock and the commit records are read by the sectors their 512 bytes lie in, by the mount, the replay and the check (`test_ixfs_bad_sector_behind_a_record`).
- [x] One stale descriptor or payload read still hides a durable commit
  - P2, reconciliation pass at `baf3392ee`, `tools/ixfs-mount/ixfs-core.c:141-148`
  - Fixed as a class, since six passes each named the next read: each reader has one function that asks the device for the volume (`ixfs_read_proved` in the kernel, `read_proved` in the host reader). It takes the length of the structure and its proof, and reads again, four times at most, until the proof holds.
  - Each read of a mount, a lookup and a check in turn fails, gives zeros or gives the disk before the last commit, and nothing is lost (`test_ixfs_any_read_may_go_wrong_once`, `test_any_one_read_may_go_wrong`): a read added without a proof fails there.
- [x] The new section 16 entry understates the superblock failure
  - P3, reconciliation pass at `baf3392ee`, `todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md:542-543`
  - Fixed: the kernel reads no more than the 512 bytes either, so that item is gone.
- [x] A block no read can prove was read four times, one check could ask for the superblock sixteen times, a table block five times, and a scrub summed each block twice
  - P2 twice and P3 twice, performance pass at `da5e2c8d3`
  - Fixed: a block whose sum is lost is asked for once by the kernel and not at all by the host reader, the check judges the superblock inside its four reads, a failed group read counts as one of a table block's four, and a scrub uses the verdict of the read (`test_ixfs_a_bad_block_is_asked_for_four_times`, `test_a_block_with_no_known_sum_is_not_read`).
- [x] A checksum table that did not make the superblock's was read again with a new allowance for each block, and the host reader kept the entries of an earlier turn for a block it then lost
  - P2 twice, performance pass at `087db7214`
  - Fixed: a block's requests are counted over all turns, in both readers, four at most; the superblock's two rounds of four became one (`test_no_table_block_is_asked_for_a_fifth_time`, `test_ixfs_a_bad_block_is_asked_for_four_times`).
- [x] The count was one for the whole table, so one block that read only the fourth time left no second read for another that came back older: the table, and with it the system volume, was not used
  - P1, performance pass at `d6008aa42`
  - Fixed by replacing the retry code: each block has its own count, raised where it is asked for, and stays as it was last read whole once the four are spent; the superblock's sum over all blocks decides (`IXFS: the checksum table is read in runs`, `test_each_table_block_has_its_own_four_reads`).
- [x] A block with its four reads spent made the next turn read each of its fifteen neighbours alone
  - P2, performance pass at `cb3a7bb2d`; the fourth pass in a row with a finding in the retry code, so the code was reduced to one rule
  - Now: in each turn every block that is wanted and has reads left is asked for once, those side by side in one request, in both readers. After a request that gave nothing the runs get shorter (16, 4, 1), so a bad sector costs its own block (`IXFS: the checksum table is read in turns` counts 11 requests a group for mixed failures over four).
- [x] A version 2 checksum table that cannot be read was still asked for to its end
  - P2, performance pass at `22abbf527`: 18,944 requests for the table of a 32 GiB volume, though no part of a version 2 table can be kept
  - Now: in version 2 a request that gives nothing ends its turn and a block with its four reads spent ends the load, after four requests (`IXFS: a version 2 table stops at its first unreadable block`).
- [x] A version 2 load looked at the table from its first block again in every turn
  - P3, performance pass at `afc8b8d0f`; now each turn goes on from the first block that did not come yet.

- [x] A false match during replay loses a committed overwrite
  - P1, reconciliation pass at `afc8b8d0f`, `src/kernel/fs/ixfs/ixfs_journal.c:471-491`
  - Now: the superblock's number alone says whether a commit is owed, and an owed one is written whole (`IXFS: an owed commit is written whole`).
- [x] Recovery still writes unused superblock sectors
  - P1, reconciliation pass at `afc8b8d0f`, `src/kernel/fs/ixfs/ixfs_journal.c:488-491`
  - Now: the superblock is written as it is read, by the sectors it fills, in a commit and in a replay (`IXFS: a bad sector behind a record` commits and replays with one).
- [x] One missing table block suppresses stale-read detection elsewhere
  - P1, reconciliation pass at `afc8b8d0f`, `src/kernel/fs/ixfs/ixfs_core.c:576-592`
  - Now: with a block of the table lost, each of the others has to come the same twice in a row, in both readers (`IXFS: a table with a lost block keeps no older one`).
  - Limit: beside a lost block in the same four, a block has too few reads left to settle a disagreement, and is lost too.
- [x] Failed retries can publish a partially overwritten version 2 cache block
  - P2, reconciliation pass at `afc8b8d0f`, `src/kernel/fs/ixfs/ixfs_core.c:71-81`
  - Now: a read whose last request failed is an error (`IXFS: a failed read leaves no block`). The sweep of single wrong reads has five kinds of them in six states, and compares the whole disk.
- [x] One failed read at a mount wrote a finished commit again
  - P2, performance pass at `bec8a5895`: the decision had two reads, both of which had to agree
  - Now: it has four, and the sweep of wrong reads holds that a commit in its place is not written again.
- [x] A replay wrote neighbouring blocks one by one, and a table block read twice was copied twice
  - P3, the same pass; a replay now uses the writer of the commit, and the test compares the two counts.

- [x] One stale read of a damaged table block can prevent boot
  - P1, reconciliation pass at `b77e98b26`, `src/kernel/fs/ixfs/ixfs_core.c:587-608`
  - Now: when the table does not make its total, a block that did not come the same twice in a row is lost alone, in both readers (`IXFS: a table with a lost block keeps no older one`).
- [x] Conflicting journal targets overwrite the same block and report successful recovery
  - P1, reconciliation pass at `b77e98b26`, `include/kernel/fs/ixfs_disk.h:454-461`
  - Now: `ixfs_transaction_sound`, which both readers use, refuses a transaction that names a place twice.
- [x] A final I/O error erases earlier checksum failures and leaves the volume writable
  - P2, reconciliation pass at `b77e98b26`, `src/kernel/fs/ixfs/ixfs_core.c:73-82`
  - Now: the reads that came whole and wrong are counted apart from the last result (`IXFS: a failed read hides no damage`).
- [x] A damaged version field silently hides a committed rename in the host reader
  - P2, reconciliation pass at `b77e98b26`, `tools/ixfs-mount/ixfs-core.c:325-339`
  - Now: the host reader holds the superblock of every version to its checksum (`test_a_damaged_version_hides_no_commit`).
- [x] The fault model is written down and tested over both readers (`IXFS: one bad block costs no commit`, `IXFS: two faults at once break no promise`)

- [x] An unreadable or damaged journal block for an unplaced commit still mounts the pre-commit volume instead of refusing
  - P2, reconciliation pass at `3678338e5`, `src/kernel/fs/ixfs/ixfs_format.c:450-467`
- [x] A damaged superblock in the kernel still mounts C: without its journal and, on a version bit flip, disables v3 checksums
  - P2, reconciliation pass at `3678338e5`, `src/kernel/fs/ixfs/ixfs_format.c:292-301`
- [x] The new one-bad-block tests mask the unplaced-commit journal refusal defect on both readers
  - P3, reconciliation pass at `3678338e5`, `src/kernel/test/test_ixfs.c:5020-5135`
- [x] Fault-model documentation and TODO record contradict earlier paragraphs in the same files
  - P3, reconciliation pass at `3678338e5`, `docs/storage/ixfs-core.md:11-26`
- [x] The refusal check read a whole device sector into a buffer of 1 KiB on a disk with sectors of 4,096 bytes (performance pass at `0d9d3e628`, P1)
- [x] A journal record that does not read is asked for four times in a recovery, not eight, and the descriptor only when the record does not tell (performance pass at `0d9d3e628`, P2; `IXFS: a damaged journal is judged in few requests`)

- [x] The superblock is written only after a flush of the rest of its commit, so its number proves the commit is in place (reconciliation pass at `780df4916`, P2; `IXFS: the superblock goes to its place last`)
- [x] The model says what a refused mount may have written: nothing over the journal, at most the finished last commit otherwise (reconciliation pass at `780df4916`, P2)
- [x] A replay writes only a transaction that two reads in a row gave alike, and the host reader uses no other (reconciliation pass at `226fb505d`, ended by the provider's filter before a verdict)
  - Any two blocks that end in their own CRC32C have one and the same IXFS checksum, so a single read of what the journal held before met the sums, and the replay wrote it over the newer page
  - Tests: `IXFS: an old read of the journal replays nothing`, `test_one_old_read_of_the_journal_is_told_by_a_second`
- [x] The superblock's number alone says whether the last commit is owed; no block is compared with its place any more (passes at `f402f9cfd` and `c04aa0e31`, P2 and P3)
  - The superblock is written after a flush of all the others, so an equal number proves them placed. Comparing them made one old read of the journal write a finished commit again, or refuse a device that takes no writes.
  - Tests: `IXFS: an old read of the journal replays nothing`, `IXFS: an owed commit is written whole`; the sweeps of faults leave the superblock for last, as a cut does.
- [x] Rejected: a commit record that reads as zeros every time (pass at `780df4916`, P1). It is wrong content twice from one place, outside Q189, and the disk of a power cut before that record looks the same

- [x] Host reader overlays the journal over an already-placed commit, hiding worn or corrupted on-disk blocks
  - P2, reconciliation pass at `2b1b4e41f`, `tools/ixfs-mount/ixfs-core.c:205-239`
  - Now: a commit in its places is read from there (`test_one_bad_block_costs_what_stands_in_it`).
- [x] Kernel formatter leaves journal descriptor blocks uncleared, causing false mount refusals on reused disks
  - P2, reconciliation pass at `2b1b4e41f`, `src/kernel/fs/ixfs/ixfs_format.c:168-174`
  - Now: a format clears the record and the descriptor of both areas (`IXFS: a format empties the journal`).
- [x] `ixfs_desc_waits` classifies damaged or erased descriptors as "no commit waiting" instead of waiting
  - P2, reconciliation pass at `2b1b4e41f`, `include/kernel/fs/ixfs_disk.h:443-451`
  - Now: only the descriptor of the commit before the last, or none before commit 2, says that nothing waits; the same test holds each case.
- [x] Section 1 Approach text and rejection bullet in TODO-06 contradict the newest repairs
  - P3, reconciliation pass at `2b1b4e41f`, `todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md:97-99`

- [x] FUSE can return zero-filled data after a failed block read
  - P1, reconciliation pass at `7d6347d88`, `tools/ixfs-mount/ixfs-fuse-linux.c:183-187`
  - Now: `ixfs_read_data` gives all it was asked for or fails (`test_a_read_gives_all_it_was_asked_for_or_fails`).
- [x] The production host mount accepts an unreadable root inode
  - P2, reconciliation pass at `7d6347d88`, `tools/ixfs-mount/ixfs-core.c:395-414`
  - Now: `ixfs_open` reads the root folder's inode and refuses a volume without it.
  - P3 of the performance pass at `7d6347d88`, also settled: a finished transaction is read once, not twice, before it is dropped.

- [x] One stale directory read can permanently undo a committed rename
  - P1, reconciliation pass at `451d25952`, `src/kernel/fs/ixfs/ixfs_core.c:284-305`
  - Now: a block with the checksum of every block that ends in its own CRC32C is read until two reads agree, in the kernel and in the host reader (`IXFS: an old read of a sealed block`). File data read in runs waits for the new checksum in TODO-07 section 8.
- [x] Rejected: Replay accepts a transaction that contradicts its own checksum table
  - P1, reconciliation pass at `451d25952`, `include/kernel/fs/ixfs_disk.h:484-497`
  - No power cut, disk fault or kernel writer makes one, so it is outside Q189. Whoever makes such an image can put the same bytes in their place with matching sums. A refusal here would only add a way to lose a good volume.
- [x] Host root validation can accept a different directory as the volume root
  - P2, reconciliation pass at `451d25952`, `tools/ixfs-mount/ixfs-core.c:418-423`
  - Now: `ixfs_open` takes inode 1 alone, as the kernel does (`test_an_inode_no_kernel_writes_is_not_read`).
- [x] A damaged extent map still produces a successful zero-filled read
  - P2, reconciliation pass at `451d25952`, `tools/ixfs-mount/ixfs-core.c:606-613`
  - Now: `ixfs_read_inode` refuses an inode the kernel's check would call damaged (`inode_sound`).
- [x] FUSE silently resolves long paths to a different file
  - P2, reconciliation pass at `451d25952`, `tools/ixfs-mount/ixfs-fuse-linux.c:50-54`
  - Now: `ixfs_resolve` walks the path whole, whatever its length (`test_a_path_of_any_length_names_its_own_file`).

---

## 2. Extended Inode v3

**Release:** 1

> **Version (2026-12-22, `todo/answers.md` Q172):** the redo journal and the metadata checksums of section 1 are format version 3, so this inode is version 4: read "version 3" and "v3" below as 4, and "v2" as version 3.

Grow inode from 128 → 256 bytes. Add 10 new Win32-compatibility fields. Bump `IXFS_VERSION → 3`. Mount v2 volumes read-only with a clear error log.

**Files:** `include/kernel/fs/ixfs.h` (extend inode struct + version), `src/kernel/fs/ixfs/ixfs_inode.c`, `ixfs_format.c`, `ixfs_core.c` (version check at mount)

> [!NOTE]
> v3 inode must remain 256 bytes and packed. New fields (filling the 128-byte gap from 128→256): `uint32_t i_win32_attrs` (Win32 attribute flags), `uint64_t i_crtime` + `uint32_t i_crtime_ns` (creation time, separate from `i_ctime` change time), `uint32_t i_mtime_ns` (ns precision for `i_mtime`), `uint32_t i_security_id` (security descriptor ref), `uint32_t i_ads_first` (first ADS stream inode), `uint8_t i_compress_type`, `uint8_t i_encrypt_key_id`, `uint8_t i_flags` (sparse, immutable, append-only), `uint8_t i_reserved1`, `uint8_t i_file_id[16]` (UUID), `uint32_t i_ea_block`. Total new bytes: 4+8+4+4+4+4+1+1+1+1+16+4 = 52 bytes + 76 bytes padding/reserved = 128 bytes added. Verify `sizeof(struct ixfs_inode) == 256` at compile time with `_Static_assert`.

- [ ] Add all 10 new fields to `struct ixfs_inode`; add 76 bytes `i_reserved[76]` pad; add `_Static_assert(sizeof(struct ixfs_inode) == 256, "ixfs_inode must be 256 bytes")`
- [ ] Update `#define IXFS_VERSION 3`; update `IXFS_INODES_PER_BLOCK` → will now compute as `4096 / 256 = 16`
- [ ] Mount check: in `ixfs_init()`, if `sb.s_version == 2`: log `[IXFS] v2 volume mounted read-only (upgrade with ixfs_upgrade_v3)`; set `vol->read_only = 1`; return handle. If `sb.s_version < 2` or `> 3`: return error.
- [ ] Zero-init all new fields in `ixfs_inode_create()` (no garbage in new slots)
- [ ] `ixfs_vfs_set_attr` keeps hidden, system and the other Win32 attributes in `i_win32_attrs`; a v2 inode keeps read-only alone, as its write bits, and refuses the rest
- [ ] Update `ixfs_format()` to write v3 superblock with `s_version = 3`
- [ ] `_Static_assert(sizeof(struct ixfs_inode) == 256, ...)` -- compile-time guard
- [ ] Update `vfs_init()` to return `boot_result_t` instead of `void` -- moved from TODO-01 §8
- [ ] Commit: `"ixfs: v3 inode -- 256B, 10 Win32 fields, IXFS_VERSION=3, v2 read-only mount"`

## 3. Case-Insensitive Paths

**Release:** 1

Replace `ixfs_strcmp()` with `ixfs_name_cmp()` in all directory lookups. Fold lowercase before FNV1a hash. Add `IXFS_MOUNT_CASE_SENSITIVE` per-mount override.

**Files:** `src/kernel/fs/ixfs/ixfs_internal.h` (extend), all `ixfs_*.c` files that call `ixfs_strcmp`

> [!NOTE]
> ASCII fold table: characters `A–Z (0x41–0x5A)` map to `a–z (0x61–0x7A)`; all other bytes unchanged. Apply fold *only* in comparison and hash functions -- do not modify the stored filename on disk; preserve the original case in `d_name`. `IXFS_MOUNT_CASE_SENSITIVE` flag in `ixfs_volume.flags`: when set, use byte-exact compare (for POSIX compatibility). Future: Unicode NFC normalization via `ixfs_unicode.c` (separate TODO; document as planned here).

- [ ] `ixfs_name_cmp(const char *a, const char *b)`: ASCII fold both; return 0 if equal (case-insensitive by default)
- [ ] `ixfs_name_hash(const char *name)`: fold to lowercase before FNV1a hash; same hash for `"Foo"` and `"foo"`
- [ ] Replace all `ixfs_strcmp()` calls in directory lookup paths (`ixfs_dir_lookup`, `ixfs_dir_find_entry`, etc.) with `ixfs_name_cmp()`
- [ ] Add `IXFS_MOUNT_CASE_SENSITIVE (1 << 0)` to `ixfs_volume.mount_flags`; if set: use `ixfs_strcmp()` instead
- [ ] `ixfs_name_cmp` is also used by `vfs_probe()` (TODO-03 §1) IXFS identification -- verify probe still works after change
- [ ] Add to `ixfs_test.c`: create file `"Hello.txt"`, open `"hello.txt"` → same inode; open `"HELLO.TXT"` → same inode; commit `"ixfs: case-insensitive dir lookup -- ixfs_name_cmp, FNV1a fold, per-mount override"`
- [ ] Names in every script: compare and hash fold through `src/kernel/nt/nls_cp.c` (the fold FAT32 and the VFS use), so a Cyrillic name opens in another case in a linear and an indexed directory. XREF: 02-kernel-core/TODO-12 §48
- [ ] Two existing entries equal under the fold: lookup, unlink and rename pick the same one, an exact spelling wins, and a destructive call on an ambiguous name refused; tested with two files of different data above and below `IXFS_HASH_THRESHOLD`
- [ ] Rename refuses a destination another entry already holds under the fold (a case-only rename of the same entry is allowed), under the volume lock; the hash drop on rename shipped in 02-kernel-core/TODO-12 §48
- [ ] A native rename reaches IXFS: a file on C: renamed by its open handle (`src/kernel/nt/nt_file.c`), tested in a linear and an indexed directory; the parent link shipped in 02-kernel-core/TODO-12 §48

## 4. Alternate Data Streams (ADS)

**Release:** 1

Implement ADS via the `i_ads_first` inode chain. Support `filename:streamname` path syntax in `vfs_open()`. Implement `FindFirstStreamW`/`FindNextStreamW` enumeration.

**Files:** `src/kernel/fs/ixfs/ixfs_ads.c` (new), `include/kernel/fs/ixfs.h` (extend), `src/kernel/fs/vfs.c` (path parser)

> [!NOTE]
> Stream inode: same `struct ixfs_inode` with `i_mode` type bits set to `IXFS_S_STREAM (0xA000)`. The primary file inode's `i_ads_first` points to the first stream inode; subsequent streams chain via `i_ads_first` (used as `i_ads_next` for stream inodes). Well-known streams: `"Zone.Identifier"` (Internet Zone mark), `"$OBJECT_ID"` (object ID stream mirror). `DeleteFile` on the primary inode must cascade-delete all stream inodes. Path syntax: `"C:\foo.txt:Zone.Identifier"` -- VFS parser splits on `:` (second occurrence; first is drive letter).

- [ ] `IXFS_S_STREAM 0xA000` -- add to `i_mode` type constants; `ixfs_is_stream(inode)` helper
- [ ] `ixfs_ads_create(vol, parent_inode_num, stream_name)` → create stream inode; set `i_mode = IXFS_S_STREAM`; append to `i_ads_first` chain
- [ ] `ixfs_ads_open(vol, parent_inode_num, stream_name)` → walk `i_ads_first` chain; match `stream_name` against stream inode's `d_name` (stored in inline data or extent); return stream inode number
- [ ] VFS path parser: in `vfs_open()`, after drive-letter split, check for second `:` in path component; if found: open parent, call `ixfs_ads_open()`; if stream not found and create flag: `ixfs_ads_create()`
- [ ] Cascade delete: in `ixfs_unlink()`, before freeing the primary inode, walk `i_ads_first` chain; free each stream inode and its data
- [ ] `FindFirstStreamW(path, infoLevel, &data)`: open inode; return first entry `"::$DATA"` (primary stream); then walk `i_ads_first` chain returning `":stream_name:$DATA"` entries; return `FIND_STREAM_DATA`
- [ ] `FindNextStreamW(hFind, &data)`: continue stream chain walk
- [ ] Add to `ixfs_test.c`: write `"foo.txt:Zone.Identifier"`, read back; `FindFirstStreamW` enumerates both; delete primary → streams gone
- [ ] Commit: `"ixfs: ADS -- i_ads_first chain, filename:stream path, cascade-delete, FindFirstStreamW"`

## 5. Security Descriptors

**Release:** 1

Implement a hash-deduped security descriptor table in IXFS reserved inodes. Map each file to a table entry via `i_security_id`. Implement `GetFileSecurity`/`SetFileSecurity`. Inherit parent DACL on create.

**Files:** `src/kernel/fs/ixfs/ixfs_security.c` (new), `include/kernel/fs/ixfs.h` (extend)

> [!NOTE]
> SD table: reserved inode range (e.g., inodes 8–15 reserved for metadata). SD table inode stores an array of `{ uint32_t sd_hash; uint32_t sd_size; uint8_t sd_data[...]; }` entries appended to a data block chain. `i_security_id` in the v3 inode is the index into this table. Default SD at format time: Everyone:Full-Control (same binary format as NTFS `$Secure`). Parent DACL inheritance: when creating a file, if parent dir has a DACL with `CONTAINER_INHERIT_ACE` or `OBJECT_INHERIT_ACE` flags, propagate those ACEs to the child's DACL. Wire into `SeAccessCheck` (→ XREF: `10-platform-services`).

- [ ] `ixfs_sd_table_init(vol)`: at mount, find/create SD table inode; load existing entries into in-memory cache `vol->sd_cache[]` (up to 256 entries)
- [ ] `ixfs_sd_write(vol, sd_buf, sd_len, &sd_id)`: CRC32C hash SD; scan cache for dup; if not found: append to table inode data; assign new `sd_id`; return `sd_id`
- [ ] `ixfs_sd_read(vol, sd_id, buf, max_len)` → copy from cache; return length
- [ ] Default SD: Everyone:Full-Control -- written to table at format time; `sd_id = 0`; used for all newly created files unless parent inheritance applies
- [ ] Parent DACL inheritance: in `ixfs_create()`, read parent `i_security_id` → get parent SD; if DACL contains inheritable ACEs → build child SD; call `ixfs_sd_write()`; set `child->i_security_id`
- [ ] `GetFileSecurity(path/handle, SECURITY_INFORMATION, buf, len, &needed)` → `ixfs_sd_read(vol, fo->VfsNode->i_security_id, buf, len)`
- [ ] `SetFileSecurity(path/handle, SECURITY_INFORMATION, sd_buf)` → `ixfs_sd_write(vol, sd_buf, len, &new_id)` → update `i_security_id` in inode on disk
- [ ] Commit: `"ixfs: security descriptors -- hash-deduped SD table, i_security_id, GetFileSecurity, DACL inherit"`

## 6. Hard Links

**Release:** 1

Implement `CreateHardLink`: add a directory entry to the same inode, increment `i_links`. On last unlink, cascade-free ADS chain and security descriptor reference.

**Files:** `src/kernel/fs/ixfs/ixfs_inode.c` (extend), `src/kernel/win32/hardlink.c` (new)

> [!NOTE]
> `i_links` already exists in the v2 inode and is incremented/decremented by `ixfs_link`/`ixfs_unlink`. This section wires the Win32 API and verifies the cascade-free path: on `i_links` reaching 0, the inode free sequence must be: (1) free all ADS stream inodes (§4); (2) decrement security descriptor refcount (§5) -- if refcount → 0, free SD table entry; (3) free data extents; (4) free inode itself. `GetFileInformationByHandle.nNumberOfLinks` must return `i_links`.

- [ ] Verify `ixfs_link(vol, inode_num, new_dir, new_name)`: creates dir entry pointing to existing inode, increments `i_links`, journals both changes
- [ ] Verify `ixfs_unlink(vol, dir, name)`: decrements `i_links`; if `i_links > 0`: only remove dir entry; if `i_links == 0`: cascade-free ADS → SD ref → extents → inode
- [ ] `CreateHardLinkW(lpNewFileName, lpExistingFileName, lpSecAttr)` → resolve both paths to drive/dir; call `ixfs_link()`; return TRUE/FALSE
- [ ] `GetFileInformationByHandle(hFile, &info)`: set `info.nNumberOfLinks = inode->i_links`
- [ ] Add to `ixfs_test.c`: create file; hard-link; verify `i_links == 2`; delete one → `i_links == 1`, data intact; delete other → inode freed, ADS chains gone
- [ ] Commit: `"ixfs: hard links -- CreateHardLink, i_links refcount, cascade-free on last unlink"`

## 7. Symbolic Links + Reparse Points

**Release:** 1

Implement `IXFS_S_SYMLINK` inode type. Store target path in inline data (≤48 B) or extents. Resolve symlinks in VFS path traversal with max-8-hop guard. Implement `CreateSymbolicLink`.

**Files:** `src/kernel/fs/ixfs/ixfs_symlink.c` (new), `src/kernel/fs/vfs.c` (path traversal extension)

> [!NOTE]
> Symlink inode: `i_mode` type = `IXFS_S_SYMLINK (0xA001)`. Target path stored in inode inline data (up to 48 bytes without extents) or in a single extent block for longer paths (up to 255 bytes). `CreateSymbolicLink` with `SYMBOLIC_LINK_FLAG_DIRECTORY (0x1)` creates a symlink that points to a directory target. In VFS path traversal: after `finddir()` returns a node with `S_ISLNK` mode, read the target path, substitute it in the remaining traversal path, increment hop count; if hop count > 8: return `STATUS_REPARSE_LOOP` (maps to `WSAELOOP`).

- [ ] `IXFS_S_SYMLINK 0xA001` in `i_mode` type constants; `ixfs_is_symlink(inode)` helper
- [ ] `ixfs_symlink_create(vol, dir, link_name, target_path)`: create symlink inode; store target in inline data if `len ≤ 48` else in extent
- [ ] `ixfs_symlink_read(vol, inode_num, buf, max)`: read target path from inline or extent
- [ ] VFS path traversal: after resolving a path component to a symlink inode, read target; if absolute: restart from drive root; if relative: prepend current dir; increment `hop_count`; if `hop_count > 8`: `STATUS_REPARSE_LOOP`
- [ ] `CreateSymbolicLinkW(lpSymlink, lpTarget, dwFlags)`: call `ixfs_symlink_create()`; set `IXFS_S_SYMLINK`; if `SYMBOLIC_LINK_FLAG_DIRECTORY`: verify target is a dir
- [ ] `GetFileAttributesW` on symlink: follow by default; `FILE_FLAG_OPEN_REPARSE_POINT` in `CreateFile` → open the symlink inode itself without following
- [ ] `ReadLink(path)` → `ixfs_symlink_read()`; exposed as `FSCTL_GET_REPARSE_POINT` ioctl (returns REPARSE_DATA_BUFFER with `SYMLINK_REPARSE_TAG`)
- [ ] Commit: `"ixfs: symbolic links -- IXFS_S_SYMLINK, inline/extent target, 8-hop guard, CreateSymbolicLink"`

## 8. Extended Attributes

**Release:** 1

Implement EA block referenced by `i_ea_block`. Pack EA entries (name+value). Implement `NtQueryEaFile`/`NtSetEaFile`. Support WSL interop EAs (`LXATTRB`, `LXUID`, `LXGID`).

**Files:** `src/kernel/fs/ixfs/ixfs_ea.c` (new), `include/kernel/fs/ixfs.h` (extend), `src/kernel/sched/syscall.c` (extend)

> [!NOTE]
> EA entry format (packed): `uint8_t NextEntryOffset (4)`; `uint8_t Flags`; `uint8_t EaNameLength`; `uint16_t EaValueLength`; `char EaName[EaNameLength+1]`; `uint8_t EaValue[EaValueLength]`. EA block is a single 4 KiB block at `i_ea_block`; total EA size ≤ 64 KiB (overflow: chain multiple blocks, same extent mechanism). WSL EAs: `"LXATTRB"` (struct containing `st_mode`, `st_uid`, `st_gid`, etc.); `"LXUID"` (UID); `"LXGID"` (GID) -- written by WSL when accessing IXFS-native files.

- [ ] `ixfs_ea_read(vol, inode, ea_name, buf, max_len)`: load `i_ea_block`; walk packed entries; find by name (case-insensitive); copy value to buf
- [ ] `ixfs_ea_write(vol, inode, ea_name, value, value_len, flags)`: load EA block (or alloc if `i_ea_block == 0`); find existing entry → overwrite; if not found: append; if block full: error `STATUS_BUFFER_OVERFLOW` (multi-block EA deferred to TODO-07)
- [ ] `ixfs_ea_delete(vol, inode, ea_name)`: zero out entry (set `EaNameLength = 0`); pack remaining entries
- [ ] `NtQueryEaFile(handle, IoStatus, buf, len, ReturnSingleEntry, EaList, EaListLen, EaIndex, RestartScan)` → `ixfs_ea_read()`; fill `FILE_FULL_EA_INFORMATION` records
- [ ] `NtSetEaFile(handle, IoStatus, buf, len)` → parse `FILE_FULL_EA_INFORMATION` records; call `ixfs_ea_write()` for each
- [ ] WSL interop: `"LXATTRB"` read → translate to Unix `stat` mode bits; write → update `i_mode` permission bits to match
- [ ] Commit: `"ixfs: extended attributes -- EA block, NtQueryEaFile/NtSetEaFile, LXATTRB/LXUID/LXGID"`

## 9. Object IDs

**Release:** 1

Assign a 16-byte UUID to each file in `i_file_id`. Maintain an in-memory `objid → inode` hash table rebuilt on mount. Implement `FSCTL_CREATE_OR_GET_OBJECT_ID`, `FSCTL_DELETE_OBJECT_ID`, and `OpenFileById`.

**Files:** `src/kernel/fs/ixfs/ixfs_objid.c` (new), `src/kernel/fs/vfs.c` (extend `vfs_ioctl`)

> [!NOTE]
> UUID generation: use `hwrng_read()` (→ XREF: `04-drivers-hardware/TODO-04-security-hardware.md §2`) for 16 random bytes. Fall back to hash of (`volume_serial`, `inode_number`, `creation_time`) if hwrng not available. Hash table: `objid_ht[256]` keyed by `objid[0] ^ objid[1]` (simple XOR bucket); entries are `{ uint8_t id[16]; uint32_t inode; }`. Rebuild on mount by scanning all inodes with non-zero `i_file_id`. Object IDs persist across rename/move on the same volume; they are invalidated (zeroed) on cross-volume copy.

- [ ] `ixfs_objid_assign(vol, inode)`: if `i_file_id` is all-zero: generate UUID; write to inode; insert into hash table
- [ ] `ixfs_objid_lookup(vol, id[16], &inode_num)`: XOR-bucket hash lookup; compare 16-byte id; return inode number
- [ ] Rebuild on mount: `ixfs_objid_rebuild(vol)`: iterate all allocated inodes; for each with non-zero `i_file_id`: insert into hash table
- [ ] `FSCTL_CREATE_OR_GET_OBJECT_ID`: if `i_file_id` zero → call `ixfs_objid_assign()`; return `FILE_OBJECTID_BUFFER { ObjectId[16], BirthVolumeId[16], BirthObjectId[16], DomainId[16] }`
- [ ] `FSCTL_DELETE_OBJECT_ID`: zero out `i_file_id` in inode; remove from hash table
- [ ] `FSCTL_SET_OBJECT_ID`: set custom ID (must not conflict with existing)
- [ ] `OpenFileById(hVol, FILE_ID_DESCRIPTOR, access, share, ...)`: extract 16-byte ID; `ixfs_objid_lookup()`; open inode directly; return file handle
- [ ] Commit: `"ixfs: object IDs -- i_file_id UUID, objid hash table, FSCTL_CREATE_OR_GET_OBJECT_ID, OpenFileById"`

## 10. Format Tool v3

**Release:** 1

Upgrade `ixfs_format()` to emit a v3 superblock: 256-byte inodes, security descriptor table region, encryption key table region, backup superblock, USN journal region, quota table region.

**Files:** `src/kernel/fs/ixfs/ixfs_format.c` (extend), `include/kernel/fs/ixfs.h` (extend superblock)

> [!NOTE]
> v3 volume layout: sector 0–7 (VBR/reserved); block 0: superblock v3; block 1: inode allocation bitmap; block 2–N: inode table (256B inodes, `IXFS_INODES_PER_BLOCK = 16`); block N+1–M: data block bitmap; block M+1: SD table inode (inode 9); block M+2: encryption key table (inode 10, empty); block M+3: USN journal region (inode 11, 1 MiB default); block M+4: quota table (inode 12, empty); last block: backup superblock. Configurable format options: `inode_count`, `journal_size_mib`, `volume_label[64]`, `feature_flags` (compression, dedup, encryption -- bitmask in superblock, features not yet implemented).

- [ ] Add to superblock: `uint64_t s_sd_table_inode`, `uint64_t s_key_table_inode`, `uint64_t s_usn_journal_inode`, `uint64_t s_quota_table_inode`, `uint32_t s_feature_flags`, `uint8_t s_volume_label[64]`, `uint64_t s_backup_sb_block`; bump `s_version = 3`
- [ ] `ixfs_format_v3(blkdev, label, inode_count, journal_mib, feature_flags)`: compute layout; write superblock v3; create reserved inodes 0–15 (0=root, 8=SD table, 9=key table, 10=USN journal, 11=quota, 12=object ID table); write default SD (Everyone:Full-Control) to SD table inode; write backup superblock to last block
- [ ] Wire to `diskpart format fs=ixfs label=<str> quick`: calls `ixfs_format_v3(dev, label, default_inodes, 4, 0)`
- [ ] `default_inodes` scales with the volume, one per 16 KiB as ext4 does, in `ixfs_format` and `tools/mkfs-ixfs.c` alike; today `IXFS_DEFAULT_INODES` is 256 in the kernel and 128 in `mkfs-ixfs`
  - C: is made by `mkfs-ixfs`: 126 free inodes before the image's own files, so a folder of 65 (the hash-index threshold) cannot be made; XREF 02-kernel-core/TODO-12 section 48
  - Test: rename an open file in a hash-indexed folder; the new name is found, the old one is not (`ixfs_rename` drops the index)
- [ ] Wire to Disk Manager GUI "Format → IXFS" dialog: same call with user-specified label and optional flags
- [ ] `ixfs_format()` (old v2 entry point): call `ixfs_format_v3()` with defaults; maintain backward-compatible signature
- [ ] Commit: `"ixfs: format v3 -- 256B inodes, SD/key/USN/quota regions, backup superblock, feature flags"`

## 11. Parity Gate

**Release:** later

Verify that after §1–10, IXFS matches NTFS on all Win32 compatibility features. Run the full `ixfs_test.c` suite and `bash scripts/build.sh clean run`.

**Files:** `src/kernel/fs/ixfs/ixfs_test.c` (extend), `bash scripts/build.sh`

- [ ] Extend `ixfs_test.c` with Win32-compat tests: ADS create/read/delete/enumerate; hard link create/verify/cascade-free; symlink create/follow/loop-guard; EA write/read/delete; object ID assign/lookup/persist-across-rename; case-insensitive dir lookup
- [ ] `ixfs_format_v3` test: format 128 MiB ramdisk; verify layout (inode size=256, SD table inode exists, backup SB at last block)
- [ ] Security descriptor test: create file; `GetFileSecurity` returns Everyone:Full-Control; `SetFileSecurity` with custom SD; read back matches
- [ ] `bash scripts/build.sh clean` → `tail -1 build/build.log` → `=== BUILD OK ===`
- [ ] Boot QEMU → C: (IXFS v3): all kernel subsystems mount correctly; `ixfs_test.c` suite runs and logs `[IXFS-TEST] All tests PASS`
- [ ] Commit: `"ixfs: Win32 compatibility complete -- ADS, SD, hard links, symlinks, EAs, ObjectIDs, v3 format"`

---

## 12. IXFS Volume Basics

**Release:** 1

> **Spawned-by:** §1 (split)

What is left of the pass over the subsystems that is neither crash safety, extents nor snapshots: each part checked against its description, and four gaps callers meet.

- [ ] **Doc fixes** in `ixfs.h`: the header comments say extent tree, 256-byte directory entries and 16 a block; commit `"ixfs: fix stale header comments"`
- [ ] **Superblock**: verify `s_magic == IXFS_MAGIC (0x49584653)`, `s_version == 2`, CRC32C field, layout fields (`s_inode_table_block`, `s_bitmap_block`, `s_root_inode`); commit `"ixfs: verify superblock -- magic, version, CRC32C, layout"`
- [ ] IXFS mounts more than one volume: `ixfs_init` and `ixfs_get_root` keep one global volume, so a test cannot mount its own
  - Then the 02-kernel-core/TODO-12 section 48 rename and spelling tests move off C: onto a mounted fixture (XREF: TODO-12 section 49 reconciliation 4).
- [ ] **Block allocator**: bitmap ops (set/clear/find-free), group hints, locality-aware alloc, flush on unmount; commit `"ixfs: verify block allocator -- bitmap, group hints, locality, flush"`
- [ ] **Inode table**: 128B packed, 4 inline extents, overflow block, timestamps, `i_links`; clarify `i_ctime` is *creation* time (not POSIX "change" time) in comment; commit `"ixfs: verify inode table -- 128B, extents, timestamps, i_ctime=creation"`
- [ ] **VFS callbacks**: `ixfs_ops.c` -- all 14 ops, dir entries, mount sequence; verify cross-directory rename works; commit `"ixfs: verify VFS callbacks -- all 14 ops, cross-dir rename"`
- [ ] **Reject over-length names**: create and rename now refuse a name of `IXFS_MAX_NAME` bytes or more (`ixfs_name_storable`, 02-kernel-core/TODO-12 §48); left: a name-too-long status, not a bare -1. XREF: TODO-12 §13.
- [ ] **`ixfs_rename` honours `VFS_RENAME_REPLACE_EXISTING`**: it refuses the flag outright (`ixfs_ops.c`), so nothing on `C:` can publish atomically through a temporary file.
  - `test_vfs_rename_replace_ixfs_rejects` pins today's refusal and must change with this. Do not fall back to unlink-then-rename, which loses the old file on a crash between the two. Waiting on it: `01-boot-platform/TODO-29` §20 (item: "C:\ fallback for `boot-trend.json`").
- [ ] Commit: `"ixfs: volume basics checked; more than one volume mounts, and a rename can replace"`

**Test checkpoint:** two IXFS volumes are mounted at once and a write to one never shows in the other; a name one byte too long is refused with its own status; a rename over an existing file leaves the old or the new file after a cut, never neither. Test on: QEMU TCG, QEMU KVM, bare metal.

---

## 13. Extents Past the Inode

**Release:** 1

> **Spawned-by:** §1 (split)

A file or folder is refused its fifth run of blocks, so a fragmented one stops growing.

- [ ] **Extent engine**: block mapping, overflow extents, inline data ≤48 B, extent merging; commit `"ixfs: verify extent engine -- block map, overflow, inline data, merge"`
    - Known gap (2026-12-15, font planning): `src/kernel/fs/ixfs/ixfs_extent.c` refuses a fifth run of blocks, so a fragmented folder or file stops growing. Write the overflow extents, and test a folder that grows to 4,000 entries on a fragmented volume (`C:\Impossible\Fonts`, `08-graphics-ui/TODO-02` §15)
- [ ] Commit: `"ixfs: a file grows past four extents"`

**Test checkpoint:** a folder grows to 4,000 entries and a file to 100 runs on a fragmented volume; both read back whole after a remount and after a cut at each write of the growth. Test on: QEMU TCG, QEMU KVM, bare metal.

---

## 14. Block Reference Counts and Snapshots

**Release:** later

> **Spawned-by:** §1 (split)

Counts live in memory and drift from the disk, so snapshots refuse (`todo/answers.md` Q94).

- [ ] **CoW + snapshots**: per-block refcount table (`ixfs_refcount_init`), `ixfs_cow_block`, snapshot create/restore/delete, max 8 snapshots; commit `"ixfs: verify CoW/snapshot -- refcount, cow_block, 8-snapshot limit"`
  - The table on disk holds `IXFS_REFCOUNT_BLOCKS` (2) blocks, 8192 entries, while `ixfs_refcount_load` sizes it to the volume: a count past block 8191 lives only in memory and is lost at unmount; size the region from the volume at format, or rebuild the rest from ownership at mount. XREF: 02-kernel-core/TODO-12 section 51 (the repair tool reconciles only the kept entries)
    - State since 2026-12-03 (bootloader error recovery round 54, `todo/answers.md` Q94): snapshot create, restore and delete refuse, and a volume carrying a snapshot mounts read-only; `ixfs_cow_block` stays.
    - Still owed here: a live reference counted from allocation, truncate and unlink releasing only that reference, a durable backup before a snapshot is published, a staged restore, and a crash test.
    - A block taken from the free pool gets count 1 in memory only (`ixfs_take_block`); the stored table is written at format and never again, so a remount restores a stale count and the next overwrite copies the block. Persist the count with the mapping, or rebuild counts from ownership at a writable mount (02-kernel-core/TODO-35 section 10 reconciliation at `02a236a3a`)
- [ ] Commit: `"ixfs: reference counts are kept with the mapping, and snapshots work again"`

**Test checkpoint:** a count past block 8191 survives a remount; a snapshot taken, changed under and restored gives back every byte, also after a cut at each write. Test on: QEMU TCG, QEMU KVM, bare metal.

---

## 15. Space a Crash Leaked

**Release:** 1

> **Spawned-by:** §1 (split)

A volume written before the redo journal can hold space nothing owns.

- [ ] Recovery gives back what a crash leaked: blocks marked with no owner, inodes no folder names, and names with no file behind them
  - The mount check and the repair tool free nothing today (`todo/answers.md` Q166, Q167); each is freed only once recovery can prove it, and an inode holding data goes under a found folder. <- XREF: 02-kernel-core/TODO-12-native-api-ssdt.md §51
- [ ] Commit: `"ixfs: recovery gives back space nothing owns"`

**Test checkpoint:** a volume with each kind of leak is repaired, its free counts match its bitmap, and the found folder holds every inode that had data. Test on: QEMU TCG, QEMU KVM, bare metal.

---

## 16. File Data Moves in Runs

**Release:** 1

> **Spawned-by:** §1 (review)

> **User impact:** copying or opening a large file is slower than on Windows or Linux: every 4 KiB is a request of its own, and a scrub stops every other user of the volume until it ends.

The performance pass of section 1 at `c35456bbf` counted these; the journal already writes in runs (`ixfs_run_write`).

- [ ] A sequential read asks for up to sixteen neighbouring blocks at once, checks each, and copies it straight to the caller (`ixfs_file_read`)
  - A 1 GiB file takes 262,144 requests today and 16,384 then; what the journal holds still comes first, and holes and a read that ends early answer as before.
- [ ] New data leaves the cache in runs of neighbouring blocks, at an eviction and at a commit (`ixfs_cache_flush`)
  - A run that fails stays owed, and data still reaches the disk before the journal names it.
- [ ] A live scrub reads runs of blocks in use and lets other callers in between them (`ixfs_scrub_live`)
- [ ] Listing a folder reads each of its blocks once, not from the first entry again for each index (`ixfs_readdir_into`)
- [ ] `mkfs-ixfs` streams its source files and writes only what it filled of a new image, with the superblock last as today
- [ ] Smaller costs: the check's per-block counts only over the span the disk keeps, the group scan by words, one checksum for a journaled block
  - An append of a whole block clears the buffer just before it replaces every byte of it (`src/kernel/fs/ixfs/ixfs_ops.c:253`).
  - From the performance pass on 34624b1e5: a commit looks at every checksum-dirty entry and sums the whole 32 KiB aggregate; the host reader checks the same inode block for each entry of a listing, and loads the checksum table one block at a time.
- [ ] Mount reads the allocation bitmap in groups and clears the checksum table only where a block of it does not load
- [ ] A commit counts and visits changed bitmap blocks by word, not block by block three times (`ixfs_count_owed`, `ixfs_stage`, `ixfs_commit`; performance pass of section 1 at `2b1b4e41f`, P3)
- [ ] The FUSE mount keeps the inode of an open file and does not read and check its block again for every read (`ixfs_fuse_read`)
- [ ] A journal read whose last request fails asks only for that run again, not for the whole transaction (`ixfs_load_transaction`; performance pass of section 1 at `780df4916`, P3)
- [ ] Commit: `"ixfs: file data, listings and scrubs move in runs"`

**Test checkpoint:** the device requests of a 1 MiB read, a 1 MiB append and a listing of 254 files on a RAM volume are counted and bounded; a cut at each write of the append still mounts as before or after a commit. Test on: QEMU TCG, QEMU KVM, bare metal.

---

## 17. Review follow-up: Crash Safety: the Redo Journal and Metadata Checksums

> **Spawned-by:** section 1 (review)

**Release:** 1

> **User impact:** One old read from a failing disk can bring back an older copy of a file or folder whose data carries its own CRC32C, and the Linux reader can miss files behind a bad block in the root folder.

Section 1 (Crash Safety: the Redo Journal and Metadata Checksums) reached its review cap with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [ ] Checksum, refcount, and bitmap tables use kmalloc, refusing to format or mount healthy 16 to 32 GiB IXFS v3 volumes
  - P1, round pass at `3f92a7a0a`, `src/kernel/fs/ixfs/ixfs_core.c:372-390`
  - Built since, in section 1: `ixfs_table_alloc` takes whole frames. A round confirms it, then it is ticked.
- [ ] ixfs_fsck_volume reports repaired (rc 0) and read_only 0 when ixfs_commit fails writing repair blocks in place
  - P2, round pass at `3f92a7a0a`, `src/kernel/fs/ixfs/ixfs_fsck.c:1552-1598`
  - Built since, in section 1: the report says `repair_failed` and `read_only`. A round confirms it, then it is ticked.
- [ ] ixfs_read_superblock returns success when ixfs_disk_read_twice never gets two matching reads
  - P2, round pass at `3f92a7a0a`, `src/kernel/fs/ixfs/ixfs_format.c:366-384`
  - Built since, in section 1: a superblock without two agreeing reads fails the mount. A round confirms it, then it is ticked.
- [ ] A directory hole forces a scan of every logical block
  - P2, performance pass at `d1145ca43`, `tools/ixfs-mount/ixfs-core.c:537-547`
  - Built since, in section 1, as an end at the hole; the item below about later entries asks for a step over it instead.
  - Recommendation: Skip the entire remaining hole extent while retaining the error verdict and continuing with subsequent readable extents. Extend test_the_longest_folder_ends to bound the number of extent visits.
- [ ] One stale directory read still permanently undoes a committed rename
  - P1, reconciliation pass at `d1145ca43`, `src/kernel/fs/ixfs/ixfs_core.c:96-106`
  - It takes one old read and two contents with one CRC32C. Chance gives that once in 2^32, but data that is followed by its own CRC32C anywhere in a block gives it every time.
  - Cure: a block checksum that is no CRC32C alone, as a new format version with the change of old volumes, built with [the item for file data](TODO-07-ixfs-advanced-enterprise.md#8-self-healing-metadata) and not one more case in `ixfs_proof_sum`.
- [ ] Host extent validation accepts metadata as file contents
  - P2, reconciliation pass at `d1145ca43`, `tools/ixfs-mount/ixfs-core.c:492-506`
  - Built since, in section 1: a run outside the data area is refused (`test_no_file_is_made_of_the_volumes_own_blocks`). A round confirms it, then it is ticked.
  - Recommendation: Pass the volume geometry into inode_sound and reject every non-hole extent outside the data region using overflow-safe bounds. Test mappings into the bitmap and inode table as well as runs crossing the volume end.
- [ ] A truncated root inode silently hides the entire volume
  - P2, reconciliation pass at `d1145ca43`, `tools/ixfs-mount/ixfs-core.c:435-441`
  - Built in part, in section 1: the root has two entries or more and opens with its own (`root_lists`). The item below about a shortened root has the rest.
  - Recommendation: Validate the root's minimum listing size and entry alignment before publishing it. Verify the first listing identifies inode 1 as its own directory, and add a regression for a populated root whose recorded size becomes zero.
- [ ] The formatter silently aliases distinct host filenames
  - P2, reconciliation pass at `d1145ca43`, `tools/mkfs-ixfs.c:462-470`
  - Built since, in section 1: `mkfs-ixfs` refuses such a name and makes no image (`test_mkfs_makes_no_two_names_one`). The item below about names the kernel cannot address has the rest.
  - Recommendation: Reject unrepresentable filename components and duplicate names under IXFS case folding during population, before writing the image. Cover two 252-byte siblings with a shared 251-byte prefix and verify that the existing output remains intact on refusal.
- [ ] mkfs reads and copies an entire file before rejecting its name
  - P2, performance pass at `fc47bed37`, `tools/mkfs-ixfs.c:282-321`
  - Recommendation: Validate the name and locate its insertion slot before reading the source file. Reuse that slot when inserting the completed inode so validation does not add another directory scan.
- [ ] A shortened root still silently hides populated files
  - P2, reconciliation pass at `fc47bed37`, `tools/ixfs-mount/ixfs-core.c:381-384`
  - Recommendation: Reject misaligned root sizes and detect live entries beyond the recorded end using the kernel's directory-tail rules. Test both partial and complete truncation of the final populated entry.
- [ ] One worn root block prevents retrieval of files in later sound blocks
  - P2, reconciliation pass at `fc47bed37`, `tools/ixfs-mount/ixfs-core.c:617-619`
  - Recommendation: Continue searching readable directory blocks after an I/O failure. Return a matching inode when found and preserve the error verdict for an unsuccessful incomplete search. Test resolution and reading of a file beyond a permanently unreadable first block.
- [ ] The directory-hole optimization discards later recoverable entries
  - P2, reconciliation pass at `fc47bed37`, `tools/ixfs-mount/ixfs-core.c:565-567`
  - Recommendation: Advance directly past the hole extent, retain the error verdict and resume enumeration at the next mapped extent. Extend the long-hole test with a readable final extent and assert its callback is delivered.
- [ ] The formatter still imports names the kernel cannot address
  - P2, reconciliation pass at `fc47bed37`, `tools/mkfs-ixfs.c:282-285`
  - Recommendation: Apply the kernel's component character restrictions to imported host names before image publication, preserving the formatter's internally generated dot entries. Add a regression with the literal backslash name and nested path, verifying refusal leaves the existing output intact.
- [ ] Commit: `"ixfs: a block checksum that tells every two contents apart, and host tools that lose no name"`

**Test checkpoint:** one old read of a block whose data ends in its own CRC32C is told from the new one, in the kernel and in the host reader; every file behind a bad root block opens from Linux; `mkfs-ixfs` refuses each name the kernel cannot open.

---

## OS Comparison


| ⭐  | Feature                                                                      | 🪟 Win11                                                              | 🐧 Linux                                            | 🚀 Impossible OS                                                              |
| --- | ---------------------------------------------------------------------------- | --------------------------------------------------------------------- | --------------------------------------------------- | ----------------------------------------------------------------------------- |
| 💎  | In-kernel CRC32C per-block checksums + `scrub` scan                          | ❌ NTFS has no per-block checksum;                                    | ✅ Btrfs per-block CRC32C; `btrfs scrub`;           | ⚠️ §1 -- Partial -- `ixfs_scrub()` exists; verifies                           |
| ⭐  | v3 256-byte inode with all Win32+Linux fields in one struct                  | ❌ NTFS `$STANDARD_INFORMATION` + `$DATA` +                           | ❌ `ext4_inode` has separate inode +                | ⬜ §2 -- single 256B struct: `i_win32_attrs`, `i_crtime`,                     |
| ⭐  | Case-insensitive lookup in-filesystem (not VFS fold) with per-mount override | ✅ NTFS `$UpCase` table; case-insensitive in-FS;                      | ⚠️ `ext4` dir-level casefold (optional); `btrfs`    | ⬜ §3 -- `ixfs_name_cmp()` ASCII fold, FNV1a fold-to-lower,                   |
| 💎  | Alternate Data Streams                                                       | ✅ NTFS ADS; `filename:streamname`; `FindFirstStreamW`                | ❌ `xattr` as partial ADS equivalent;               | ⬜ §4 -- `i_ads_first` inode chain, `filename:stream` path,                   |
| 💎  | On-disk security descriptors                                                 | ✅ NTFS `$Secure`; SD hash dedup;                                     | ❌ Linux ACL (`posix_acl`); no SD,                  | ⬜ §5 -- reserved-inode SD table, CRC32C dedup,                               |
| 💎  | Hard links                                                                   | ✅ NTFS hard links; `CreateHardLink`; `$FILE_NAME`                    | ✅ All Linux FS; `link()`/`unlink()`; `nlink`       | ⚠️ §6 -- Partial -- `i_links` and `ixfs_link/unlink`                          |
| 💎  | Symbolic links + reparse points, 8-hop guard, `CreateSymbolicLink`           | ✅ NTFS reparse points; symlinks; 63-hop                              | ✅ All Linux FS; `symlink()`; 40-hop                | ⬜ §7 -- `IXFS_S_SYMLINK`, inline/extent target, 8-hop guard,                 |
| 💎  | Extended attributes                                                          | ✅ NTFS EAs via `NtQueryEaFile`; `FILE_NEED_EA`;                      | ✅ All major FS; `xattr`; `getxattr`/`setxattr`;    | ⬜ §8 -- EA block, `NtQueryEaFile/NtSetEaFile`, `LXATTRB`/`LXUID`/`LXGID` EAs |
| ⭐  | Object IDs                                                                   | ✅ NTFS `$OBJECT_ID`; `OpenFileById`; `FSCTL_CREATE_OR_GET_OBJECT_ID` | ❌ No equivalent in ext4/btrfs; `inotify`           | ⬜ §9 -- `i_file_id[16]` in v3 inode, hash                                    |
| ⭐  | v3 format tool                                                               | ✅ `format.exe`; in-kernel `NTFS.sys`; regions hidden                 | ✅ `mkfs.ext4`, `mkfs.btrfs`; configurable features | ⬜ §10 -- `ixfs_format_v3()`, all regions pre-allocated, `diskpart            |

> **After §1–11:** IXFS v3 is the first from-scratch filesystem with native Win32 ADS, security descriptor dedup, object IDs, and WSL interop EAs built into the on-disk format from day one. NTFS achieves the same feature set but through decades of extensions to a 1990s design; `btrfs`/`ext4` are POSIX-native and require adaptation layers for Win32 semantics. IXFS v3 has no adaptation layer -- every Win32 file API call maps directly to an on-disk IXFS concept.

## Verification

- [ ] `bash scripts/build.sh clean` → `tail -1 build/build.log` → `=== BUILD OK ===`
- [ ] Doc bugs fixed: `ixfs.h` line ~14 shows "extent tree"; line ~163 shows "256 bytes each, 16 per block"; `_Static_assert(IXFS_INODES_PER_BLOCK == 16)` passes
- [ ] v3 inode: `_Static_assert(sizeof(struct ixfs_inode) == 256)` passes at compile time
- [ ] v2 mount: format v2 volume, attempt mount → serial log shows `[IXFS] v2 volume mounted read-only`; write attempt returns error
- [ ] Case-insensitive: `vfs_open("C:\\Impossible\\Fonts\\INTER.TTF")` returns same node as `vfs_open("C:\\impossible\\fonts\\inter.ttf")`
- [ ] ADS: create `test.txt:Zone.Identifier`; read back correct; `FindFirstStreamW` returns both `::$DATA` and `:Zone.Identifier:$DATA`; delete `test.txt` → stream inode freed
- [ ] Security: new file has `sd_id = 0` (Everyone:Full-Control); `SetFileSecurity` with custom SD → `sd_id` updated; `GetFileSecurity` reads back correctly
- [ ] Hard links: `CreateHardLink("C:\\link.txt", "C:\\orig.txt")` → `i_links == 2`; delete `orig.txt` → `i_links == 1`, data intact; delete `link.txt` → `i_links == 0`, inode freed
- [ ] Symlink: `CreateSymbolicLinkW("C:\\link", "C:\\Impossible\\System32")` → `vfs_open("C:\\link\\cmd.exe")` resolves correctly; circular symlink (A→B→A) → `STATUS_REPARSE_LOOP`
- [ ] EAs: `NtSetEaFile` writes `"LXUID"` value 1000; `NtQueryEaFile` reads it back; `ixfs_ea_delete` removes it
- [ ] Object IDs: `FSCTL_CREATE_OR_GET_OBJECT_ID` returns 16-byte UUID; `rename` same volume → UUID unchanged; `OpenFileById` opens correct file
- [ ] Format v3: `ixfs_format_v3(ramdisk, "TEST", ...)` → mount succeeds; SD table inode at inode 8; backup superblock at last block; `inode_size == 256`
- [ ] `ixfs_test.c` suite: all Win32-compat tests log `[IXFS-TEST] PASS`; no failures
- [ ] Commit: `"ixfs: Win32 compatibility complete -- ADS, SD, hard links, symlinks, EAs, ObjectIDs, v3 format"`
