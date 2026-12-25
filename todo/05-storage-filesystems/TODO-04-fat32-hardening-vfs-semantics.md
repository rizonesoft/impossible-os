---
schema_version: 1
id: fat32-hardening-vfs-semantics
domain: 05-storage-filesystems
status: active
title: "TODO-04 -- FAT32 Hardening & VFS Win32 Semantics"
---

# TODO-04 -- FAT32 Hardening & VFS Win32 Semantics

> **Goal:** Harden FAT32 from working R/W to spec-correct: BPB strict validation, FSInfo mount-time fallback, dual-FAT compare-and-repair, LFN write, proper FILETIME timestamps, and an in-kernel fsck. Then layer the VFS Win32 semantics that all user-mode code depends on: case-insensitive path resolution, share-mode enforcement, delete-on-close, byte-range locks, and feature-spoofing stubs.

> [!IMPORTANT]
> FAT32 basic R/W, LFN *read*, FSInfo flush, and dual-FAT *write* all work. The gaps are: no strict BPB validation on mount, no FSInfo fallback for `FreeCount=0xFFFFFFFF`, no dual-FAT compare/repair, no LFN *write* (`fat32_create_file_vol()` writes 8.3 SFN only), no FILETIME-encoded timestamps, and no fsck. The VFS semantics (§7–11) are kernel-wide and benefit NTFS and IXFS equally -- implement them in `vfs.c`, not inside FAT32. §7 (case-insensitive) must be done before §8–11 since the handle-lookup path it creates is the one share-mode checks run on.

## Inputs

- `src/kernel/fs/fat32/fat32_core.c` -- `fat32_set_fat_entry()` loops `num_fats` (dual-FAT *write* works); `fat32_fsinfo_flush()` exists; BPB fields parsed but not validated; §1–3 extend it
- `src/kernel/fs/fat32/fat32_write.c` -- `fat32_create_file_vol()` writes 8.3 SFN only (no LFN slots); `fat32_set_times()` exists but needs FILETIME encoding; §4–5 extend it
- `src/kernel/fs/fat32/fat32_dir.c` -- `lfn_extract_chars()` for LFN read exists; §4 adds LFN write
- `src/kernel/fs/vfs.c` + `include/kernel/fs/vfs.h` -- no share-mode, delete-on-close, byte-range lock, or case-fold in open path; §7–11 extend it
- → XREF: `05-storage-filesystems/TODO-03-volume-management-automount.md §1` -- `vfs_probe()` calls `fat32_init()`; BPB validation (§1) must fire inside `fat32_init()` before `vfs_probe()` returns success
- → XREF: `05-storage-filesystems/TODO-03-volume-management-automount.md §3` -- `umount` shell calls the VFS unmount path; §3 (fsck) must be callable as `chkdsk D: /fat32`
- → XREF: `12-user-platform-sdk/TODO-04-ntdll-user-runtime.md` -- Win32 `CreateFile` flags `FILE_SHARE_*` and `FILE_FLAG_DELETE_ON_CLOSE` map directly to §7 and §9
- → XREF: `01-boot-platform/TODO-24-blackbox-service-partition.md` §12 -- BlackBox FAT32 dirty-bit check depends on §1; fsck-on-mount depends on §6
- -> XREF: `02-kernel-core/TODO-08-time-filetime-management.md` §5,§6,§11,§13 -- FILETIME type, wall clock, timezone bias, and filesystem timestamp encoding; §3 timestamps now use `KeQuerySystemTime()` + `filetime_to_dos_datetime()` (completed by TODO-07 §13)

## Outcome

- `fat32_init()` rejects volumes with invalid BPB; dirty-mounted volumes auto-fsck before returning handle.
- FSInfo `FreeCount` always accurate; full FAT scan fallback on `0xFFFFFFFF`.
- FAT2 compared and repaired on mount; both FATs written on every cluster alloc/free.
- `fat32_create_file_vol()` and `fat32_create_dir_vol()` write correct LFN slot chains before the 8.3 entry.
- All create/write/read ops update correct timestamps in FAT32 encoding from kernel FILETIME (`KeQuerySystemTime()` + `filetime_to_dos_datetime()` with timezone bias).
- FAT32 `finddir` directory cache tracks `dir_cached_cluster` -- re-reads when traversing nested directories (fixes walk_path for paths like `X:\Crash\WER`).
- `fat32_fsck()` detects cross-linked chains and lost clusters; `chkdsk D: /fat32` shell command works.
- `vfs_open()` resolves case-insensitively on all filesystems.
- `CreateFile` with conflicting share-mode returns `STATUS_SHARING_VIOLATION`.
- `FILE_FLAG_DELETE_ON_CLOSE` defers deletion to last-handle-close.
- `LockFile`/`UnlockFile` enforce byte-range exclusion per file.
- ADS, ACL, reparse-point, and volume-info queries return correct stubs.
- 8.3 SFN generation handles numeric tail collisions (`~1` through `~99`).
- Writes beyond FAT32's 4 GiB file size limit fail gracefully, not silently corrupt.
- Opportunistic locks (Level 1/2) enable Win32 programs to cache file data safely.

## Implementation Order

| ⭐  | Order | Deliverable                                                                           | Depends On                                         | Status |
| --- | :---: | ------------------------------------------------------------------------------------- | -------------------------------------------------- | :----: |
| 💎  |   1   | §1 FAT32 BPB strict validation -- `jmpBoot`, `BytsPerSec`, `SecPerClus`, dirty marker | `fat32_init()` in fat32_core.c                     |  [x]   |
| 💎  |   2   | §2 FSInfo mount-time fallback -- signature check, `0xFFFFFFFF` full-scan fallback     | §1 (init fails fast on bad BPB before FSInfo read) |  [x]   |
| 💎  |   3   | §3 Dual-FAT compare and repair -- mount compare, log mismatch, FAT2 repair            | §1, §2 (valid volume before FAT compare)           |  [x]   |
| 💎  |   4   | §4 LFN write -- slot chain before 8.3 SFN, UTF-16LE, checksum, LFN delete             | §3 (FAT write path stable)                         |  [x]   |
| 💎  |   5   | §5 FAT32 timestamps -- FILETIME encode, `LastAccessDate` on read, `WrtTime` on write  | §4, D02 T08 §5,§6,§11,§13                          |  [x]   |
| 💎  |   6   | §6 FAT32 fsck -- BPB check, FAT1/2 compare, cross-linked chains, lost clusters        | §3 + §4 + §5 (stable FAT and directory state)      |  [/]   |
| ⭐  |   7   | §7 VFS case-insensitive path resolution -- uppercase fold in `vfs_open()`             | None (pure VFS layer change)                       |  [x]   |
| 💎  |   8   | §8 VFS share-mode enforcement -- per-handle `share_mode`, `STATUS_SHARING_VIOLATION`  | §7 (handle lookup uses case-folded path)           |  [x]   |
| 💎  |   9   | §9 Mark-for-delete-on-close -- deferred deletion, `STATUS_DELETE_PENDING`             | §8 (open-handle table exists)                      |  [x]   |
| 💎  |  10   | §10 Byte-range locks -- `LockFile`/`UnlockFile`, per-file lock list, conflict detect  | §8 (per-handle file identity)                      |  [x]   |
| 💎  |  11   | §11 VFS feature-spoofing stubs -- ADS, ACL, volume flags, reparse-point queries       | §7–§10 (handle plumbing in place)                  |  [x]   |
| 💎  |  12   | §12 SFN numeric tail collision -- ~1 through ~9, 5-char truncation for ~10+           | §4 (LFN write reworks create path)                 |  [x]   |
| 💎  |  13   | §13 FAT32 4 GiB write guard -- reject writes that would exceed 0xFFFFFFFF bytes       | §5 (write path stable)                             |  [x]   |
| 💎  |  14   | §14 VFS opportunistic locks -- Level 1/2, Batch, Read/Read-Write/Read-Handle          | §8 (share-mode per-handle state)                   |  [x]   |
| 💎  |  15   | §15 VFS_O_TRUNC end-to-end -- FAT32 cached refresh + handle cleanup + cross-FS policy | §8, §14 (handle table) + FAT32 truncate (§4 + §13) |  [/]   |
| 💎  |  16   | §16 VFS rename replace-existing -- atomic temp-file durable-write primitive           | §4 (LFN write), §15 (truncate path)                |  [/]   |
| 💎  |  17   | §17 FAT32 volume-lock hold time -- no blocking disk I/O under the `cli` `vol->lock`   | -- (FAT/dir write + delete paths exist)            |  [x]   |
| 💎  |  18   | Post-ship follow-up backfill (2026-07-31 cohort)                                      | --                                                 |  [ ]   |
| 💎  |  19   | Create options: share access, file attributes and the create race                     | 02-kernel-core/TODO-12 §35                         |  [ ]   |
| 💎  |  20   | Byte-range locks the Windows way                                                      | 02-kernel-core/TODO-12 §35                         |  [ ]   |
| 💎  |  21   | FAT32 chain reads that fail, and nodes a handle holds                                 | --                                                 |  [/]   |
| 💎  |  22   | Backend findings of the native file services review                                   | 02-kernel-core/TODO-12 §35                         |  [/]   |
| 💎  |  23   | A FAT32 node found by lookup stays that file until the VFS claims it                  | §17                                                |  [ ]   |
| 💎  |  24   | FAT32 rename recovery when an entry write does not land                               | §17                                                |  [x]   |
| 💎  |  25   | FAT32 long names in every script                                                      | §24                                                |  [x]   |
| 💎  |  26   | One rule at the FAT32 sector cache for a write that fails                             | §24                                                |  [x]   |
| 💎  |  27   | Names and paths as long as Windows allows                                             | §25                                                |  [ ]   |
| 💎  |  28   | The FAT32 in-use mark is on the device before the first change                        | §26                                                |  [ ]   |

> §7 (case-insensitive VFS) is `⭐` exclusive in architecture: Windows case-folds inside `NTFS.sys` / `FAT.sys` per volume type; Linux is case-sensitive by default with per-mount options. Impossible OS applies a unified case-fold in the VFS layer above all filesystem drivers -- one correct implementation that benefits NTFS, FAT32, IXFS, and any future driver equally.

---

## 1. FAT32 BPB Strict Validation

Validate critical BPB fields in `fat32_init()` before any further mount operations. Detect and set the dirty volume marker on mount; auto-run fsck (§6) if dirty.

**Files:** `src/kernel/fs/fat32/fat32_core.c` (extend)

> [!NOTE]
> FAT32 BPB spec validation rules (Microsoft FAT spec §3): `BPB_jmpBoot[0]` must be `0xEB` or `0xE9`; `BPB_BytsPerSec` ∈ {512, 1024, 2048, 4096} (the driver accepts 512 only until the 4 KiB-sector item in section 18 lands); `BPB_SecPerClus` must be a power of two ≥ 1 and ≤ 128; `BPB_NumFATs` ∈ {1, 2}; `BPB_RootEntCnt` must be 0 for FAT32; `BPB_RootClus` must be ≥ 2. Dirty marker: FAT32 uses FAT[1] high bit (bit 27 = `0x08000000`) to flag a dirty volume; if this bit is clear at mount time, the volume was not cleanly unmounted.

- [x] `fat32_validate_bpb(struct fat32_volume *vol)`: checks jmpBoot, BytsPerSec, SecPerClus, NumFATs, RootEntCnt, RootClus, TotSec32, reserved_sectors, fat_size_sectors, first_data_sector (u32-wrap-checked + bounded by total_sectors), root_cluster (bounded by max_cluster). On failure logs `"BPB validation failed: <reason>"` and returns -1; called from `fat32_init()` before FSInfo read.
- [x] Fields checked: 11 fields, in `fat32_bpb_check` (`fat32_parse.c`)
  - Original 7: `jmpBoot[0]` (0xEB/0xE9), `BytsPerSec`, `SecPerClus` (power-of-two 1-128), `NumFATs` (1/2), `RootEntCnt == 0`, `RootClus >= 2`, `TotSec32 > 0`.
  - `BytsPerSec` is 512 only since 2026-11-11: the spec also allows 1024/2048/4096, which the driver cannot address yet (section 18).
  - Added 2026-04-30 for attacker-controlled geometry: `reserved_sectors > 0`, `fat_size_sectors > 0`, `first_data_sector` does not wrap u32 and is `< total_sectors`, `root_cluster <= max_cluster`.
  - `max_cluster = (total - first_data) / spc + 1`, capped at the FAT32 spec maximum 0x0FFFFFEF.
- [x] Dirty marker: `fat32_read_dirty_marker()` reads FAT[1] bit 27; if clear: `vol->volume_dirty = 1`; logs `"Dirty volume -- not cleanly unmounted"`
- [x] On clean unmount: `fat32_set_clean_marker()` sets FAT[1] bit 27 in both FAT copies; called from `fat32_flush_disk()`
- [x] 12 unit tests in `test_ixfs.c` registered under TEST_CAT_FS: BPB struct size bounds, FSInfo signature constants (LEAD/STRUC/TRAIL spec values pinned), dirty-bit semantics, plus 9 negative-fixture tests that stack-allocate a `fat32_volume`, mutate one BPB field, and assert `fat32_validate_bpb` rejects: bad jmpBoot, bad BytsPerSec, non-power-of-two SecPerClus, reserved_sectors=0, fat_size_sectors=0, first_data_sector >= total_sectors overflow, first_data_sector u32 wrap, root_cluster above max FAT32 entry, plus an accept-the-well-formed-BPB control.
- [x] Auto-run fsck on dirty mount: `fat32_init()` calls `fat32_fsck(vol, 1)` immediately after `fat32_read_dirty_marker()` when `volume_dirty == 1`, BEFORE the volume is exposed to VFS. On `fsck_rc == 0` (clean or repaired) clears `volume_dirty` in memory and proceeds. On non-zero `fsck_rc` (traversal failed OR repair-write failed) logs LOG_ERROR, frees the volume struct via the centralized `fail:` cleanup label (pmm_free_frame loop for `pages_needed`), and returns NULL so the volume is never exposed writable. Operator workaround for unrepairable corruption: boot to recovery and run `chkdsk D: /fat32 /fix` manually.
- [x] Commit: `"fs/fat32: BPB strict validation -- jmpBoot, BytsPerSec, SecPerClus, RootClus, dirty marker"`

**Test checkpoint:** `fat32_validate_bpb` rejects every malformed-fixture variant (jmpBoot, BytsPerSec, SecPerClus, reserved_sectors, fat_size_sectors, first_data overflow, u32 wrap, huge root_cluster) with a specific `BPB validation failed: <reason>` LOG_ERROR. A synthetically dirty volume (FAT[1] bit 27 clear) auto-runs fsck on mount and either becomes clean (`volume_dirty = 0`) or refuses the mount entirely (returns NULL). Verify on QEMU WHPX, TCG, VirtualBox, bare metal -- the BlackBox X:\ partition exercises the full path on every boot.

> **Test runner:** `scripts\debug\kernel\run-fs-tests.bat` (SUITE=fs) | 12 FAT32-BPB suites + 1 FSInfo signatures + 1 dirty-bit; build OK; smoke 2.39s on KVM with 0 FAIL markers.

> **Notes:**
> - **What shipped:** Validator hardening in [`src/kernel/fs/fat32/fat32_core.c`](../../src/kernel/fs/fat32/fat32_core.c) `fat32_validate_bpb` (added reserved_sectors, fat_size_sectors, first_data_sector u32-wrap + total_sectors-bound, root_cluster max-bound checks). Auto-fsck-on-dirty in [`src/kernel/fs/fat32/fat32_ops.c`](../../src/kernel/fs/fat32/fat32_ops.c) `fat32_init` (calls `fat32_fsck(vol, 1)` when `volume_dirty=1`, refuses mount via centralized `fail:` cleanup label on non-zero rc). fsck contract rewrite in [`src/kernel/fs/fat32/fat32_fsck.c`](../../src/kernel/fs/fat32/fat32_fsck.c) -- new `traversal_failed` + `repair_failed` out-params propagate alloc / read / FAT-write failures so a partial walk no longer wipes the FS via lost-cluster scan, and a torn repair no longer reports clean. cluster-buffer alloc switched to `pmm_alloc_contiguous` for sizes > 4 KiB per CLAUDE.md heap-size limit. 9 new BPB negative-fixture tests in `test_ixfs.c`.
> - **How it runs:** `fat32_init` calls `fat32_validate_bpb` after BPB parse, then `fat32_read_dirty_marker`, then on `volume_dirty=1` it runs `fat32_fsck(vol, 1)`. fsck walks the directory tree marking visited clusters; allocation/read failures set `traversal_failed=1` which gates the lost-cluster freeing pass (would otherwise wipe live data). FAT-repair writes (cross-link truncate at `walk_chain`, lost-cluster free at `fat32_fsck`) check `fat32_set_fat_entry` return and set `repair_failed=1` on torn writes. `fat32_fsck` returns -1 if either flag set; `fat32_init` then frees the volume via `fail:` cleanup and returns NULL.
> - **Downstream effects:** closes the §6 §1 wiring promise ("auto-run fsck if dirty"); replaces partition.c's BlackBox-only auto-fsck gate with a FS-driver-owned contract that applies to every FAT32 volume. Codex 6x review (adversarial + consistency + perf + re-adversarial x3) found 1C+4H+1M; all fixed inline except the sector-cache durability gap (filed as `[ ]` item in §6).
> - **Canonical doc:** [`include/kernel/fs/fat32.h`](../../include/kernel/fs/fat32.h) (BPB struct + dirty-marker / fsck API contract).
> - **Scope boundary:** §1 owns BPB validation + dirty-marker handling + auto-fsck-on-mount. §6 owns the fsck implementation itself + the new sector-cache durable-write contract. §3 owns dual-FAT compare/repair (runs after auto-fsck). The partition.c BlackBox-specific auto-fsck path is now redundant but kept for diagnostic logging; the actual repair runs in `fat32_init`.

> **Verified:** 2026-04-30 | 6/6 items | build OK | smoke 2.39s on KVM | 0 FAIL markers; FAT32 BlackBox mount auto-runs through the new gate every boot
> **Accepted:** [H] FAT32 sector-cache swallows blkdev_write errors -- repair calls see "0 = success" even when the disk write fails -> XREF: 05-storage-filesystems/TODO-04 §6 (item: "Durable repair-write contract" at line 208)
> **Quality reviewed:** 2026-04-30 | Codex 6x (adversarial + consistency + perf + re-adversarial x3) | 1C+4H+1M fixed, 1H accepted-XREF | scope: kernel-code-quality

---

## 2. FSInfo Mount-Time Fallback

**Release:** 1

Validate FSInfo signatures on mount. Fall back to a full FAT scan when `FreeCount == 0xFFFFFFFF`. Write updated counts after every alloc/free.

**Files:** `src/kernel/fs/fat32/fat32_core.c` (extend)

> [!NOTE]
> FSInfo sector layout (offset 0): `LeadSig = 0x41615252`; offset 484: `StrucSig = 0x61417272`; offset 488: `FreeCount` (0xFFFFFFFF = unknown); offset 492: `NxtFree` (0xFFFFFFFF = unknown); offset 508: `TrailSig = 0xAA550000`. Backup FSInfo at sector `BPB_BkBootSec + 1` (typically sector 7). If either signature is wrong: `vol->fsinfo_valid = 0`; proceed without FSInfo.

- [x] At mount: FSInfo signature validation already in `fat32_init()` -- checks LeadSig, StrucSig, TrailSig; sets `fsinfo_valid = 0` on mismatch with log
- [x] If `vol->fsinfo_valid && FreeCount == 0xFFFFFFFF`: new `fat32_count_free_clusters(vol)` scans full FAT table; stores result in `vol->fsinfo_free_count`; sets dirty
- [x] `fat32_alloc_cluster()`: already decrements `fsinfo_free_count`, updates `NxtFree`, sets dirty (verified)
- [x] `fat32_free_chain()`: already increments `fsinfo_free_count`, sets dirty (verified)
- [x] `fat32_fsinfo_flush()`: verified -- writes primary + backup at sector+6; runs from `fat32_flush_disk()` on unmount
- [x] Commit: `"fs/fat32: FSInfo -- 0xFFFFFFFF full-scan fallback via fat32_count_free_clusters()"`
- [ ] `fat32_count_free_clusters` reads the FAT in multi-sector runs through the cache-coherent path, not one request per sector
  - Done when a large-volume fixture counts with one request per run and the count, dirty-cache overlays and failure result are unchanged. XREF: 02-kernel-core/TODO-12 section 49 (round 8).

---

## 3. Dual-FAT Compare and Repair

**Release:** 1

On mount, compare FAT1 and FAT2 sector by sector. Log any mismatch. Use FAT1 as authoritative; repair FAT2 if they differ.

**Files:** `src/kernel/fs/fat32/fat32_core.c` (extend)

> [!NOTE]
> `fat32_set_fat_entry()` already loops `fi < vol->bpb.num_fats` -- both FATs are written on alloc/free. The missing piece is a *mount-time compare*: read corresponding sectors of FAT1 and FAT2 and compare byte-for-byte. FAT size in sectors: `vol->bpb.fat_size_sectors`. If `NumFATs < 2`, skip the compare. Repair: copy FAT1 sectors to FAT2 sectors wherever they differ.

- [x] `fat32_compare_repair_fats(vol)`: reads FAT1 and FAT2 sector-by-sector via `blkdev_read()`; on mismatch: copies FAT1 sector to FAT2; logs each mismatch + summary count
- [x] Called from `fat32_init()` after dirty marker read; skips when `num_fats < 2`
- [x] Non-fatal: repairs do not abort mount; summary: `"FAT compare: %u mismatched sectors repaired"`
- [x] Commit: `"fs/fat32: dual-FAT compare-on-mount -- sector-by-sector compare, FAT2 repair"`
- [ ] Honour `BPB_ExtFlags`: with mirroring off (bit 7), read and write only the active FAT (bits 0-3) and repair no other copy
  - Done when a fixture with divergent tables and active FAT 1 counts, walks, allocates and mounts from FAT 1, and the compare-repair leaves FAT 0 alone. XREF: 02-kernel-core/TODO-12 section 49 (round 3).

---

## 4. LFN Write

**Release:** 1

Write LFN directory entry chains before the 8.3 SFN entry. Encode names as UTF-16LE. Compute SFN checksum. Handle LFN delete (zero out slot chain).

**Files:** `src/kernel/fs/fat32/fat32_write.c` (extend), `src/kernel/fs/fat32/fat32_dir.c` (extend)

> [!NOTE]
> LFN entry layout (32 bytes): `Ord (1)` = sequence number (last slot OR'd with `0x40`); `Name1 (10)` = chars 1–5 as UTF-16LE; `Attr (1)` = `0x0F`; `Type (1)` = 0; `Chksum (1)` = SFN checksum; `Name2 (12)` = chars 6–11; `FstClusLO (2)` = 0; `Name3 (4)` = chars 12–13. SFN checksum: `for i in 0..10: sum = ((sum & 1) << 7) + (sum >> 1) + sfn[i]`. Slot count: `ceil(utf16len / 13)`. Slots written in *reverse* order (highest sequence first), then the SFN entry. Max LFN length: 255 UTF-16LE codepoints = 20 slots.

- [x] `fat32_lfn_slot_count(name)`: counts chars, returns `(len + 12) / 13`
- [x] `fat32_lfn_checksum(sfn[11])`: SFN checksum per FAT spec rotate-and-add algorithm
- [x] `fat32_needs_lfn(name)`: detects lowercase, multi-dot, long base/ext, non-ASCII, spaces
- [x] `fat32_find_free_dir_slots(vol, dir_cluster, count, ...)`: finds N contiguous free 32-byte entries; extends directory cluster chain if needed
- [x] `fat32_lfn_write_slots(vol, dir_cluster, sfn, name, sfn_entry)`: writes LFN slots in reverse order (highest seq first, OR'd with 0x40 on last), packs UTF-16LE with 0xFFFF fill on partial slot, writes SFN entry after all slots
- [x] `fat32_create_file_vol()` and `fat32_create_dir_vol()`: call `fat32_needs_lfn()` -- if yes: `fat32_lfn_write_slots()`; if pure 8.3: existing SFN-only path preserved
- [x] LFN delete: `fat32_delete_file_vol()` scans backwards from SFN entry, matches `attr==0x0F` + checksum, marks each preceding LFN slot with `0xE5`
- [ ] **LFN run validation in lookups** -- finddir/stat/read_dir assemble LFN names without checksum/sequence binding to the SFN; mirror the delete-scan validation (TODO-12 §6) so crafted directories cannot alias names.
- [x] **By-name operations resolve through `fat32_dir_lookup`, never a re-derived short name.** Delete, rmdir, set_attr, set_times, truncate and rename all use it.
  - Order: a long name validated against its short entry, an entry's own 8.3 name, then as a last resort a long-named file's on-disk alias. Dot names are refused, and a corrupt chain answers "could not prove" rather than "absent".
  - `fat32_make_short_name` is now private to the generator. Before this, `boot-trend.json` also matched `boot-timeline.json` by its guessed `~1`, so delete could remove the wrong file. Create now refuses an existing name, which stops `hwdump.txt` and `attestation.json` gaining an entry each boot.
- [x] **`fat32_rename_vol` writes a fresh short entry and run, bound by checksum, and removes the old ones.** Replace retargets the destination's short entry in one sector instead.
  - Verified on one image booted three times: `X:\Perf\boot-trend.json` holds three boots, and `fsck.fat -n` no longer reports the wrong checksum or the orphaned runs. The regression window can now fill.
  - A rename to a free name is under both names across a crash, because two sectors cannot change together; dirty-mount `fat32_fsck` repairs that by dropping the later name in the same directory.
- [x] Commit: `"fs/fat32: LFN write -- slot chain, UTF-16LE encode, SFN checksum, LFN delete"`

---

## 5. FAT32 Timestamps

**Release:** 1

Encode kernel FILETIME (100 ns ticks since 1601 UTC) to FAT32 date/time format. Set `CrtTime`/`CrtDate` on create, `WrtTime`/`WrtDate` on write, `LstAccDate` on read. Apply timezone bias.

**Files:** `src/kernel/fs/fat32/fat32_write.c` (extend), `src/kernel/fs/fat32/fat32_ops.c` (extend)

> [!NOTE]
> FAT32 time format (16 bits): bits 15–11 = hours (0–23), 10–5 = minutes (0–59), 4–0 = 2-second counts (0–29). FAT32 date format (16 bits): bits 15–9 = year since 1980 (0–127, so max year 2107), 8–5 = month (1–12), 4–0 = day (1–31). Timezone: FAT32 stores local time; apply `HKLM\SYSTEM\TimeZone\BiasMinutes` offset (FILETIME is UTC). Year 2107 boundary: if year > 2107 (i.e. after 2107-12-31), clamp to 2107/12/31 and log a warning.

> [!NOTE]
> **Unblocked by D02 T08 §13.** FAT32 timestamps now use `KeQuerySystemTime()` + `filetime_to_dos_datetime()` with timezone bias for spec-correct local time encoding.

- [x] `fat32_stamp_create(de)` / `fat32_stamp_modify(de)`: use `KeQuerySystemTime()` + `filetime_to_dos_datetime()` with timezone bias -- spec-correct timestamps (replaced interim `system_get_ticks()` helpers)
- [x] `fat32_create_file_vol()` + `fat32_create_dir_vol()`: call `fat32_stamp_create(&de)` -- CrtTime, WrtTime, LstAccDate all populated
- [x] `fat32_update_dir_size()`: calls `fat32_stamp_modify(de)` -- correct WrtTime on write
- [x] `seconds_to_fat_datetime()` retained only for `vfs_setattr` external timestamp path
- [ ] `fat32_ops.c` read callback: LstAccDate update on every read. Win11 + Linux noatime/relatime defaults skip this for performance, so the value-add is small and the cost is real (every read becomes a write). Recommend keeping deferred behind a `boot.conf` opt-in (`fat32_atime=1`) rather than enabled-by-default. Owner: implement when the time-management TODO ships per-mount atime policy controls -> XREF: `02-kernel-core/TODO-08-time-filetime-management.md` (item: per-mount atime/relatime/noatime policy when that section lands; today it does not exist, so this stays explicitly deferred until policy infrastructure ships). If no atime policy section materializes within the next 6 months, file as a new section under TODO-04 with the boot.conf knob design.
- [x] Commit: `"fs/fat32: timestamps -- CrtTime on create, WrtTime on write, stamp helpers"`

---

## 6. FAT32 fsck

**Release:** 1

Implement `fat32_fsck(vol, fix)` to validate BPB, compare FAT1/FAT2, detect cross-linked chains and lost clusters. Expose as `chkdsk D: /fat32` shell command.

**Files:** `src/kernel/fs/fat32/fat32_fsck.c` (new), `include/kernel/fs/fat32.h` (extend), `src/shell/cmd_chkdsk.c` (extend)

> [!NOTE]
> Cross-linked chain: two directory entries whose cluster chains share a common cluster node. Detect by building a `visited[]` bitset (1 bit per cluster, allocated from `pmm_alloc_contiguous`); if a cluster is already marked, the chain is cross-linked. Lost clusters: clusters marked allocated in FAT1 but not reachable from any directory entry chain. Count them; if `fix`: chain them into `\FOUND.000\FILE0000.CHK` in the root directory (like Windows `chkdsk /f`).

- [x] `fat32_fsck(vol, fix)` in new `fat32_fsck.c`: validates BPB via `fat32_validate_bpb()`; compares FAT1/FAT2 via `fat32_compare_repair_fats()`; walks all directory entries recursively from root cluster; builds `visited[]` bitset (1 bit per cluster, PMM-allocated)
- [x] Cross-link detection: walks each chain marking visited[]; if already set: logs `"cross-linked chain at cluster N"`; if fix: truncates at previous cluster
- [x] Lost cluster detection: scans all FAT entries; if allocated but not in visited[]: `lost_count++`; reported and left allocated, never freed (since 2026-12-14)
- [x] Report: `"N errors, N cross-links, N lost clusters -- Clean/Fixed/Errors remain"`; returns 0 (clean) or -1 (errors)
- [x] Public API: `fat32_fsck(vol, fix)` in `fat32.h`
- [x] `chkdsk` shell command: moved to `05-storage-filesystems/TODO-13-partition-tools-storage-suite.md §4` -- kernel `fat32_fsck()` API is ready; shell wiring is §4's scope
- [/] **Durable repair-write contract** -- PARTIAL via 01-boot-platform/TODO-12 §6: `scache_flush` propagates `blkdev_write` failures, `fat32_flush_disk` propagates + `blkdev_sync`, exposed via `vfs_flush()`.
- [ ] **Repair-write remainder** -- `scache_evict` discards failed writes (false durability); `fat32_compare_repair_fats` is void so failed FAT2 repairs report as repaired; `fat32_fsck` must flush post-repair and fail closed; injected-failure test.
  - A read miss loses a sector the same way: `scache_evict` clears the dirty victim after a failed write and the read goes on. It keeps the victim and fails the read, with a full-cache test that retries.
- [ ] **fsck cycle guard** -- `walk_directory` (`fat32_fsck.c:154`) recurses into a directory's first cluster with no visited-check, so a directory cycle drives unbounded recursion and exhausts the kernel stack. <- XREF: 01-boot-platform/TODO-24 §12
- [ ] **fsck BPB geometry validation** -- repair (`fat32_fsck.c:227`) never checks that `fat_size_sectors` covers the cluster range, so a forged tiny-FAT BPB makes it write data sectors as FAT. <- XREF: 01-boot-platform/TODO-24 §12
- [ ] **FAT[1] high-nibble preservation** -- the dirty/clean markers (`fat32_core.c:224`) read FAT[1] 28-bit-masked and write it back, zeroing reserved bits 28-31. Toggle only bit 27 of the raw 32-bit value. <- XREF: 01-boot-platform/TODO-24 §12
- [ ] **FAT marker write error propagation** -- `mark_dirty`/`mark_clean` are void and bail mid-mirror. <- XREF: 01-boot-platform/TODO-24 §12
  - A torn clean-marker reads false-clean on the next mount and skips fsck entirely. Return a status and fail not-clean.
  - Reproduced by the shutdown reviews of `00-infrastructure/TODO-08` section 72 (2026-11-25). Done when all of these hold, each with an injected-failure test in `test_fat32.c`; commit `049128629` holds a partial version of the first.
  - `fat32_mark_clean` and `fat32_fsinfo_flush` return what they could not write, and `fsinfo_dirty` stays set: a failed read or write of the primary FSInfo sector, and of the backup one.
  - The backup read is a case of its own: with the primary written and the backup unreadable the call fails, and a retry writes both. Today that read skips the backup and clears `fsinfo_dirty`.
  - `acpi_storage_quiesce` flushes X: before it marks it clean, and flushes the mark after: today the mark is queued first, so a data sector that fails can leave a volume marked clean.
  - The mark is one checked full-word read-modify-write per FAT copy: today a failed first read writes `FAT32_EOC` into FAT[1] of every copy.
  - The mark holds `vol->lock`: it uses the volume's shared `sector_buf`, which a writer on another CPU can replace between its read and its write.
  - All four arrived 2026-08-29 from `01-boot-platform/TODO-24` §12, which is a Deferred section in a file the oracle classes DONE, so they were unreachable where they sat. This section owns fsck and the dirty-bit path it depends on; the TODO-24 copies are now `- [/]` parks pointing here.
- [ ] FAT32 counts and reallocates a root cluster marked free
  - P1, round pass at `46b08bfef`, `src/kernel/fs/fat32/fat32_core.c:859-867`
  - Recommendation: Validate the root chain before admitting a writable mount or publishing an exact free count. Refuse a root containing a free link. Test a clean-marked fixture with FAT[2] free, an existing empty file and an allocation hint of 2, asserting that no root sector is overwritten.
  - From the review of 02-kernel-core/TODO-12-native-api-ssdt.md §49 (moved from its follow-up §51 2026-12-18) <- XREF: 02-kernel-core/TODO-12-native-api-ssdt.md §51
- [ ] First FAT32 size query serializes hundreds of thousands of device reads
  - P2, round pass at `46b08bfef`, `src/kernel/fs/fat32/fat32_ops.c:2165-2175`
  - Recommendation: Batch contiguous FAT sectors using the existing cache-coherent multi-sector read path, preserving exact-count failure semantics and dirty-cache overlays. Add an instrumented large-volume fixture that checks request counts and concurrent operation latency.
  - From the review of 02-kernel-core/TODO-12-native-api-ssdt.md §49 (moved from its follow-up §51 2026-12-18) <- XREF: 02-kernel-core/TODO-12-native-api-ssdt.md §51
- [x] Commit: `"fs/fat32: fsck -- BPB check, FAT1/2 compare, cross-link, lost cluster detection"`

---

## 7. VFS Case-Insensitive Path Resolution

**Release:** 1

Apply a unified uppercase fold in `vfs_open()` before path component lookup, so `C:\WINDOWS\System32` resolves identically to `c:\windows\system32` on all filesystems.

**Files:** `src/kernel/fs/vfs.c` (extend), `include/kernel/fs/vfs.h` (extend)

> [!NOTE]
> Case-fold strategy: uppercase ASCII A–Z only in the VFS path splitter (no Unicode case-fold required for FAT32 8.3; NTFS uses `$UpCase` table internally per volume). The path splitter in `vfs_open()` should normalise each component to uppercase before passing to `finddir()`. Each filesystem's `finddir()` then does its own case-insensitive compare (FAT32 already has `fat32_strcasecmp()`; NTFS has `ntfs_filename_match()`). This ensures case-folding is consistent regardless of filesystem type.

- [x] `vfs_path_fold(in, out, max)`: public utility for callers needing pre-folded paths; declared in `vfs.h`
- [x] `walk_path()`: passes component names verbatim to `finddir()` -- each filesystem driver owns case semantics (industry standard: matches Windows NT I/O Manager and Linux VFS design)
- [x] `drive_index()`: already uppercases drive letter (verified, no change needed)
- [x] FAT32: `fat32_strcasecmp()` in `finddir()` -- case-insensitive (pre-existing)
- [x] IXFS: `ixfs_strcmp()` case-insensitive + `ixfs_fnv1a()` lowercases hash input (fixed)
- [x] NTFS: `ntfs_toupper()` in `ntfs_lookup()` -- case-insensitive via `$UpCase` table (pre-existing)
- [x] Commit: `"fs: vfs_path_fold() -- unified ASCII uppercase fold in vfs_open() before finddir()"`

> **Design note:** Initially `walk_path()` uppercased components before `finddir()`. This was reverted to match the Windows NT / Linux industry standard: the VFS passes names verbatim, and each filesystem driver handles case-sensitivity in its own `finddir()`. This is safer for future filesystems (exFAT, ext4, Btrfs, APFS) that may have different case-fold rules.

---

## 8. VFS Share-Mode Enforcement

**Release:** 1

Add `share_mode` and `access_mode` to the per-open-handle struct. On `vfs_open()`, check existing handles for conflicts. Return `STATUS_SHARING_VIOLATION` on conflict.

**Files:** `src/kernel/fs/vfs.c` (extend), `include/kernel/fs/vfs.h` (extend)

> [!NOTE]
> Windows share-mode semantics: when opening a file with `DesiredAccess=READ` and `ShareMode=FILE_SHARE_READ`, any existing handle with `DesiredAccess=WRITE` that did not grant `FILE_SHARE_WRITE` causes `STATUS_SHARING_VIOLATION`. Implement as: on `vfs_open()`, iterate all open handles for the same inode; for each existing handle `H`: if `(new_access & ~H.share_mode) != 0` OR `(H.access & ~new_share_mode) != 0`, return `STATUS_SHARING_VIOLATION`.

- [x] `vfs_open_handle_t` with `access_mode`, `share_mode`, `active` -- 8-slot array per `vfs_node`
- [x] `vfs_node.open_handles[VFS_MAX_HANDLES]`: populated by `vfs_open()`, cleared by `vfs_close()`
- [x] `vfs_open()`: extracts share mode from flags bits 10:8; defaults to share-all for backward compatibility; calls `vfs_check_sharing()` on files with `ref_count > 0`
- [x] `vfs_check_sharing(node, access, share)`: iterates open handles; applies Win32 conflict rule: `(new_access & ~H.share) || (H.access & ~new_share)` -> `STATUS_SHARING_VIOLATION`
- [x] `vfs_close()`: removes handle from list; triggers delete-on-close if marked and last handle (§9 prep)
- [x] `STATUS_SHARING_VIOLATION` (0xC0000043) added to `ntstatus.h`
- [x] Commit: `"fs: VFS share-mode -- per-handle access/share fields, conflict check, STATUS_SHARING_VIOLATION"`

---

## 9. Mark-for-Delete-on-Close

**Release:** 1

Implement `FILE_FLAG_DELETE_ON_CLOSE`: mark the inode for deletion when the handle is opened with this flag; perform the actual deletion when the last handle closes.

**Files:** `src/kernel/fs/vfs.c` (extend)

> [!NOTE]
> Windows semantics: `NtCreateFile(DELETE_ON_CLOSE)` marks the file. Any subsequent `NtOpenFile` on the same path returns `STATUS_DELETE_PENDING`. The actual delete happens in the `NtClose()` path when the last handle referencing the file is closed. The inode must remain reachable by existing handles until last-close.

- [x] `vfs_node.delete_on_close` field + `VFS_O_DELETE_ON_CLOSE` (0x20) added in §8
- [x] `vfs_open()`: sets `node->delete_on_close = 1` when flag present; rejects new openers on already-marked nodes (returns NULL / STATUS_DELETE_PENDING)
- [x] `vfs_close()`: triggers `parent->ops->unlink()` when `delete_on_close && ref_count == 0` (added in §8)
- [x] Existing handles continue to work until close; only new openers are rejected
- [x] Commit: `"fs: delete-on-close -- VFS_O_DELETE_ON_CLOSE flag, STATUS_DELETE_PENDING, last-close unlink"`

---

## 10. Byte-Range Locks

**Release:** 1

Implement `LockFile`/`UnlockFile`: per-file lock list with offset, length, and exclusive/shared flag. Conflict detection returns `STATUS_FILE_LOCK_CONFLICT`.

**Files:** `src/kernel/fs/vfs.c` (extend), `include/kernel/fs/vfs.h` (extend)

> [!NOTE]
> Lock semantics: shared locks are compatible with other shared locks on the same range; exclusive locks conflict with any lock on any overlapping range. Overlap test: `!(new_end <= existing_start || new_start >= existing_end)`. Maximum locks per file: 64 (static array per node). `UnlockFile` must match exact offset+length of a lock owned by the same handle.

- [x] `vfs_lock_t` with offset, length, owner_id, exclusive, active -- 16-slot array per `vfs_node`
- [x] `vfs_lock_file(node, owner_id, offset, length, exclusive)`: overlap test, shared-compatible / exclusive-conflicts, returns 0 or `STATUS_FILE_LOCK_CONFLICT`
- [x] `vfs_unlock_file(node, owner_id, offset, length)`: exact match on owner+offset+length; returns 0 or -1
- [x] `vfs_write()` does NOT check byte-range locks (documented -- Windows enforces at Win32 API layer, not in-kernel)
- [x] Win32 `LockFile` -> `vfs_lock_file(exclusive=1)`; `UnlockFile` -> `vfs_unlock_file()`
- [x] Commit: `"fs: byte-range locks -- vfs_lock_file/unlock_file, overlap conflict, STATUS_FILE_LOCK_CONFLICT"`

---

## 11. VFS Feature-Spoofing Stubs

**Release:** later

Return correct stub responses for Win32 queries that user-mode programs issue on every file system: ADS, ACL, volume flags, and reparse-point queries.

**Files:** `src/kernel/fs/vfs.c` (extend), `src/kernel/win32/file_info.c` (new or extend)

> [!NOTE]
> These stubs allow unmodified Win32 programs that probe filesystem capabilities to run without crashing. They must return the *correct* stub value (not random garbage), because programs make decisions based on the flags. Key stubs: ADS -- `FindFirstStreamW` returns `ERROR_HANDLE_EOF` (no streams); ACL query -- `GetFileSecurity` returns a minimal SD (Everyone:Full-Control, same as §4 of TODO-02); `GetVolumeInformation` flags -- `FILE_UNICODE_ON_DISK | FILE_CASE_PRESERVED_NAMES | FILE_PERSISTENT_ACLS` for NTFS/IXFS, `FILE_UNICODE_ON_DISK | FILE_CASE_PRESERVED_NAMES` for FAT32; reparse point -- `DeviceIoControl(FSCTL_GET_REPARSE_POINT)` returns `ERROR_NOT_A_REPARSE_POINT`.

- [x] ADS: `vfs_query_streams(node, ...)` returns 1 stream `"::$DATA"` with length = file size -- ready for NtQueryInformationFile(FileStreamInformation) when SSDT handler exists
- [x] Volume flags: `vfs_query_volume_flags(drive, ...)` returns per-FS attribute flags (NTFS/IXFS get PERSISTENT_ACLS; FAT32 gets UNICODE+CASE_PRESERVED only) + filesystem name string
- [x] Reparse point: `vfs_query_reparse(node)` returns `STATUS_NOT_SUPPORTED` for all nodes
- [x] ACL: `vfs_query_security(node, &size)` returns default SD (SY+BA=Full, WD=ReadControl) via `SeCreateDefaultSD(SE_SD_TYPE_DEFAULT)` -- infrastructure already exists in `default_sds.c`
- [x] Commit: `"fs: Win32 feature stubs -- ADS stream query, volume flags, reparse-point stub"`

---

## 12. SFN Numeric Tail Collision Avoidance

**Release:** 1

Current `fat32_make_short_name()` hardcodes `~1` when a name needs truncation. Windows generates `~1` through `~9`, then truncates to 5 chars for `~10` through `~99`. Without collision avoidance, creating two files with similar long names produces duplicate 8.3 entries -- corrupting the directory.

- [x] `fat32_generate_sfn(vol, dir_cluster, name, sfn)`: generates 8.3 SFN; if name doesn't need LFN, uses direct conversion; else tries `~1` through `~9` (6-char base), then `~10` through `~99` (5-char base)
- [x] `sfn_exists_in_dir()`: scans directory entries for matching SFN (case-sensitive 11-byte compare, SFNs are always uppercase)
- [x] Replaced `fat32_make_short_name()` in both `fat32_create_file_vol()` and `fat32_create_dir_vol()` with `fat32_generate_sfn()`
- [x] Commit: `"fs/fat32: SFN numeric tail collision -- ~1 through ~9, 5-char ~10+"`

**Test checkpoint:** Create 10 files with names `"LongFileName_01.txt"` through `"LongFileName_10.txt"` -- directory entries show `LONGFI~1.TXT` through `LONGFI~9.TXT` then `LONGF~10.TXT`. All 10 files readable by name. Verify on QEMU WHPX, TCG, bare metal.

---

## 13. FAT32 4 GiB Write Guard

**Release:** 1

FAT32 `file_size` is a 32-bit field in the directory entry -- max 4,294,967,295 bytes (4 GiB - 1). Writes that would push the file past this limit must fail gracefully with `STATUS_DISK_FULL` rather than wrapping the size field and corrupting the directory entry.

- [x] `fat32_file_write_vfs()`: checks `(uint64_t)offset + size > 0xFFFFFFFF` before write; returns -1 with klog warning
- [x] `fat32_vfs_truncate()`: checks `new_size > 0xFFFFFFFF` before truncate; returns -1 with klog warning
- [x] Both log: `"4 GiB file size limit: <filename>"`
- [x] Commit: `"fs/fat32: 4 GiB write guard -- reject writes beyond FAT32 file_size limit"`

**Test checkpoint:** Create a file, write exactly 4 GiB - 1 bytes -- succeeds. Write 1 more byte -- returns error, file size unchanged. Verify file is still readable. Verify on QEMU WHPX, TCG.

---

## 14. VFS Opportunistic Locks (Oplocks)

**Release:** later

Windows file system drivers support opportunistic locks that allow clients to cache file data locally for performance. `CreateFile` opens can break or request oplocks. Without oplock support, Win32 programs that request batch oplocks (e.g., compilers, editors) get `ERROR_SHARING_VIOLATION` or degraded performance.

> [!NOTE]
> Oplock types: **Level 1** (exclusive read+write cache), **Level 2** (shared read cache), **Batch** (exclusive, delays close for repeated open/close cycles), **Filter** (exclusive, read-only, non-breaking on writes). Modern Windows also has **Read**, **Read-Write**, **Read-Handle**, **Read-Write-Handle** lease types. Start with legacy Level 1/2/Batch which cover 95% of real-world usage.

- [x] `vfs_node.oplock_level` (NONE/LEVEL1/LEVEL2) + `oplock_owner` fields added
- [x] `vfs_request_oplock(node, owner_id, level)`: Level 1 exclusive (only if no existing), Level 2 shared (compatible with L2, not L1)
- [x] `vfs_break_oplock(node, access)`: called from `vfs_open()` before share-mode check; L1+write -> None, L1+read -> L2, L2+write -> None; logs each break
- [x] Level 1 (exclusive) and Level 2 (shared read) implemented; Batch and Filter deferred
- [x] `FSCTL_REQUEST_OPLOCK` / `FSCTL_OPLOCK_BREAK_ACKNOWLEDGE` ioctls: owner is [`05-storage-filesystems/TODO-05 §14`](TODO-05-win32-file-io-api.md#14-deviceiocontrol--fsctl-dispatch--oplock-ioctls) (`DeviceIoControl + FSCTL Dispatch + Oplock Ioctls`); the `vfs_request_oplock` / `vfs_break_oplock` kernel surface here is the consumer for that user-mode plumbing layer.
- [x] Commit: `"fs: VFS opportunistic locks -- Level 1/2 oplock grant, break on conflicting open"`

**Test checkpoint:** Open file with Level 1 oplock. Second open breaks oplock to Level 2 (notification logged). Third open with write access breaks to None. `FSCTL_REQUEST_OPLOCK` returns correct level. Verify on QEMU WHPX, TCG, VirtualBox, bare metal.

---

## 15. VFS_O_TRUNC End-to-End

`VFS_O_TRUNC` (0x10) is defined in [`include/kernel/fs/vfs.h`](../../include/kernel/fs/vfs.h) but `vfs_open` ignores it today; FAT32, IXFS, and NTFS open hooks all ignore the flags argument too. Callers that need POSIX `O_TRUNC` / Win32 `TRUNCATE_EXISTING` semantics must currently call `vfs_truncate(path, 0)` manually before `vfs_open` (see [`src/kernel/mm/boot_reserved.c`](../../src/kernel/mm/boot_reserved.c) `boot_reserved_blackbox_dump` for the canonical workaround). The 2026-04-30 design review of an in-place `vfs_open` patch surfaced two H findings + one M finding that turned this from "single-function plumbing" into a multi-subsystem rework -- this section enumerates all three prerequisites + the final wiring + cross-FS regression tests so the work has its own clean ownership boundary.

> [!WARNING]
> **Regression risk:** HIGH. Touches FAT32 dirent + cluster cache, VFS share-mode handle table, and cross-FS open-hook semantics. A wrong cached-state refresh corrupts on-disk file size; a wrong handle removal weakens share enforcement; a wrong directory policy makes the same VFS request return different results on different mounts.

- [x] FAT32 cached-state refresh in `fat32_vfs_truncate` -- refresh `f->file_size` / `f->first_cluster` / `node->size`; `scache_flush` after; use `f->dir_cluster` (not root) for subdir files.
- [x] Exact-slot handle cleanup in `vfs_open` via new `vfs_remove_handle_at`; legacy by-access remove kept for `vfs_close`.
- [x] Directory + TRUNC policy unification -- `vfs_open` masks `VFS_O_TRUNC` before FS dispatch on directories.
- [x] `VFS_O_TRUNC` wired into `vfs_open` -- post-FS-open dispatch; failure path closes + slot-clears + returns NULL; TRUNC without WRITE rejected.
- [x] FAT32 SFN-cache `f->sfn[11]` populated by `fat32_read_dir`; truncate + write-side dirent update use cached SFN (closes lowercase-LFN bug).
- [x] FAT32 dir cache + scache invalidation in `fat32_vfs_create` / `fat32_vfs_unlink` (unconditional after success).
- [x] BlackBox dir-skeleton creation made unconditional in `boot_storage.c`.
- [x] Cross-FS regression tests -- 3 IXFS variants pin TRUNC shrinks / no-WRITE rejected / dir silently masked. FAT32 variant TEST_PENDING.
- [x] 4 consumer retrofits to single-open `VFS_O_WRITE | VFS_O_CREATE | VFS_O_TRUNC`. Smoke: all 4 Phase-3 writers persist.
- [x] **FAT32 zero-cluster cache coherency** -- fixed in 01-boot-platform/TODO-12 §6: `fat32_read/write_sectors_multi` overlay/sync overlapping cache slots; FAT32 TRUNC round-trip test runs live (was TEST_SKIP).
- [x] Commit: `"fs: VFS_O_TRUNC end-to-end -- FAT32 cached refresh + exact-slot handle cleanup + cross-FS policy"`

**Test checkpoint:** Long file written, reopened with `VFS_O_TRUNC | VFS_O_WRITE`, shorter payload reads back at exact size with no stale tail (IXFS via unit test; FAT32 via smoke -- 4 Phase-3 writers persist). TRUNC without WRITE returns NULL. Directory + TRUNC silently masked at VFS layer. Smoke PASSes with no Phase-3 WARN cluster. Test on: QEMU WHPX, QEMU TCG, VirtualBox, bare metal.

> **Test runner:** `scripts\debug\kernel\run-fs-tests.bat` (SUITE=fs) | 4 new VFS_O_TRUNC sub-tests (3 IXFS + 1 FAT32, live since the TODO-12 §6 coherence fix) | 0 failures
>
> **Notes:**
> - **What shipped** -- `vfs_open` TRUNC dispatch + exact-slot handle cleanup; FAT32 SFN/dir/scache invalidation; 4 consumer retrofits; 3 IXFS tests + FAT32 TEST_SKIP.
> - **How it runs** -- BSP-only at every `vfs_open`; smoke confirms 4 Phase-3 writers persist artifacts.
> - **Downstream effects** -- Unblocks TODO-04 §8/§10/§11 + TODO-29 §2/§3 (6 deferred items); resolves the parked-prereq block on TODO-29 §2.
> - **Canonical doc** -- [`include/kernel/fs/vfs.h`](../../include/kernel/fs/vfs.h) + [`include/kernel/fs/fat32/fat32_internal.h`](../../include/kernel/fs/fat32/fat32_internal.h) `fat32_file::sfn`.
> - **Scope boundary** -- §15 owns VFS TRUNC + FAT32 SFN/cache + 4 retrofits; FAT32 zero-cluster scache vs disk-direct read coherency tracked as in-section follow-up.

> **Verified:** 2026-05-03 | this commit | 10/13 items + 3 follow-ups | build OK | tests 2743/2743 PASS | smoke PASS (KVM 2.51s)
> **Accepted:** [H] TRUNC runs while handle invisible to share enforcement -> XREF: 05-storage-filesystems/TODO-04 §15 (item: "VFS per-vnode share-mode locking" at line 354 -- dormant on BSP-only Phase-3)
> **Accepted:** [H] FAT32 truncate invalidates cache slot backing returned handle -> XREF: 05-storage-filesystems/TODO-04 §15 (item: "FAT32 cache-slot stability for live handles" at line 355 -- dormant on sequential writers)
> **Quality reviewed:** 2026-05-03 | Codex 5x (design + adversarial x2 + consistency + perf) | 2H+1M fixed, 2H accepted-XREF | scope: kernel-code-quality

---

## 16. VFS Rename Replace-Existing -- Atomic Temp-File Durable-Write Primitive

`vfs_rename(src, dst)` today returns `-1` when `dst` exists -- the dispatch in [`src/kernel/fs/vfs.c`](../../src/kernel/fs/vfs.c) lands in `fat32_rename_vol()` ([`src/kernel/fs/fat32/fat32_write.c`](../../src/kernel/fs/fat32/fat32_write.c)) which only rewrites the matched directory entry's name field; the prospective destination is never inspected. This blocks the canonical durable-write idiom (`open(.tmp) -> write -> rename(.tmp, target)`) that every history-preserving RMW writer needs (boot-trend rolling JSON, registry hive saves, ETW log rotation, BlackBox crash dumps, future Linux-compat ports). Without this primitive every caller has to ship a bespoke two-slot scheme.

**Files:** [`src/kernel/fs/vfs.c`](../../src/kernel/fs/vfs.c) (dispatch), [`src/kernel/fs/fat32/fat32_write.c`](../../src/kernel/fs/fat32/fat32_write.c) (rename impl), [`include/kernel/fs/vfs.h`](../../include/kernel/fs/vfs.h) (replace-existing flag), [`src/kernel/fs/fat32/fat32_ops.c`](../../src/kernel/fs/fat32/fat32_ops.c) (ops table glue), `src/kernel/test/test_fat32_rename.c` (NEW or extension).

> [!IMPORTANT]
> **Atomicity contract.** "Replace existing" means: if `dst` exists, free its cluster chain + remove its dirent FIRST, then re-target the `src` dirent to the destination name. On any failure mid-sequence, the FAT must remain consistent -- no half-freed chains, no orphaned dirents. The §6 fsck path is the safety net but must never see a state it has to repair on the happy path.

- [x] Added `VFS_RENAME_REPLACE_EXISTING` flag; new `vfs_rename_ex(old, new, flags)`; legacy `vfs_rename` wraps it with `flags=0`.
- [x] `vfs_node_ops::rename` now takes `uint32_t flags`; FAT32 + IXFS + NTFS-stub vtables + `nt_file.c` callsite updated.
- [x] `fat32_rename_vol` replace branch: order REMOVE dst dirent + LFN -> flush -> FREE dst chain -> flush -> RENAME src -> flush.
- [x] POSIX same-file no-op: src SFN == dst SFN returns 0 without FAT mutation.
- [x] Refuses dst = directory (klog WARN + -1).
- [x] VFS-layer open-handle gate (mirrors `vfs_unlink`); §15 follow-up owns share-mode polish.
- [x] FAT32 dirent + scache invalidation (`vol->dir_file_count = 0`) on success.
- [x] IXFS rejects `VFS_RENAME_REPLACE_EXISTING` explicitly until `ixfs_rename` grows destination-collision handling; signature plumbed through.
- [x] FAT walk bound from BPB data region, capped at FAT32 spec max `0x0FFFFFEF`; rejects malformed/reserved cluster pointers before `cluster_to_sector`.
- [x] Refuses non-first-cluster destinations (`dst_cluster != dir_cluster`) until cross-cluster LFN removal lands.
- [x] Unit tests: IXFS rejects flag, legacy `vfs_rename` routes via `_ex` shim, flag-bit consistency.
- [x] Commit: `"fs: VFS rename replace-existing -- atomic temp-file durable-write primitive (FAT32)"`

**Test checkpoint:** Unit tests cover IXFS rejection, legacy 2-arg `vfs_rename` routing through the new `_ex` shim, and flag-bit consistency. FAT32 replace-existing happy path + dst-open refusal exercised via smoke once a consumer (TODO-29 §3 boot-trend.json) writes through the primitive; the `fat32_zero_cluster` cache-coherency gap that previously gated `test_vfs_o_trunc_fat32_lowercase_lfn` was fixed in 01-boot-platform/TODO-12 §6 (that test now runs live), so a FAT32-specific replace-existing unit test is unblocked. Test on: QEMU WHPX, QEMU TCG, VirtualBox, bare metal.

> **Test runner:** `scripts\debug\kernel\run-fs-tests.bat` (SUITE=fs) | 3 new replace-existing sub-tests | 0 failures
>
> **Notes:**
> - `vfs_rename_ex(old, new, flags)` + `VFS_RENAME_REPLACE_EXISTING` flag; legacy 2-arg `vfs_rename` wraps with `flags=0` so every existing caller stays untouched.
> - FAT32 replace ordering REMOVE -> flush -> FREE -> flush -> RENAME -> flush; mid-sequence write fail leaves dst missing rather than a live dirent pointing at clusters in the free pool.
> - FAT walk bound derived from BPB data region, capped at FAT32 spec max `0x0FFFFFEF`; corrupted-FAT cycles + reserved-marker traps cannot hang rename under `vol->lock`.
> - Cross-cluster LFN tails not yet handled; replace-existing refuses any `dst_cluster != dir_cluster` -- bulletproof for the typical X:\Perf and X:\Diag layouts that fit in the directory's first cluster.
> - IXFS explicitly refuses `VFS_RENAME_REPLACE_EXISTING` until `ixfs_rename` grows destination-collision handling; signature plumbed through so the future fix is local.
> - Unblocks history-preserving RMW writers: TODO-29 §3 boot-trend.json + future registry hive saves, ETW log rotation, BlackBox crash dumps.
>
> **Verified:** 2026-05-03 | commit `847d9a1e` | 12/13 items + 1 follow-up | build OK | smoke PASS (KVM 2.530s)

> **Accepted:** [H] open-handle gate runs outside FAT32 vol->lock (TOCTOU window) -> XREF: 05-storage-filesystems/TODO-04 §15 (item: "VFS per-vnode share-mode locking" at line 354 -- inherited from existing `vfs_unlink` race; dormant on BSP-only Phase-3)
> **Accepted:** [H] FAT32 dir-cache eviction can detach the node tracked by VFS gate -> XREF: 05-storage-filesystems/TODO-04 §15 (item: "FAT32 cache-slot stability for live handles" at line 355 -- dormant on sequential writers)
> **Quality reviewed:** 2026-05-03 | Codex 7x (design + adversarial + 3x re-adversarial + consistency + perf) | 5H+2M+1L fixed, 3H accepted-XREF | scope: kernel-code-quality

---

## 17. FAT32 Volume-Lock Hold Time -- No Blocking Disk I/O Under the `cli` `vol->lock`

`fat32_vfs_unlink`/`fat32_vfs_rename`/the write path take `spin_lock(&vol->lock)` (an **unconditional `cli`** spinlock per [`include/kernel/sched/spinlock.h`](../../include/kernel/sched/spinlock.h)) and then call `fat32_delete_file_vol()` (scans + rewrites directory sectors) + `scache_flush()` **with interrupts disabled**. Each block read/write spins the disabled-interrupt window across real device I/O. In a tight caller (e.g. the BlackBox low-space cleanup loop in `02-kernel-core/TODO-01 §4` Phase 2 boot, which unlinks many files) this repeats dozens-to-hundreds of times and suppresses timer/watchdog progress on the degraded full-disk path -- a bare-metal hazard (CLAUDE.md "no MMIO/long work under cli").

**Files:** [`src/kernel/fs/fat32/fat32_ops.c`](../../src/kernel/fs/fat32/fat32_ops.c), [`src/kernel/fs/fat32/fat32_write.c`](../../src/kernel/fs/fat32/fat32_write.c), [`src/kernel/fs/fat32/fat32_internal.h`](../../src/kernel/fs/fat32/fat32_internal.h) (lock type), [`src/kernel/klog_disk.c`](../../src/kernel/klog_disk.c) (the disk sink's context rule), [`src/kernel/test/test_fat32.c`](../../src/kernel/test/test_fat32.c), [`src/kernel/test/test_klog.c`](../../src/kernel/test/test_klog.c).

- [x] The volume lock is a sleepable `mutex_t` held across each whole FAT32 operation, device I/O included, with interrupts on (Q150)
  - Same primitive as the VFS node lock and `sync_mutex`; Linux vfat and FastFAT hold one volume lock the same way. Priority inheritance answers the plan pass's starvation finding.
- [x] `fat32_lock()` refuses with no I/O when it cannot wait: panic, a caller off CPU 0, IRQL above APC, or the caller already holding it (counted in `lock_reentries`); a caller that cannot sleep tries once
- [x] Every volume entry point takes it: the `fat32_vfs_*` ops, open, close, read, write, `fat32_finddir`, `fat32_readdir_into`, `fat32_stat`, free-space counts, `fat32_mark_dirty`, `fat32_mark_clean`, `fat32_run_fsck`
  - The hidden and system check of a native overwrite and the `replace` commit read the directory under it (XREF: 02-kernel-core/TODO-12 section 44); create's numeric-tail scans and the overwrite truncate too (XREF: 02-kernel-core/TODO-12 section 43).
- [x] `fat32_file_read` takes the lock, so a reader no longer races writers on sector-cache slot bookkeeping (valid, sector, last_access)
  - Done in 02-kernel-core/TODO-12 section 44: FAT walks read into a private buffer and a read never writes a dirty sector back; only the slot bookkeeping race remains.
- [x] The directory listing is built and read under the volume lock: `fat32_read_dir`, `fat32_finddir` (through `fat32_open_node_locked`) and `fat32_readdir_into` never publish or read `dir_files` unlocked
  - A rebuild paused across a replace, delete or rename must not republish the old entry (02-kernel-core/TODO-12 section 44, round 5; Q150).
- [x] The klog disk sink drains only on CPU 0 with interrupts on, IRQL at most APC and no panic; otherwise the records stay in the ring, so an AP DPC or ISR never takes the VFS node lock or the volume lock
- [x] Commit: `"fs/fat32: drop blocking disk I/O out of the cli vol->lock window"`
- [x] The per-chain proof item moved to the FAT32 write-path performance work, where the chain cursor lives (XREF: 02-kernel-core/TODO-12 section 46)
- [x] Plan-pass findings outside this section are filed with their owners, each pre-existing and no worse under this design
  - A thread killed while it holds a kernel mutex: 03-memory-concurrency/TODO-06 (item "A thread terminated by another dies at a safe point, never inside a kernel lock").
  - WER with interrupts off, the boot watchdog pets and the live serial log buffer: 01-boot-platform/TODO-24 sections 13, 10 and 5.
  - AHCI per-port submission ownership and VirtIO gate admission: 05-storage-filesystems/TODO-01 sections 4 and 2. INT 0x2E enabling interrupts: 02-kernel-core/TODO-12 section 3.
  - A lookup's node recycled before the VFS takes its reference: section 23 here.
- [x] Round 1 fixes: the mutex owner check reads under its guard (`mutex_held_by_current`); every metadata change refuses a sealed volume (`fat32_lock_mutate`)
  - Also: close reports a refused lock and a failed write-back, stat reads the size under the lock, a chain free that stops early sets `needs_repair`, and a repair waits while `reclaims_pending`.
  - NVMe logs an I/O error only after releasing its queue gate, so a disk log sink cannot wait on the gate it holds.
- [x] Round 1 findings outside this section are filed with their owners: the VFS unlink and last-close races (section 23 here) and transitive priority inheritance (XREF: 03-memory-concurrency/TODO-08 section 11)
- [x] Round 2 fixes: `sleep_ms` with interrupts off waits on the monotonic clock, not `hlt`; an NVMe command that times out keeps its DMA page
  - Also: close writes back through `fat32_flush_disk` (FSInfo, then the cache); a read-only volume keeps a recounted FSInfo hint in memory; a failed cluster release sets `needs_repair`.
  - A metadata query whose stat fails fails (`STATUS_IO_DEVICE_ERROR`); `fat32_fsck` is internal and `fat32_run_fsck` refuses a repair on a sealed volume.
- [x] Round 2 findings outside this section are filed: unreferenced FILE_OBJECTs in the NT file services (XREF: 05-storage-filesystems/TODO-05 section 3), dirty marker on every mount (section 22 here)
- [x] Round 3 fixes: NVMe transfers run on a controller pointer (the wall-clock poll deadline added here was removed in round 5)
  - The interrupts-off sleep uses the TSC at the loader's rate before `mono_clock_init`; tests drive a private fake controller, never the live array; `nvme_flush` returns 0 or -1.
  - `needs_repair` also on a half-written allocation and a truncate cut that may land late; only a volume mounted read-only keeps FSInfo in memory.
- [x] Round 4 fixes: the timer tests measure an interrupts-off sleep on the counter it reads (its PM wrap and stall handling went with the deadline in round 5)
- [x] Round 5: the poll deadline is removed, its findings in rounds 4 and 5 all in its own code; NVMe polls count CAP.TO in milliseconds again
  - An interrupts-off `sleep_ms` reads the monotonic TSC or HPET, else the PM timer directly, before the loader's TSC rate (`sleep_poll_counter`); HPET and PM reads are bounded a millisecond.
  - A PIT sleep waits at least one tick (`pit_sleep_ticks`): at 100 Hz `sleep_ms(1)` was zero ticks, so a TCG NVMe wait gave up after microseconds and poisoned the queue.
  - An NVMe command spins on its completion (`NVME_COMPLETION_SPIN`) before sleeping a tick; `io_slept` counts the commands that slept.
  - An uncertain first-cluster link and a half-written chain link set `needs_repair`, so no clean marker covers the cluster they keep.
  - NVMe waits with interrupts on can run to a tick per counted millisecond: filed in 04-drivers-hardware/TODO-08 section 5 (item "NVMe timeouts on a wall clock").
- [x] Round 6: every NVMe poll asks once more after its last sleep (`nvme_poll_ms`), so a completion in the final millisecond is not a timeout
  - Admin and I/O completions, controller disable, enable and shutdown all poll through it.
  - The USB command gate counts its 30 s on the clock (one-tick sleeps made it about 300 s) and refuses its holder's own nested command: 01-boot-platform/TODO-19 section 5.
- [x] Round 7: the USB gate knows its holder before the scheduler runs (`msc_gate_owner_token`: the thread, else the CPU with bit 0 set)
- [x] Round 8: a directory extension whose link fails keeps its cluster and sets `needs_repair`, like every other kept cluster
- [x] Round 9: log rotations go through `vfs_rotate` (drop the older copy, then a plain rename), never a replace that deletes the live log first; a replace whose switch did not land sets `needs_repair`
- [x] Round 10: a rename whose old-entry removal is unconfirmed keeps the published new name (old name dropped from the cache, `needs_repair` set); log records go through `vfs_append_record`, at the log's real end
  - Since the completion pass the volume also turns read-only until repair, so nothing changes through either name meanwhile (below).
- [x] Performance pass 1: a freed chain goes in FAT sector order; a sequential read starts where the last stopped; a cleanup deletes through its open directory and keeps the listing
  - `fat32_free_chain` records the chain's runs, then releases them through `fat32_release_tail` (link by link only for a broken chain or no memory).
  - `fat32_read` keeps a read cursor checked against `fat_gen` and the first cluster; `fat32_dir_remove_entries` drops the file's slot from a whole listing instead of discarding it.
  - `vfs_unlink_in` deletes a child of an open directory with no path walk; the BlackBox cleanup uses it, so a low-space cleanup reads `Boot\` once.
  - An NVMe command's gate and completion waits spend one budget (`nvme_poll_budget`), shutdown's drain and SHST wait too.
  - The USB gate's deadline before a retry waits on lane-12's lease of `usb_msc.c`: 01-boot-platform/TODO-19 section 5 (item "The MSC command gate checks its deadline").
- [x] Performance pass 2: a full listing survives a delete as a prefix (`dir_listing_prefix`); a node keeps four read places (`FAT32_READ_POINTS`), so readers taking turns keep theirs
  - Past a shortened prefix, readdir and `fat32_finddir` read the directory again; emptying 200 files reads it twice, not 72 times.
- [x] Performance pass 3, a redesign after two passes named new shapes of the same two boundaries: the listing is a window with a continuation, read places are runs
  - `fat32_dir_listing_at` and `fat32_dir_listing_find` move the window on from where it stopped (`dir_base`, `dir_more`, `dir_cont_*`), so each part of a directory is read once.
  - `read_run[FAT32_READ_RUNS]` holds contiguous runs of the chain, as Linux's per-inode FAT cache does; a contiguous file is one run, and a read inside a run walks no link.
  - The NVMe tick-rounding overrun it raised again stays with 04-drivers-hardware/TODO-08 section 5 (item "NVMe timeouts on a wall clock").
- [x] Performance pass 4: a read takes at most one run slot and moves it along a fragmented chain, and a lookup that misses goes back to the first entry before the rest
  - Two readers in a fragmented file keep their places; lookups back and forth read one part of the directory per turn, not the rest of it first.
- [x] Performance pass 5, a redesign of both boundaries after three passes of new shapes: a name index per long directory, and reader places apart from the runs
  - `struct fat32_dir_index` (made on the first lookup past one listing) holds each window's start and a 16-bit hash per name; a lookup reads only windows whose hashes match, then past the index.
  - `read_end[FAT32_READ_ENDS]` keeps where each reader stopped; a read replaces the place it walked on from, so five readers of a fragmented file keep five places.
- [x] Performance pass 6: an index per long directory (four kept), a readdir that jumps through the index, and a read that replaces only the place it continued from
  - Full-path opens keep the subdirectory's index across the root lookup; a size change drops only the listing (`fat32_dir_listing_drop`), a delete marks the indexes shifted.
- [x] Performance pass 7: a delete counts the name its window lost (`removed[]`, `dir_index_base`), so readdir keeps jumping; truncation and overwrite keep the indexes
  - `fat32_dir_lookup` records the entry's directory and chain place in `fat32_dirent_loc`; only fsck's repair, which has no place, still marks indexes shifted.
- [x] Performance pass 8, a redesign: an indexed window is a fixed stretch of the chain (a fill stops at the next window's start), and readdir indexes a long directory itself
  - `dir_index_adopt` takes the first listing as window 0, so the index costs no extra read; two directories listed in turn each read one window a step.
- [x] Performance pass 9: a window starts at its first name's run, a create drops only its own directory's index, and a free leaves other files' read places
  - `fat32_dir_names_changed` replaces the volume-wide drop on create, rename and rmdir; `fat32_forget_chain` replaces the `fat_gen` bump on release; a complete index ends a reader past its last name.
- [x] Performance pass 10, a redesign: window w is the bytes w * 4096 on of the chain, so deleted stretches cost one window read; growth and truncation keep other files' read places
  - The index counts live names per window (`live[]`); `fat32_cut_chain` forgets the cut file's runs, a directory's new cluster links through `fat32_set_fat_link`, and an alias rename drops only its directory.
- [x] Performance pass 11: a failed replace drops the stale listing, an undone publish drops only its directory, and FAT's 65,536-entry directory limit is enforced
  - A longer directory made elsewhere still finds every name past what its index holds; tests build 2 MiB directories on an 8 MiB fixture.
- [x] Performance pass 12: a directory index is a small header and single pages (`dir_index_alloc`), so fragmented memory never leaves a long directory unindexed
  - `pmm_alloc_fail_runs_set` (test builds) fails one task's multi-frame runs; the alternating-listing test runs under it.
- [x] Performance pass 13: the index hashes names with SipHash-1-3 under a per-volume secret key, so chosen names cannot make a lookup reread every window

**Test checkpoint:** Delete a large directory on a FAT32 volume: every device read and write of the operation runs with interrupts on and the volume lock held (fixture callbacks record both), timer ticks keep counting, and a reentrant caller, or a caller with interrupts off while another thread holds the lock, gets an error with no device I/O (one with interrupts off and the lock free tries once and proceeds). Test on: QEMU TCG (device emulation), bare metal.

> **Test runner:** `scripts\debug\kernel\run-fs-tests.bat` (SUITE=fs): "FAT32: device I/O under the volume lock with interrupts on" and "FAT32: a caller that cannot wait is refused with no I/O"; `scripts\debug\kernel\run-boot-tests.bat` (SUITE=boot): "Klog: disk sink drains only where it may wait".
> **Notes:**
> - What shipped: `vol->lock` is a `mutex_t` taken through `fat32_lock()`/`fat32_unlock()` (`fat32_ops.c`), held across each whole operation with interrupts on; readers, lookups, the listing, stat, free-space counts, markers and fsck take it too.
> - How it integrates: refusals (panic, an AP, IRQL above APC, reentry) fail the operation as an I/O error; a caller that cannot sleep tries once; `klog_disk_flush` drains only where `klog_disk_flush_context_ok` allows.
> - Downstream effects: closes the round-5 listing races of 02-kernel-core/TODO-12 section 44 by construction; lock order is VFS node lock, volume lock, then nothing; `sync_mutex` stays outside it.
> - Canonical doc: the volume-lock comment at the top of `src/kernel/fs/fat32/fat32_ops.c`.
> - Scope boundary: device-cache barriers (the `scache_flush` ordering item), node lifetime after lookup (section 23) and the lower-layer findings filed above stay with their owners.

- [x] A fragmented delete still frees in cluster order with no contiguous memory: `fat32_run_list_sort` heapsorts the run chunks where they lie through single pointer pages (completion pass, P2)
  - `fat32_free_long_chain_without_contiguous_memory`: 620 runs, a 64-sector FAT, multi-frame runs failing.
- [x] The deletion checkpoint measures timer ticks during a large delete and a caller with interrupts off takes a free lock with its interrupts left off (completion pass, P3)
- [x] Section 22's duplicate "lookup past the 128th entry" item is closed against section 17's long-directory regression (completion pass, P3)
- [x] A rename reads the old entries' sectors into the cache before it publishes; a removal it cannot confirm leaves the new name and turns the volume read-only until repair (completion passes, P1 and P2)
  - No change through either name can follow, so the next mount gets two equal entries, which its repair reduces to one.
  - Tests: `fat32_rename_refuses_unreadable_old_entry` (the old sector failing at each read), `FAT32: a rename keeps a name after an unconfirmed removal` (writes refused after).
- [x] The first write of a session puts the in-use marker (FAT[1] bit 27 clear) on the device before anything else, on every FAT32 volume, so the next mount repairs what the session left (completion pass, P1)
  - `fat32_dev_write` is the one path to the device; `fat32_set_dirty_marker` writes the marker directly, never carrying the cached FAT sector's pending changes out with it.
  - Test: `fat32_first_write_marks_volume_in_use` lets only the first write land and remounts. Section 22's marker item is built by this.

- [x] A marker that cannot be read at mount does not count as written: the session's first write puts it on the device (reconciliation pass, P1)
  - Test: `fat32_unreadable_marker_still_marked`.
- [x] A mount's first-sector mirror repair leaves both copies saying in use (reconciliation pass, P2)
  - Test: `fat32_mirror_repair_keeps_marker`; covered since by the rule below.
- [x] Two rename-recovery findings of the reconciliation pass are filed in section 24, and section 22's remount tests are reopened there (reconciliation pass, P2 and P3)

- [x] Until the clean marker is staged, every write of a FAT copy's first sector goes out with the in-use bit, so no copy read before the marker puts the clean bit back (reconciliation pass, P1)
  - One rule in `fat32_dev_write` replaces the mirror-repair special case. Test: `fat32_stale_marker_sector_keeps_in_use`.
- [x] A clean shutdown flushes the pending metadata before it seals the volume, so a session whose changes were all cached marks the volume in use first (reconciliation pass, lead)
  - Test: `fat32_shutdown_flush_marks_in_use_first`.
- [x] Buffers go out as given only once the clean marker is staged, not once the volume is sealed, so a shutdown retried after a failed flush still marks the volume in use first (reconciliation pass, lead)
  - Test: `fat32_shutdown_retry_marks_in_use_first`.
- [x] An orderly shutdown seals every mounted FAT32 volume (`fat32_seal_mounted`), so a written D: is not repaired in full at its next mount (performance pass, P2)
  - `fat32_volume_from_root` refuses another filesystem's root. Test: `fat32_shutdown_seals_every_mounted_volume`.
- [x] A device that refuses the in-use marker is asked once per flush, not once per dirty sector, and a volume left dirty is not flushed again at shutdown (performance pass, P2)
  - `scache_write_blocked`; `fat32_mark_clean` returns whether it staged the marker. Test: `fat32_failed_marker_tried_once_per_flush`.
- [x] A clean shutdown writes back the cached FAT and directory sectors even when FSInfo fails, and leaves the volume dirty (performance pass, P2)
  - Test: `fat32_shutdown_flushes_cache_past_fsinfo_failure`.

- [x] The clean marker sets only bit 27 of FAT[1] in each FAT copy, so a shutdown keeps the entry's high four bits (reconciliation pass, P2)
  - Test: `fat32_clean_marker_keeps_fat1_high_bits`.
- [x] A volume mounted read-only is sealed at shutdown with nothing written and no failure reported; one forced read-only later still reports (reconciliation pass, P2)
  - Test: `fat32_read_only_mount_seals_without_failure`.

> **Verified:** 2026-12-13 | commit `9f2c77c8c` | all items | build OK | full suite 73641 kernel + 17 user-mode passed, smoke matrix 50/50
> **Quality reviewed:** 2026-12-13 | Codex 50x (plan, round, performance, completion, reconciliation) | every P1/P2 fixed and named above, rename recovery filed in section 24 | scope: kernel-code-quality

---

## 18. Post-Ship Follow-Up Backfill (orphan cohort 2026-07-31)

**Release:** later

Items moved here VERBATIM from their original, already-stamped sections, where they were unreachable: the triage oracle classifies a stamped section DONE without reading its body, so an item appended after the stamp is invisible to every later pass. Source section noted per group. Cohort context: `todo/overnight-runner-improvements/overnight-runner-improvements-v05.md` item 3.

From the stamped section 15:
- [ ] **VFS per-vnode share-mode locking** -- unlocked window between `vfs_add_handle` and `ref_count++` lets concurrent opens skip the share check; TRUNC dispatch lengthens it. Dormant on BSP-only Phase-3.
  - Security consequence found 2026-09-03 (Codex design review of `02-kernel-core/TODO-12-native-api-ssdt.md` §32, items 1-2): this same missing lock is why `FILE_OBJECT.path` cannot safely become a shared canonical path across aliased handles on rename -- an opener can race a concurrent rename and re-authorize `NtSetInformationFile` unveil checks against a stale or wrong name. A namespace-lock design spanning open resolution through rename publication (not a caller-local lock in `nt_file.c`) closes both gaps at once. -> XREF: `02-kernel-core/TODO-12-native-api-ssdt.md` §32 (items 1-2, blocked on this)
- [/] **FAT32 cache-slot stability for live handles** -- built in section 21 (finddir nodes held apart from the listing); closes with its review
  - rebuilds can reassign a `dir_files` slot a live handle aims at. TODO-12 §6 shipped identity-preserving reset (same dir + SFN keeps state); full fix = per-open vnode alloc or pinning.
  - Confirmed 2026-09-03 (same review): `fat32_dir.c:544-574`'s own comment says a slot reassigned to a DIFFERENT occupant is "a tracked node-lifetime gap" -- this is why `vfs_node` cannot be treated as a stable security-authority object for a canonical path until this lands. -> XREF: `02-kernel-core/TODO-12-native-api-ssdt.md` §32 (items 1-2, blocked on this)
- [x] **FAT32 vol->lock concurrency overhaul** -- built in section 17: `vol->lock` is a `mutex_t` held across each whole operation with interrupts on, readers and lookups included.
- [ ] **vfs_unmount filesystem hook** -- `vfs_unmount()` only clears the mount table; add a per-FS unmount op so FAT32 can flush + `fat32_mark_clean` + `blkdev_sync` on clean unmount (today only the ACPI shutdown path clean-marks X:).
From the stamped section 16:
- [x] **Cross-cluster LFN removal** -- `fat32_dir_remove_entries` follows the run along the chain from where lookup recorded its start; the refusals in delete and replace-existing are gone.
- [x] FIELD DEFECT 2026-07-30: `vfs_rename_ex` failed on `boot-trend.json.tmp`. Root cause: the source's on-disk short name carried the tail create gave it, which a re-derived guess could not find.
  - Closed by `fat32_dir_lookup`; see the rename item in section 4.

- [x] FAT32 replace-existing: at every write of a sweep, the destination is the old file or the new one, its chain stays allocated, and no two names own one chain.
  - Order: source data flushed, source entry removed, destination entry switched in one sector, old chain freed. A crash before the switch costs only the unpublished new data, and the caller never saw success.
  - The sweep models lost writes in submission order. A device's volatile cache can still reorder them, tracked in the `scache_flush` item below against the `vol->lock` overhaul above.

From the TODO-10 §26 docs pass (2026-09-30), measured on the image the smoke test had just booted:
- [x] BlackBox volume failed `fsck.fat -n` after ONE boot: an LFN run crossing a directory cluster was written by adding to a sector number, so its tail landed in the next cluster on disk
  - `X:\Tools` `.` slot held `BOOT-R~1.JSO` because `fat32_lfn_write_slots` assumed contiguous clusters. It now walks the chain; `fat32_find_free_dir_slots` extends until the run fits, zeroes through the write-through path before linking, and scrubs bytes past the first `0x00`.
  - Also shipped: `dir_chain_valid` refuses a corrupt chain before any scrub, `fat32_last_cluster` is the one upper bound, `fat32_validate_bpb` refuses a short FAT, and the numeric tail follows a short base. Tests: `src/kernel/test/test_fat32.c`, each failing on the old driver; `fsck.fat` no longer reports the two defects on a booted image.
- [ ] Triage what `fsck.fat -n` still reports after one boot: a 0-byte `Logs\Serial\Serial_*.log` holding a cluster chain, and FSInfo free count off by 38 (dirty bit set, so possibly the hard stop)
  - `fat32_create_file_vol` allocates a first cluster at create, which is the likely source of the first. The orphaned `random-seed.new` run and the wrong `boot-trend.json.tmp` checksum belong to the delete and rename items in sections 4 and 16.
- [ ] Decide trailing-dot and trailing-space handling: Win32 strips them, so `FOO.` should mean `FOO`, but FAT32 only refuses the collision today and `FOO.` creates a file named `FOO`
  - Owner is the Win32 path layer rather than this driver. Found by the 2026-11-07 rename review.
- [ ] A replace keeps the destination's stored spelling, so `report.json` replaced through the name `REPORT.JSON` stays `report.json`
  - Windows takes the new spelling. Fixing it means writing fresh entries, which brings back the two-owner window the single-sector switch avoids, so it needs its own design.
- [ ] `scache_flush` writes dirty sectors in cache-slot order, so metadata dependencies are not ordered on the way to disk
  - A cached dirent or FAT link can reach the disk before what it references. Directory extension, rename and truncate now order their phases with flushes; `fat32_create_dir_vol`'s dot entries and other publish paths do not.
  - The device's volatile cache is also unordered: the device sync's `sync_mutex` is never taken under `vol->lock` (a flush callback may take the volume lock), so replace and rename order writes only as far as the device. Since section 17 the volume lock is sleepable, so a barrier is a `blkdev_sync` under it that bypasses `sync_mutex`'s dirty gate.
  - Who needs it: a power cut in a rename to a free name can lose both names, so a registry hive on a FAT32 volume that is being renamed to be kept is lost (review of 02-kernel-core/TODO-35 §7, 2026-12-20). Test: two entries in two sectors, and a drive cache that stores the removal first.
  - Also confirmed on disk: the `~1` collision in the rename item above. LFN `boot-trend.json.tmp` sits over SFN `BOOT-T~1.JSO` with a wrong checksum, and `X:\Perf\boot-timeline.json` is absent.
- [ ] Mount FAT32 volumes with 1024-, 2048- and 4096-byte logical sectors (4Kn disks and large USB drives formatted by Windows)
  - Done when a 4Kn FAT32 image mounts, reads, writes and passes `fsck.fat -n`, with a unit test on a 4096-byte fixture.
  - Today the driver works in 512-byte sectors throughout (`sector_buf`, `cluster_to_sector`, the FAT and FSInfo offsets), so `fat32_bpb_check` refuses any other size rather than misread it (XREF: `todo/00-infrastructure/TODO-01-developer-tooling-stack.md` section 16).
- [x] fsck never frees or repairs on a FAT it could not read, and read-only fsck writes nothing (found by the TODO-07 §17 rotation test review, 2026-11-09).
  - `fat32_read_fat_entry()` (`fat32_core.c`) reports a failed read; `fat32_get_fat_entry()` wraps it for callers that only follow chains. fsck's chain walk, directory chain step and lost-cluster scan use the checked form, so an unreadable entry marks the walk incomplete instead of ending a live chain.
  - `fat32_compare_repair_fats(vol, fix)` rewrites FAT2 only with `fix` and returns -1 for an unreadable sector or the count still wrong. fsck returns -1 before any repair on -1, and counts a stale mirror as an error; mount passes fix=1.
  - Tests in `test_fat32.c` (`TEST_CAT_FS`): read-only fsck reports a stale mirror and leaves it; an unreadable FAT sector repairs nothing; a FAT sector failing after the compare keeps a live tail. Each failed its control (old behaviour restored, build OK).

**Test checkpoint:** per moved item; each carries its original acceptance text.

---

## 19. Create options: share access, file attributes and the create race

**Release:** 1

> **Spawned-by:** root

> **User impact:** two opens that each check sharing can both pass before either takes its slot, and setting a file's attributes on IXFS rewrites its permission bits.

Filed from the plan review of `02-kernel-core/TODO-12-native-api-ssdt.md` section 35, whose `NtCreateFile` took its native `ShareAccess` and `FileAttributes` without acting on them. Section 43 of that file now passes the explicit share mask through; this section keeps the one-step reservation, metadata-only access and file attributes. It extends the share-mode check of section 8 (-> XREF: section 8) and does not re-cover the per-node handle list built there.

- [x] `vfs_open` takes an explicit share mask (zero shares nothing) and `NtCreateFile` enforces `ShareAccess` through it (delivered by 02-kernel-core/TODO-12 section 43, `VFS_O_SHARE_EXACT`)
- [ ] Desired access maps to read, write and delete sharing: `FILE_WRITE_DATA`, `FILE_APPEND_DATA` and `DELETE` count, an attributes-only open does not
- [ ] A share reservation is checked and taken in one step against the node, kept with its open, and released on its close or a failed open
- [ ] The filesystem create/open takes the disposition and reports what it did, so two `FILE_CREATE` calls give one success and one `STATUS_OBJECT_NAME_COLLISION`
- [ ] `set_attr` takes Windows file attributes on every filesystem; IXFS stores them without touching its permission bits, and `NtCreateFile` sets them on a created file
  - Includes FILE_SUPERSEDE and FILE_OVERWRITE_IF on a missing name: the created entry carries the asked attributes (today ARCHIVE alone, and Ob drops the truncate, so `replace` never runs; XREF: 02-kernel-core/TODO-12 section 44).
- [ ] Commit: `"fs: create options -- share access, attributes, one create"`

**Test checkpoint:** a share-nothing open refuses a second open, a reverse close order keeps the remaining reservation, two racing `FILE_CREATE` calls give one success, and an IXFS file keeps its permissions after its attributes are set and it is reopened.

---

## 20. Byte-range locks the Windows way

**Release:** 1

> **Spawned-by:** root

> **User impact:** a program holding an exclusive lock on a record still sees another program overwrite it.

Filed from the plan review of `02-kernel-core/TODO-12-native-api-ssdt.md` section 35. Section 10 built the lock list and its conflict test (-> XREF: section 10); its note that Windows enforces locks above the kernel is wrong, since the file system refuses a conflicting read or write. This section does not re-cover the lock list.

- [ ] A lock is owned by its open (file object), process and key; `NtUnlockFile` and close release only that owner's locks
- [ ] Reads and writes that overlap another owner's lock fail with `STATUS_FILE_LOCK_CONFLICT`, and a shared lock refuses its holder's own write
- [ ] Commit: `"fs: byte-range locks owned by the open and enforced on I/O"`

**Test checkpoint:** a second open in the same process cannot release the first open's lock, a conflicting write leaves the file unchanged, and the shared holder's own write is refused.

---

## 21. FAT32 chain reads that fail, and nodes a handle holds

**Release:** 1

> **Spawned-by:** root

> **User impact:** one unreadable FAT sector cut a file's tail away on its next write, and listing a second folder turned an open file's handle into another file.

Filed from round 3 of the `02-kernel-core/TODO-12-native-api-ssdt.md` section 35 review, whose findings landed in this driver and not in the native call layer, so they are built and reviewed here (-> XREF: 02-kernel-core/TODO-12 section 35). It closes the "FAT32 cache-slot stability for live handles" item of section 18.

- [x] A FAT that cannot be read is an error, never the end of a chain: read, write, stat and listing walks use `fat32_next_cluster_checked`, and `fat32_next_cluster` is gone
- [x] A chain grows only where it truly ends: `fat32_extend_chain` allocates, zeroes and links one cluster, and frees it when the link fails
- [x] A write past the end that stores no byte leaves the file's size
- [x] `finddir` hands out nodes from `open_files[]`, apart from the listing: a held node keeps its slot, the same file found again gets the node it has, a free slot is reused least recently looked up first
- [ ] Commit: `"fs/fat32: chain reads that fail are errors; nodes a handle holds keep their slot"`

**Test checkpoint:** `FAT32: an unreadable FAT keeps the chain`, `a failed write past the end keeps the size`, `a listing past an unreadable FAT is an error` and `an open node survives another listing` pass, and each fails with its fix removed.

---

## 22. Backend findings of the native file services review

**Release:** 1

> **Spawned-by:** root

> **User impact:** a failed FAT mirror write cross-linked two files, a delete-on-close temporary file on FAT32 stayed on disk, a truncating open could lose a concurrent write, and an NTFS folder listing stalled or showed a size of 0.

Filed from the review of `02-kernel-core/TODO-12-native-api-ssdt.md` section 35, whose findings in the VFS and filesystem drivers are built and recorded here rather than in the native call layer (-> XREF: 02-kernel-core/TODO-12 section 35). IXFS findings belong to `05-storage-filesystems/TODO-06` and NTFS ones to `05-storage-filesystems/TODO-02`; they are listed here so the review's backend work has one record.

- [x] A block or chain that cannot be read is an error, never end of file: IXFS and FAT32 reads (7e13ee3c6), a FAT32 chain that ends inside the file (85d0ad2ae)
- [x] A failed IXFS cache refill names no block on half-written bytes (33dab0e97)
- [x] A directory listing takes no node per child: IXFS, FAT32 and NTFS fill `vfs_dirent.st` (d4e8f4d4f; NTFS size and times from the index)
- [x] `fat32_extend_chain` frees a new cluster only once every FAT copy ends the chain again; otherwise it stays allocated
- [x] FAT32 `finddir` chooses and fills a slot under `vol->lock`, names the node's directory, and keeps the directory slot of a held node
- [x] `vfs_truncate_node` publishes the new size under the node's write lock; `vfs_open` no longer sets it after the unlock
- [x] NTFS `finddir` fails when the child's MFT record cannot be read, instead of a node of size 0
- [ ] A node a lookup returns holds no reference until `vfs_open` counts it: take the reference inside the FAT32 and NTFS lookup, released on a failed open
- [ ] A listing walks each directory block once per batch: a resumable VFS directory cursor replaces the per-index restart in IXFS and NTFS
  - Performance pass of 02-kernel-core/TODO-12 section 35: a 1,024-entry IXFS listing copies about 2 GiB of directory blocks; done when block reads are linear in entries.
- [x] A FAT32 transfer keeps its cluster position across 64 KiB chunks instead of walking the chain from `first_cluster` for each one
  - Writes start from the proven chain cursor (`fat32_chain_known`); reads from the read cursor of section 17's performance pass. Both drop when `fat_gen` or the first cluster changes.
- [x] A FAT32 directory lists and opens every entry, not only its first 128 (`FAT32_MAX_DIR_ENTRIES`)
  - Built in section 17's performance pass 3: the listing window moves through the directory; "FAT32: a long directory lists and opens every entry" lists and opens all 300.
- [ ] A FAT32 delete of a listed file finds its entry from the place the listing recorded, not by scanning the directory from its start
  - Performance pass 1 of section 17: emptying a listed directory still reads every cluster before each target. Done when it reads each directory cluster a bounded number of times.
- [ ] A write that replaces a whole block (IXFS) or cluster (FAT32) does not read the old contents first
  - FAT32 half delivered by 02-kernel-core/TODO-12 section 43: a write moves only the sectors it touches and reads none it covers whole. IXFS remains.
  - IXFS work is owned by 05-storage-filesystems/TODO-06; done when a cold aligned overwrite issues no device reads for the replaced blocks.
- [ ] FAT32 rename leaves delete-on-close targeting the old name
  - P1, 02-kernel-core/TODO-12 section 43 plan pass at `2e50fcfa3`, `src/kernel/fs/fat32/fat32_ops.c:654-659`
  - Recommendation: Update the retained node's name and authoritative SFN as part of the locked rename, or perform final deletion by validated retained directory-entry identity. Test rename, old-name reuse and final close together.
- [ ] The slot lock does not protect the directory entry being published
  - P1, 02-kernel-core/TODO-12 section 43 plan pass at `2e50fcfa3`, `src/kernel/fs/fat32/fat32_ops.c:573-585`
  - Recommendation: Protect listing rebuild, matching and publication with a common sleep-capable ownership mechanism, or use caller-owned directory snapshots. Add a concurrent two-directory lookup and write regression that checks both files independently.
- [ ] The mirror regression checks only the primary FAT
  - P3, 02-kernel-core/TODO-12 section 43 plan pass at `2e50fcfa3`, `src/kernel/test/test_fat32.c:2439-2446`
  - Recommendation: Inject transient and persistent secondary-FAT failures, including device write failure during cache flush. Read both FAT copies independently after recovery and verify that neither points to a free cluster.
- [ ] The truncate regression cannot detect the original race
  - P3, 02-kernel-core/TODO-12 section 43 plan pass at `2e50fcfa3`, `src/kernel/test/test_vfs.c:326-345`
  - Recommendation: Exercise truncate-on-open with a controlled concurrent extending write and subsequent append, then verify the complete contents and final size.
- [ ] NTFS recovery and extended enumeration remain unverified
  - P3, 02-kernel-core/TODO-12 section 43 plan pass at `2e50fcfa3`, `src/kernel/test/test_ntfs_parse.c:336-372`
  - Recommendation: Make the child record readable after an injected failure and assert its recovered size. Exercise native extended enumeration with the pool held full, including exhaustion and restart.
- [ ] An exclusive create: IXFS and FAT32 `create` refuse an existing name with a distinct result under their namespace lock, and `vfs_create` maps it to `VFS_OPEN_EEXIST` (XREF: 02-kernel-core/TODO-12 section 43).
- [ ] A driver create returns the node it made, held: `vfs_open_node` opens it (no re-lookup a replacement can win), withdraws it on a given-up open, and FILE_OPEN_IF reports FILE_CREATED only for it (XREF: 02-kernel-core/TODO-12 sections 43 and 49).
  - `vfs_ops.create_node` and the `vfs_open_node` path that opens the node it returns are built, and IXFS has it (02-kernel-core/TODO-12 section 49); FAT32 still creates by name.
- [ ] A lookup says whether the name is absent or could not be read: `finddir`, `walk_path` and `vfs_stat` carry a typed outcome, so a device read failure is an I/O error, not `VFS_OPEN_ENOENT` (XREF: 02-kernel-core/TODO-12 section 43).
- [ ] An append-only open (FILE_APPEND_DATA alone) writes, each write at the end of the file under the node's write lock, and never truncates (XREF: 02-kernel-core/TODO-12 section 43).
- [x] A refused open says why: a share conflict is STATUS_SHARING_VIOLATION and a pending delete STATUS_DELETE_PENDING through NtCreateFile (built in 02-kernel-core/TODO-12 section 43: `VFS_OPEN_E*`).
- [ ] Raw `vfs_open`/`vfs_close` keep an open identity: two raw opens of one file with different access close their own share slots in either order (XREF: 02-kernel-core/TODO-12 section 43).
- [ ] Two opens at once never get one share slot: the share check, the slot and the reference count change in one hold (XREF: 02-kernel-core/TODO-35 section 9)
  - `vfs_open_node` in `src/kernel/fs/vfs.c` looks for an inactive slot and marks it active without a lock, so two CPUs can take the same one, and either close gives up the other's
  - Done when a two-CPU test of opens and closes of one file never loses a sharing refusal
- [ ] Delete-on-close deletes on IXFS, the system drive: IXFS nodes name no directory (`node.parent` is NULL), so `vfs_close_as` cannot unlink them
  - Found in 02-kernel-core/TODO-12 section 43. Done when a delete-on-close file on C: is gone after its last handle closes.
- [ ] One final closer: two closes of a delete-pending file cannot both skip the unlink; the last reference is chosen once and pins the node through unlink and driver close (XREF: 02-kernel-core/TODO-12 section 43)
- [ ] A FAT32 name recreated between unlink and close gets a node of its own: a deleted node gives up its directory slot identity under the volume lock (XREF: 02-kernel-core/TODO-12 section 43)
- [ ] FAT32 links a new cluster only after it is zeroed (`fat32_zero_cluster` result checked in extend, first write and create) and after its allocation reached disk (XREF: 02-kernel-core/TODO-12 section 43)
- [ ] A failed IXFS overwrite of an inline file keeps its bytes: the truncated inode is built in a copy and published only after it is written (XREF: 02-kernel-core/TODO-12 section 43)
- [ ] NTFS stat fails, not zeroes, when the MFT record cannot be read, and a data attribute in an extension record gives the true size (XREF: 02-kernel-core/TODO-12 section 43)
- [ ] The read-only file attribute holds: queries report it, a write, overwrite or supersede open is STATUS_ACCESS_DENIED, delete-on-close and a delete disposition STATUS_CANNOT_DELETE (XREF: 02-kernel-core/TODO-12 section 43)
  - Reuse the `VFS_ATTR_*` bits and the `vfs_ops.replace` commit step that 02-kernel-core/TODO-12 section 44 added for hidden and system files.
  - Queries (FileBasicInformation, FileNetworkOpenInformation, NtQueryAttributesFile) report every stored FAT32 attribute, hidden and system included, so a query result reused on an overwrite is accepted (XREF: 02-kernel-core/TODO-12 section 44).
- [ ] Directory opens honour native ShareAccess: share accounting with no 4-slot limit per node, so a directory many processes open is not refused (XREF: 02-kernel-core/TODO-12 section 43)
- [ ] A create walks the parent once: the driver create returns the new child, so `vfs_open_node` neither re-walks nor has FAT32 flush its cache for that walk (XREF: 02-kernel-core/TODO-12 section 43)
- [x] A FAT32 lookup finds a name past the 128th entry of a directory (the same work as the listing item above)
  - Built in section 17's performance pass 3: "FAT32: a long directory lists and opens every entry" opens all 300.
- [ ] A FAT32 path walk keeps its parents' listings: lookups are cached per directory, so a repeated open of `A\file.txt` does not re-read the root and `A`
  - Found in 02-kernel-core/TODO-12 section 43 (performance pass at `f358ff39d`). Today the volume keeps one listing and each component evicts the last. Done when a warm nested open reads no directory cluster.
- [ ] An unlink rechecks under the driver lock that no open handle or creation holds its target (XREF: 02-kernel-core/TODO-12 section 49)
  - `vfs_unlink` and `unlink_one` read `ref_count` before the driver lock, so a create or open published after that read loses its file.
  - Distinct from the last-close delete of a delete-on-close file, which deletes its own node; IXFS first, the FAT32 pin item below is its twin.
- [ ] A FAT32 node is pinned from lookup through a destructive open: a slot `finddir` hands out cannot be reused by another lookup between the driver's open check and `ref_count++` (XREF: 02-kernel-core/TODO-12 section 44)
- [ ] A truncate or replace never frees clusters a shared reader is still reading: readers and the cut share one sleepable lifetime rule, or freed clusters wait for readers of the old chain to drain (XREF: 02-kernel-core/TODO-12 section 44)
- [x] Every writable FAT32 mount sets the dirty marker before its first write, not only BlackBox (`partition.c`), so a session that ends without a clean marker is repaired at the next mount
  - Built in section 17's completion pass: `fat32_dev_write` marks the volume in use before the first write of a session.
- [ ] A half-written allocation and a truncate cut that lands late are each repaired after a remount of a volume that mounted clean: write-back, a fresh `fat32_init`, and the volume checked
  - Consumer: `needs_repair` and `reclaims_pending` withhold the clean marker after a replace that kept a chain (02-kernel-core/TODO-12 section 44); until section 17 a volume that mounted clean kept its old marker.
  - Also a consumer: a cluster release that fails sets `needs_repair` (section 17 round 2); on a non-BlackBox volume that withheld marker is the only thing that would send the next mount to repair.
  - So do a half-written allocation and a truncate cut that may land late (section 17 round 3); test them through write-back and a remount of an initially clean volume.
- [x] The repair keeps a lost chain allocated and reports it, instead of freeing it (`test_fat32_fsck_keeps_lost_chains`; landed with 02-kernel-core/TODO-12 section 44); recovering it to `FOUND.NNN` is 02-kernel-core/TODO-12 section 45
  - A replace whose entry write could not be verified leaves the old chain allocated for exactly this (02-kernel-core/TODO-12 section 44); freeing it loses the contents a failed NtCreateFile promised to keep.
- [x] The final unmount closes admission to every mutation, not only a replace, under `vol->lock` before staging the clean marker, and keeps it closed through the shutdown flush
  - Shipped by section 17 round 1: every metadata change takes `fat32_lock_mutate`, which refuses a sealed volume until `fat32_mark_dirty`.

**Test checkpoint:** `FAT32: a half-linked cluster stays allocated`, `FAT32: an open node keeps its directory`, `VFS: a truncate publishes the size under its lock` and `ntfs: a listing needs no node per entry` pass, and each fails with its fix removed.

---

## 23. A FAT32 node found by lookup stays that file until the VFS claims it

**Release:** 1

> **Spawned-by:** §17 (review)

> **User impact:** with every open-file slot in use, two lookups at once can hand the first caller a node that now names a different file, so its write or truncate lands in the wrong file.

`fat32_open_node` picks an `open_files` slot whose `ref_count` is zero and returns its node; the VFS raises `ref_count` only after path traversal, the share check and the open callback (`vfs_open_node`), so a second lookup in that window can recycle the slot. Found by the plan pass of section 17; it predates the volume lock, which closes no part of it.

- [ ] A lookup reserves the slot it returns under the volume lock, and the reservation passes to the VFS reference or is dropped on a failed open and after an intermediate path component
  - The native overwrite of 02-kernel-core/TODO-12 section 44 raises the stakes: the reused node is truncated and replaced, so another file loses its contents (plan pass at `310fc4ab8`, P1).
  - P1, plan pass of section 17 at `638251ab0`, `src/kernel/fs/fat32/fat32_ops.c:744-801`, `src/kernel/fs/vfs.c:548-653`
  - The check for a missing file walks folders the same way, so a recycled folder node can make a whole hive journal look absent (02-kernel-core/TODO-14 §17, round 2, P1); pin each folder there too
  - Test: one recyclable slot, two different names looked up before either open completes, one of them opened for truncate; each caller writes its own file.
- [ ] Unlink and a replacing rename refuse a target that an open claimed after the VFS checked `ref_count`, rechecked under the volume lock before any cluster is freed
  - P1, round 1 of section 17 at `1517216ea`: `vfs_unlink` (`src/kernel/fs/vfs.c:969-973`) and `vfs_rename_ex` check the reference, then call the driver; a thread preempted between the two lets an open complete, and its handle then reads freed clusters. Predates the volume lock: kernel threads are preempted at any tick.
  - Test: an open completed between the VFS check and the driver call; the unlink fails and the handle still reads its own bytes.
  - Section 24 put the recheck in the driver (`fat32_entry_in_use`, `src/kernel/fs/fat32/fat32_write.c`), for an open that has its reference; the window before the reference is what is left (plan pass of section 24, P1).
  - IXFS has the same window and no recheck in its driver at all (`ixfs_unlink`, `src/kernel/fs/ixfs/ixfs_ops.c`): a retired node slot can be reused while the open still holds it, so its writes reach another file. Cover both file systems, each with the test.
  - IXFS needs no race for it: `vfs_unlink` goes on when its own lookup fails for want of memory, and the driver frees the open file's blocks (P1, reconciliation 3 of 02-kernel-core/TODO-14 §17). The driver check must know the last close of a delete-pending file from any other delete, as FAT32 does.
  - Test: a file held open, the first allocation of the unlink refused; the unlink fails and the file keeps its inode and blocks.
- [ ] The last close of a node is elected once, so two closes of a delete-pending file cannot both see another open and skip the delete
  - P2, round 1 of section 17: `vfs_release` (`src/kernel/fs/vfs.c:739-756`) reads `ref_count` before the driver close and decrements after it, unlocked; a close now waits on the volume lock, which widens the window.
  - Test: two opens of a delete-pending file closed together against an occupied volume lock; the file is gone and new opens are not refused as delete-pending.
- [ ] A rename while a handle asks for the file's name gives the handle the old name or the new one, never a mix or the wrong length
  - P3, audit of section 24: the driver rewrites an open node's name under the volume lock (`src/kernel/fs/fat32/fat32_write.c:264`), and `NtQueryInformationFile` measures and then copies it unlocked (`src/kernel/nt/nt_file.c:478-490`); both are bounded, so only the answer is wrong.
  - Done when: the query reads one copy taken under a lock the rename takes too, and a test renames between the two steps.
- [ ] `vfs_name_state` treats a path with a trailing separator as the same path without it: one pass over the folder, and the same answer when the lookup fails
  - P3, round 4 of 02-kernel-core/TODO-14 §17, `src/kernel/fs/vfs.c:1103`; no hive path ends in a separator
- [ ] A name found through an index that stops at a bad block is read once, and building a folder's index needs one block buffer, not two
  - P3, performance pass 6 of 02-kernel-core/TODO-14 §17, `src/kernel/fs/ixfs/ixfs_ops.c`: the lookup rereads the block the build just read, and holds its own buffer while the build takes another
- [ ] A FAT scan with one sector left in its pass asks for no run of memory (`fat32_fat_scan_entry`; P3 of section 26's performance pass at `d9a1bbc51`)
  - The number of sectors is cut to what is left before the 16 pages are asked for; test: the last of three sectors is read with no run allocated
- [ ] A shutdown that has a repair to ask for syncs the device once (`fat32_mark_clean`; P3 of section 26's performance pass at `b38c54b2f`)
  - The sync before the clean marker runs also when `needs_repair` already withholds the marker; do it only where one can be written, and keep the one after the repair mark
- [ ] A replace stores the removal of the source's name with one device sync, not two (`fat32_write.c`; P3 of the same pass)
  - The clean-up of its long name is told that the removal is stored; where the first sync was skipped it still makes its own
- [ ] Creating a file reads the same large directory three times
  - The lookup, the short-name claims (`fat32_generate_sfn`) and the free slots (`fat32_find_free_dir_slots`) each walk it. One validated walk collects all three.
  - Done when creating an absent name in a full 2 MiB directory reads each of its sectors in one walk, counted by a test. From the performance pass of section 26.
- [ ] Five alternating files can force a complete directory FAT walk on every write
  - Performance pass of section 26 at `9801b6327`: while a long name is owed to a failing sector, a name whose slots begin in the cluster before its entry needs that cluster. Eight are remembered, two for each such file, so a fifth file pushes out the first.
  - An open file keeps where its name's slots begin, dropped when its entry moves; the volume's memory of clusters goes.
  - Test: writes in turn to five such files in a fragmented directory walk its FAT chain once for each file.
- [ ] Commit: `"fs/fat32: a looked-up node keeps its slot until the VFS claims it"`

**Test checkpoint:** the forced interleaving above passes and fails with the reservation removed.

- [x] Rotation rollback can delete the only surviving name
  - Fixed in section 17 round 10, `ffa5aa045`
  - P1, round pass at `792a60aaf`, `src/kernel/fs/fat32/fat32_write.c:310-314`
  - Recommendation: Confirm the source restoration on the device before discarding the destination. If restoration cannot be confirmed, preserve the destination and prevent further conflicting mutations until recovery. Add a cross-sector rotation regression using landed_fail_lba and a crash during rollback, then verify the history survives remount.
- [x] A transient stat failure overwrites existing audit and health history
  - Fixed in section 17 round 10, `ffa5aa045`
  - P1, round pass at `792a60aaf`, `src/kernel/main/boot_audit.c:361-372`
  - Recommendation: Use vfs_append on the opened file in both publishers so the write offset comes from its current size under the node lock. Retain stat for the rotation decision. Inject a one-shot directory read failure before opening an existing log and assert that its original bytes survive.

---

## 24. FAT32 rename recovery when an entry write does not land

> **Spawned-by:** §17 (review)

> **User impact:** after a disk write fails mid-rename, a file can stay under both names; changing one, or emptying it first, can leave the volume refused at the next mount or the extra name kept for good.

Section 17 made the old-entry side safe: a removal it cannot confirm turns the volume read-only, and the in-use marker is always on the device before, so the next mount's repair keeps one name. The reconciliation pass at `d00e74503` found two cases that still escape it.

- [x] A failed publication is taken back on the device; one that landed and cannot be taken back turns the volume read-only and keeps the chain
  - The rollback deletes the new short entry first and alone, then its long-name slots. Unconfirmed, the device is read: with no entry there the volume goes on, otherwise it is sealed until repair.
  - Everything written before the rename is flushed first, so a device that takes no writes refuses it with nothing changed.
- [x] A rename of an empty file that power cuts off leaves two empty files, and the log names both by their 8.3 names
  - Such a file has no chain to show that two entries are one file. The rename is noted in the reserved bytes of the FSInfo sector while it runs (`struct fat32_rename_record`, Q161), so the next repair can say what may have happened.
  - The repair deletes nothing on the word of that note: another system can put a file equal in every byte where either entry stood. Both stay, and the note is wiped.
  - No rename or mount fails for want of the note or of the FSInfo sector. One that cannot be read or written keeps its bytes, fails no close, and, while a free count is owed to it or the mount could not read it, is reported by a flush and withholds the clean marker; a note that fails alone owes no write (`src/kernel/fs/fat32/fat32_core.c`).
  - A boot sector whose FSInfo field points into the backup boot sector has no FSInfo, so nothing is written there (`src/kernel/fs/fat32/fat32_parse.c`).
  - A name that ends in a dot is refused, since its 8.3 form reads back without it; one that starts with a dot gets a long name.
- [x] Review finding: a new entry is written whole but deleted, flushed, and made live by one byte, so a write cut short cannot show the slot's previous file under the new name
- [x] Review finding: a directory that grows has its new cluster allocated on the device before anything links to it
- [x] Review finding: a name past ASCII is refused, since it could not be found again and its short name could read as deleted; names in every script are section 25
- [x] Review findings: links cut inside their four bytes, and a cluster allocated but not linked, belong to every growing chain -> XREF: `02-kernel-core/TODO-12-native-api-ssdt.md` section 45 (both filed there)
- [x] Plan finding: a rollback must not leave the file under neither requested name (short entry first, slots after)
- [x] Plan findings: allocation failure, the full volume and the last free cluster (they were about a data cluster to tell an empty file by; none is allocated, and a directory that grows for the new name has its own rules and test)
- [x] Plan finding: the test must fail the publishing write itself (`fault_lba` in the fixture fails chosen writes of one sector, landed or not)
- [x] Commit: `"fs/fat32: a rename that fails half way loses no file"`

**Test checkpoint:** a failed publication is tested staged, landed or not, taken back or not, through the file system's own lookup too; an empty file's rename with its old entry's sector or the record's sector failing, and with power lost at every write; a record over two files in four states on six kinds of device; a write cut at twelve places over slots that name other files; a directory that grows. Each leaves the file a requested name after repair and deletes no other, and each test fails with its fix removed.

> **Test runner:** `scripts\debug\kernel\run-fs-tests.bat` (SUITE=fs): "FAT32: a failed rename is taken back or stops the volume", "FAT32: an empty file's failed rename loses no name", "FAT32: an empty file's rename survives a crash at every write", "FAT32: a rename record never deletes a file", "FAT32: a rename record that cannot be written", "FAT32: an FSInfo sector that fails stops no other file", "FAT32: a sector that is no FSInfo is left alone", "FAT32: a torn rename takes no other file's data", "FAT32: a rename that grows the directory survives a crash", "FAT32: names past ASCII are refused", "FAT32: a file renamed while it is open", "FAT32: an open file is not deleted by its 8.3 name", "FAT32: fsck name table grows", "FAT32: fsck keeps a name's place in the largest cluster", "FAT32: an fsck repair reaches the device or fails".

> **Notes:**
> - What shipped: staged publication for every new entry (`fat32_dir.c`); rollback, device read-back and sealing (`fat32_write.c`); the rename record (`fat32_core.c`) and the repair that reports it (`fat32_fsck.c`).
> - How it integrates: the in-use marker is on the device before the first write, so the next mount repairs a sealed volume; only an empty file's rename writes a record, two FSInfo writes.
> - Downstream effects: both findings the section 17 reconciliation filed are closed; a rename is refused when earlier writes cannot reach the device, and creating a short-named file costs one more flush.
> - Canonical doc: [`docs/storage/fat32-vfs.md`](../../docs/storage/fat32-vfs.md), Renames.
> - Scope boundary: replace over an existing name stays with section 16; a disk that reorders its own cache stays with its ordering item; a cut rename of an empty file leaves both names, by decision (Q161).

- [x] Plan finding: the long-name slots are flushed before the short entry goes live, in one sector too, so no tear leaves a file under its 8.3 alias alone
- [x] Plan findings: the FSInfo field is checked against the backup boot sector, and the mount reads the sector through the shared reader
- [x] Plan finding: a new name that ends in a dot is refused
- [x] Nine plan findings on a stale or unreadable rename record (a file deleted, damage called clean, a mount refused). The repair no longer acts on the record, which closes all of them ("FAT32: a rename record never deletes a file")
- [x] Plan findings: an FSInfo write that fails leaves nothing in the sector cache for a later rename to fail on, and the note is not wiped on a volume marked clean
- [x] Plan findings: the note never makes its sector new, so a sector that is no FSInfo keeps its bytes, and the log says two empty files may be one, not that they are
- [x] Plan findings: one reader of the FSInfo sector decides for every user. One that reads and is no FSInfo is settled for good
- [x] Plan findings: a free count writes only the FSInfo sector the boot sector names ("FAT32: a free count writes one sector")
- [x] Plan findings: a failed rename to a file's own 8.3 name puts the long name back on the device before it returns, or logs that it could not ("FAT32: rename to own alias reports failure")
- [x] Plan findings: an FSInfo sector that cannot be read is never made new, and a close does not fail for a free count that cannot be written
- [x] Plan finding: a file renamed while it is open keeps its handles, so a new file under the old name is never written through them ("FAT32: a file renamed while it is open")
- [x] Plan finding: the two rollback tests fail the write that publishes the short entry, not the staging before it
- [x] Plan finding: an open file or directory is not deleted by its 8.3 name, and a deleted file's node is never handed out for a new file of that name ("FAT32: an open file is not deleted by its 8.3 name")
- [x] Plan finding: an open that lands between the lookup and the reference -> XREF: section 23 (item: "Unlink and a replacing rename refuse a target that an open claimed after the VFS checked")
- [x] Plan finding: the last close deletes its own node's file (`delete_open`, `include/kernel/fs/vfs.h`), never one that took the name, and opens no way for any other delete (same test)
- [x] Plan finding: on a volume a failed rename sealed, the other files close without an error; what that rename left in the cache stays for lookups and is never written (both failed-rename tests)
- [x] Plan finding: a directory sector that takes no more writes fails only what needs it; a write nothing depends on is let go, one that holds an entry the device lacks stays owed (the two failing-directory-sector tests)
- [x] Plan finding: repair drops either name of one chain: when the second cannot be removed and is intact on the device, the first goes (`FAT32: repair drops the name it can of two`)
- [x] Plan finding: a file or directory whose own entry cannot be deleted leaves nothing owed when the device still has that entry (`FAT32: a failing directory sector stops no other file`)
- [x] Plan finding: repair finds the first name by its place, so another file's long name equal to its 8.3 name changes nothing (shape 4 of the same test)
- [x] Plan finding: a directory sector whose check could not be read is checked again by the next flush that cannot write it (the unlink and rmdir cases with a failed read)
- [x] Plan finding: a commit whose long-name slots cannot be flushed is discarded, never sealed, since its short entry never went live (`FAT32: a failing directory sector stops no other file`)
- [x] Plan finding: when the first name goes instead and its removal lands unconfirmed, the device decides for it too (last shape of `FAT32: repair drops the name it can of two`)
- [x] A successful FSInfo reset still leaves every close failing
  - Round finding open when the review chain stopped; fixed by the single FSInfo reader and the write past the cache.
- [x] A failed record read seals a volume before any record write was attempted
  - Round finding open when the review chain stopped; fixed since the note is optional and never seals.
- [x] Repair and settling under two or more disk faults at once -> XREF: section 26
- [x] Performance finding: a close leaves alone an FSInfo sector known to fail, from the count or the rename note; an explicit flush or the clean shutdown tries an owed count again (`FAT32: an FSInfo sector that fails stops no other file`)
- [x] Performance finding: repair reaches the first of two names from its table, without walking the directory again (`FAT32: repair reads a directory once for all its names`)
- [x] Performance finding: a name that cannot be stored, one past 255 characters included, is refused before anything is looked up or allocated (`FAT32: names past ASCII are refused`)
- [x] Performance finding: a rename clears its FSInfo note only when it wrote one, and removing a short name scans the sector cache once
- [x] Performance finding: create and rename walk the directory several times -> XREF: 02-kernel-core/TODO-12 section 46 (item: "Create and rename read the whole directory several times")
- [x] Performance finding: a failed removal is read back up to three times -> XREF: section 26 (item: "An entry change (publish, remove, put back) reports landed")
- [x] Reconciliation finding: the record and the docs page say a flush or the clean shutdown retries FSInfo; an ordinary unmount flushes nothing yet -> XREF: section 18 (item: "vfs_unmount filesystem hook")
- [x] Performance finding: repair of a very large directory needs no more memory than before: where a name starts is packed into the table's three words, and the first name's size is read when a second turns up (`FAT32: fsck name table grows`)
- [x] Performance finding: a mount keeps in mind that a write of FSInfo failed, so the first close leaves the sector alone (`FAT32: a mount remembers that FSInfo takes no write`)
- [x] Performance finding: a repair whose walk has already failed reads no rename record (`FAT32: fsck reads no rename record after a failed walk`)
- [x] Reconciliation finding: a name's place is tested at the far end of the largest cluster, where every packed bit counts (`FAT32: fsck keeps a name's place in the largest cluster`)
- [x] Reconciliation finding: the record says a retry is for an owed free count, and that a failed note alone owes no write
- [x] Reconciliation finding: a repair succeeds only once every sector it staged is on the device, so a FAT that takes no write refuses the writable mount (`FAT32: an fsck repair reaches the device or fails`)
- [x] Performance findings declined: a dirty mount reads the FSInfo sector twice, since the repair between may rewrite it; a delete searches the 64-slot open table twice, in memory beside its device writes

> **Verified:** 2026-12-16 | commit `893d79ef1` | all items | build OK | full suite 91363 kernel + 17 user-mode passed, smoke matrix 50/50
> **Quality reviewed:** 2026-12-16 | Codex 41x (plan, round, performance, completion, reconciliation) | every P1/P2 fixed and named above, multi-fault settling filed in section 26 | scope: kernel-code-quality

---

## 25. FAT32 long names in every script

> **Spawned-by:** §24 (review)

> **User impact:** a file cannot be given a name with an accented, Cyrillic or Chinese character on a FAT32 volume, and one written by another system is listed with `_` in place of each, so it cannot be opened by its real name.

Long names hold UTF-16 on the disk and the kernel's paths are UTF-8, but the FAT32 code copies bytes both ways. Section 24 refuses such names, because what was written could not be read back. This section converts them.

- [x] Reading: a long name is decoded from UTF-16 to UTF-8, surrogate pairs included, in listing, stat, lookup and repair; one that is not valid UTF-16, or holds a character no path can carry, goes by its 8.3 name
- [x] Writing: a name is encoded from UTF-8 to UTF-16 and its slots counted in units; invalid UTF-8 and the characters Windows refuses in a name are refused before any write (test "unstorable names refused")
- [x] `nls_cp_utf8_next` in `src/kernel/nt/nls_cp.c` is the one decoder; the fuzz target builds with it and checks that every name read from a disk is valid UTF-8 and encodes back to the same units
- [x] Short names: a character past ASCII becomes `_`, and a file gets `~1` to `~99`, then a tail over a hash of its name; a first byte of 0xE5 from another system is stored as 0x05
- [x] Lookup ignores case past ASCII: the kernel's own fold now covers every letter up to U+FFFF, as on Windows, from a table generated from the Unicode data (`tools/gen_upcase_table.py`), so object and registry names fold the same way
- [x] A name is at most 255 bytes of UTF-8 (`FAT32_MAX_NAME`, the VFS entry name) and a longer one is refused before any write; one another system wrote is listed and opened by its 8.3 name (Q162)
  - Windows allows 255 UTF-16 units, up to 765 bytes; names and paths of that length are section 27.
- [x] A file or directory opens by its 8.3 name too, from the same index, with no second walk of a long directory (test "open by short name")
- [x] Found on the way: `..` in a folder made in the root stored the root's cluster, which `fsck.fat` reports as an error; it stores 0 (test "a new directory's dot entries")
- [x] Commit: `"fs/fat32: long names in every script"`

**Test checkpoint:** files named in Cyrillic, Chinese and with an emoji are created, listed, found in another case, renamed and deleted, and `fsck.fat -n` and a Linux mount of the image agree on the names; a name of 255 bytes works and one of 256 is refused.

- [x] WER pruning can delete a different file after UTF-8 expansion (P1, plan pass at `a449888e5`)
  - `src/kernel/wer.c` deletes through the directory it listed, by a name that opens the entry it was read from; test "names in two cases".
- [x] Fold-equivalent long names can select different files depending on the cached window (P1, plan pass at `a449888e5`)
  - The first entry in the directory's order that goes by the name wins, then the first whose 8.3 name it is, whatever part is cached; test "open by short name".
- [x] Generated short names can collide with another file's long name (P2, plan pass at `a449888e5`)
  - One walk claims every 8.3 name and every long name of that shape; test "short name avoids long names".
- [x] Alias exhaustion still writes before refusing a name (P2, plan pass at `a449888e5`)
  - The 8.3 name is chosen before a cluster is taken; test "short names run out" counts the writes.
- [x] Repair has a separate LFN parser that the proposed conversion does not cover (P2, plan pass at `a449888e5`)
  - Repair, listing and lookup share one slot rule in `src/kernel/fs/fat32/fat32_parse.c`; a run that spells no usable name is still removed with its entry.
- [x] Native enumeration silently loses valid names beyond 255 UTF-8 bytes (P2, plan pass at `a449888e5`)
  - No name that long leaves the driver, so none is cut; UTF-16 in the native records is 02-kernel-core/TODO-12 section 48.
- [x] The verification plan does not establish the required stack and interoperability evidence (P3, plan pass at `a449888e5`)
  - A Linux 7.0 guest mounted a volume this OS wrote and read every name and file, and this OS read back what Linux wrote. The deepest measured chain in the file system is about 5.2 KiB of the 8 KiB stack.
- [x] An open file is found by the place of its entry, not its 8.3 name alone, for open, write, truncate, rename and delete (round 1; test "two files of one 8.3 name")
- [x] One rule says what a directory entry is, for listing, lookup, delete and repair, and a dot entry ends a run of long-name slots (round 1; tests "odd short entries are files", "dot entries break a run")
- [x] Clean-up of reports and rotated logs deletes only the entry it listed, and a respelling that another file already answers to is refused (round 1; test "names in two cases")
- [x] A long name read from a disk is held to the rule for a new one, U+FFFF is refused in both, and a slot with reserved sequence bits names nothing (round 1; test "refused long names")
- [x] A new 8.3 name avoids what a raw one is shown as, and a long name reserves only the 8.3 name it equals (round 1; test "8.3 name claims")
- [x] Object and registry names compare as UTF-8 characters, so the full fold reaches them (round 1; tests "OB: namespace folds every script", "Registry: Latin-1 casefold")
- [x] An unveil rule holds for a file's 8.3 alias and for its name in another case (kernel audit; test "unveil by every spelling")
- [x] A refused index page is covered for lookup and listing (round 1; test "index page unavailable")
- [x] A rename, a delete on close and a change of times or attributes through a handle reach the open file, not another of its name (round 2; test "an open file is its own entry")
- [x] An entry that names the root or its own directory as its data is refused and the volume marked for repair (rounds 2 and 3; test "an entry naming its directory is refused")
  - Round 2 asked for an owner check before any chain is freed. Round 3 showed it could prove nothing past one directory, left a cut file writable and read the directory again for each delete, so it was removed. Shared chains are the repair's, as on Windows and Linux.
- [x] A clean-up works only in a directory that has the wanted name as its own, not as its 8.3 name (round 3; test "clean-up wants the directory by name")
- [x] A directory whose entry names no cluster is refused, never read as the root (round 2; test "a clusterless directory is not the root")
- [x] The low-space clean-up deletes only `.log.N` and `.jsonl.N` files, not any name holding `.log` (round 2; test "rotated log names")
- [x] An entry is claimed by what it is shown as only when that is an 8.3 name, and a path of 511 bytes is resolved whole (round 2; tests "8.3 name claims", "unveil by every spelling")
- [x] The index-page test refuses a later page, not the index itself (round 2; test "index page unavailable")

> **Test runner:** `scripts\debug\kernel\run-fs-tests.bat` (SUITE=fs): "FAT32: names in every script", "FAT32: unstorable names refused", "FAT32: unusable long name falls back", "FAT32: short names run out", "FAT32: open by short name" -- 0 failures

> **Notes:**
> - What shipped: UTF-16 long names both ways, names compared without case up to U+FFFF, 8.3 names that never clash, and opening by 8.3 name.
> - How it integrates: `src/kernel/fs/fat32/fat32_parse.c` holds the one slot and name rule that listing, lookup, repair and the fuzzer use.
> - Downstream effects: object, registry and atom names past Latin-1 now compare without case, up to U+FFFF.
> - Canonical doc: `docs/storage/fat32-vfs.md`.
> - Scope boundary: 255 bytes a name (section 27); native calls still carry one byte per character (02-kernel-core/TODO-12 section 48).

> **Verified:** 2026-12-17 | commit `366cf5cc1` | all items | build OK | full suite 93193 kernel + 17 user-mode passed, smoke matrix 50/50
> **Quality reviewed:** 2026-12-17 | Codex 25x (plan, round, performance, completion, reconciliation) | every P1/P2 fixed and named above, one P3 declined (a second in-memory compare of one window when no index page is free), longer names filed in section 27 | scope: kernel-code-quality

- [x] A failed directory lookup can authorize cleanup through an 8.3 alias
  - P1, plan pass at `0c573d760`, `src/kernel/fs/vfs.c:1087-1091`
  - Fixed: `vfs_open_listed` walks the path itself, and a part that does not resolve, or resolves under another name, refuses it; test "clean-up wants the directory by name".
- [x] Boot log rotation still follows directory aliases and deletes unrelated files
  - P1, plan pass at `0c573d760`, `src/kernel/fs/vfs.c:1117-1148`
  - Fixed where every BlackBox writer is covered: `src/kernel/main/boot_storage.c` accepts `X:` only with each managed directory there by its own name (`vfs_mkdir_listed`), and otherwise closes and unmounts it; same test.
- [x] Rename-replace publishes the destination alias as the open file's real name
  - P2, plan pass at `0c573d760`, `src/kernel/fs/fat32/fat32_write.c:325-338`
  - Fixed for all three kinds of rename: an open node takes the name its entry is listed by; tests "a replacing file takes the kept name" and "a file renamed while it is open".

- [x] Serial-log retention can delete a different file from the one selected
  - P1, plan pass at `ce706abf3`, `src/kernel/klog_disk.c:1057-1059`
  - Fixed: the serial cap deletes only the entry it chose (`klog_serial_scan`); no other clean-up in the kernel deletes by a listed name without the check; test "the serial log cap deletes the log it chose".
- [x] BlackBox admission accepts an unusable clusterless managed directory
  - P2, plan pass at `ce706abf3`, `src/kernel/fs/vfs.c:1105-1116`
  - Fixed: `vfs_mkdir_listed` wants a directory that lists; test "a clusterless directory is not the root".

- [x] BlackBox admission accepts an end-of-chain marker as a directory
  - P2, plan pass at `045105111`, `src/kernel/fs/fat32/fat32_ops.c:141-146`
  - Fixed for every directory operation: a directory whose first cluster is outside the volume is refused (`dir_cluster_from_node`); test "a clusterless directory is not the root" covers six such values.
- [x] Rename-replace can lose the source long name after a failed destination read
  - P2, plan pass at `045105111`, `src/kernel/fs/fat32/fat32_write.c:311-346`
  - Fixed: the kept name is looked up before the destination sector is read for the switch; test "a replace reads before it removes" fails each read in turn.

- [x] Directory removal still accepts an end-of-chain marker as an empty directory
  - P2, plan pass at `81d3c7c46`, `src/kernel/fs/fat32/fat32_write.c:722-742`
  - Fixed: the emptiness check always visits the first cluster, so one outside the volume refuses the removal, by name and at the last close; test "a clusterless directory is not the root".
- [x] Cache counter rollover defeats the rename-replace read guarantee
  - P2, plan pass at `81d3c7c46`, `src/kernel/fs/fat32/fat32_write.c:322-347`
  - Fixed: a slot is evicted by its age, right across the wrap, and the replace flushes before that read, so a cache full of unwritten sectors still has a slot for it; tests "cache age survives the counter's wrap" and "a replace reads before it removes".

- [x] A refused entry can leave the volume marked clean on disk
  - P2, plan pass at `6fea648bf`, `src/kernel/fs/fat32/fat32_dir.c:847-854`
  - Fixed for every repair a session asks for: the shutdown takes the old clean mark off the device and syncs it (`fat32_mark_clean`, `fat32_seal_mounted`); test "a refusal reaches the next mount".

- [x] A lookup during shutdown can leave a refused volume marked clean
  - P2, plan pass at `d1f5029b1`, `src/kernel/fs/fat32/fat32_ops.c:2086-2095`
  - Fixed at the request: every place that asks for a repair takes a staged clean mark back under the same lock, and the shutdown looks again after its flush; the test "a refusal reaches the next mount" now covers four orders of refusal and shutdown.

- [x] Serial retention counts directories toward the file cap
  - P1, plan pass at `04849d4c8`, `src/kernel/klog_disk.c:992-1007`
  - Fixed: only files count and only a file is deleted; a directory of that name still takes its number, so the next log can be created. Test "the serial log cap deletes the log it chose".
- [x] A failed marker read during shutdown can leave the refused volume clean
  - P2, plan pass at `04849d4c8`, `src/kernel/fs/fat32/fat32_core.c:128-135`
  - Fixed: one routine closes a volume, for the shutdown and for a BlackBox given up at boot, and writes a missing in-use mark again before its last sync; test "a refusal reaches the next mount".

- [x] A refusal before shutdown gets only one attempt to persist the repair mark
  - P2, plan pass at `885289664`, `src/kernel/fs/fat32/fat32_ops.c:2079-2085`
  - Fixed by marking the device when the repair is asked for, not at shutdown; the shutdown writes a mark that met an error again. Test "a refusal reaches the next mount", six orders.

- [x] A power loss after refusal can still discard the repair request
  - P2, plan pass at `ae216a7e5`, `src/kernel/fs/fat32/fat32_core.c:136-144`
  - Settled: the claim is corrected. No in-use mark is synced when it is written, for a repair or for a session's first write, so a drive's own cache can lose it in a power cut; the next session refuses the entry and asks again. Section 26 has the item.
- [x] Listing a long directory stays linear while memory for its index is refused (performance pass at `d63e4832f`)
- [x] A date or attribute change reads the entry's own sector, not the directory before it (same pass)
- [x] A replace takes the kept name from the entry it found, with no second walk (same pass)
- [x] A listed open or delete walks its path once, and boot checks the BlackBox directories twice only when one was missing (same pass)
  - Rejected from that pass: hash buckets for the name index. The scan costs 11 us an open in a full 65,536-entry directory, measured on the host.
- [x] An 8.3 name found with no memory for an index is listed again from its own window, not from the start (performance pass at `a7cfa66dc`)
  - Same pass: a date change reads its sector once, and a long name is read a sector at a time.
- [x] An index refused memory part-way keeps what it holds, and the lookup reads only the rest (performance pass at `3ce42205b`)
  - Same pass: a date or attribute change writes back the sector it checked, so it reads it once with the cache full of unwritten sectors too.

- [x] [plan-delivery] An overlong component can truncate an existing file
  - P1, completion pass at `9d5255bc6`, `src/kernel/fs/vfs.c:277-280`
  - Fixed: a part longer than 255 bytes resolves to nothing, and create, delete and rename walk the parent in the path itself instead of a copy cut at 511 bytes, which also wrote past its buffer; test "long paths are never cut".
- [x] A spelling too long to open a file by no longer deletes or renames it: a capital can take more bytes than its small letter (found while the reconciliation ran; same test)
- [x] [record] The completed case-fold item claims coverage beyond the implemented table
  - P3, completion pass at `9d5255bc6`, `todo/05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md:899`
  - Fixed: the item and `docs/storage/fat32-vfs.md` state the limit (U+FFFF, the same as Windows), and the same test holds it.

- [x] [record] The section summary still promises full Unicode case folding
  - P3, reconciliation pass at `577cc7601`, `todo/05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md:942-944`
  - Fixed: the Notes give the limit for file names and for object, registry and atom names.
- [x] [integration] Direct FAT32 operations still accept overlong folded spellings
  - P3, reconciliation pass at `577cc7601`, `src/kernel/fs/fat32/fat32_dir.c:716-722`
  - Fixed: both by-name lookups in `src/kernel/fs/fat32/fat32_dir.c` refuse a spelling past 255 bytes; test "long paths are never cut".

---

## 26. One rule at the FAT32 sector cache for a write that fails

**Release:** 1

> **Spawned-by:** §24 (review)

> **User impact:** on a disk with a failing directory sector, a combination of faults no call site thought of can still make saving or closing an unrelated file fail until the volume is mounted again.

Section 24 compares a directory sector with the device after a failed write, so a write nothing depends on is let go. Each caller asks for that comparison itself (seven places in `src/kernel/fs/fat32/fat32_dir.c`), and its last four plan passes each found one more place or fault combination. This section moves the decision into the sector cache, where every failed write passes once.

**Approach:**

- **Kind.** A cached sector remembers whether it holds directory entries; only the directory writers set that and every other write and refill clears it, so the dead-entry rule never reads a FAT, FSInfo or data sector.
- **Rule.** After a failed write the flush reads the device once, around the cache:
  - The same bytes: the write landed. The slot is clean, a device sync is owed, and the flush does not fail over it.
  - A directory sector that differs only where both sides are dead (or a long-name slot with no file): let go. The slot takes the device's bytes. The flush fails over it only when no flush has yet failed for these bytes: the writer that staged them must know that they are not there, and nobody after it needs to.
  - Anything else, or a failed read: owed, and asked again by a flush of everything and by the operation it belongs to; an ordinary flush ends such retries at the first that fails again, and the next starts after it. A volume that is read-only or cannot write its in-use mark stops the flush as today, with no read.
- **Who hears of it.** A directory sector still owed fails the flush of the operation that wrote it. Later operations on other files are not failed for it, except a rename to a free name: it copies the old entry and may have to stop all writes, so it is refused until nothing is owed. A file whose own entry is owed takes no data and its close fails (`scache_entry_owed`). An explicit volume flush and the clean shutdown fail as long as anything is owed. A FAT or data sector still owed fails every flush: a growth relies on it.
- **Eviction** frees a slot only when the bytes landed; it never lets a staged entry go behind its writer.
- **Outcome.** One function flushes an entry change and answers landed, not landed or unknown for the entry's 32 bytes, against the bytes before and after. Landed counts as done. Otherwise the change fails, the cache holds the old bytes and owes them, and each caller keeps what the device may still name:
  - Create, of a file or a directory: not landed frees the new chain. Unknown fails too, but the new entry stays live in the cache and owed, with its chain: the name is taken, a delete works, and no second file can get the name or the clusters.
  - Remove: the chain is freed only on landed. The long-name slots go after that; until then a put-back is one byte and the whole name returns.
  - Replace keeps its order, source first, so a crash never leaves the target name missing. The source's long-name slots stay until the switch landed, so a switch that did not land puts the source back whole and both files, and any open one, are as before. An unknown switch stays owed in the cache under the target name, with the old chain kept and a repair asked for.
  - Rename to a free name: only when the device may hold both names does the volume take no more writes until repair, as today: a write through either name could free the data of the other. An overwrite nobody can confirm stops it the same way. These two are the exceptions to other files going on; section 28 has the item that lets them go on after the second.
- **Space.** A chain can be lost space at worst, never have two owners. Recovering lost chains is 02-kernel-core/TODO-12 section 45.
- **Fault model.** A drive returns a sector as written, as it was, or as a read error. A write reported failed can leave the first part of the sector new and the rest old; the retry overwrites it. A tear falls between 4-byte words, the smallest unit SATA and NVMe transfer, so a FAT link on the disk is the old one or the new one. A tear inside one 32-byte entry that no retry repairs before a power cut is outside the model, but the repair still drops a second name only when both entries, of files or of directories, agree in everything after the name. The name-case byte and the archive bit are left out, because other systems change them in a rename.

- [x] The flush in `src/kernel/fs/fat32/fat32_core.c` settles every failed sector by one rule: equal to the device or differing only in dead entries, let go; anything else, or a read that fails, stays owed and is asked again
- [x] The callers in `src/kernel/fs/fat32/fat32_dir.c` no longer settle; the per-call-site helper is removed
- [x] An entry change (publish, remove, put back) reports landed, not landed or unknown from one read-back, and the rename, delete and repair code acts on that answer alone
- [x] One test covers the class: create, rename, replace, unlink, rmdir and repair, each with every directory write failing, torn or landing unconfirmed, and with the read-back working or failing
  - After each case the file has one whole name and the next repair leaves nothing to fix but lost space. One exception, by decision (Q161): a cut rename of an empty file, which has no chain to know it by, leaves both names as two empty files and the log names them. An unrelated file opens, writes and closes, except after a rename that may have left both names, which refuses writes.
- [x] A replace whose switch does not land puts the source entry back, and a create whose entry is unknown keeps it live, with its chain (plan pass)
  - Test: the publication lands, its read-back and its removal fail, the same name is refused as taken, and the next file made gets other clusters, before and after a repair.
- [x] Bytes a flush has already failed for are let go without failing the next flush (plan pass)
- [x] A replace that fails gives the source back with its long name (plan pass)
- [x] The repair drops a second name, of a file or a directory, only when both entries agree in all a rename copies (plan pass)
- [x] A rename to a free name is refused while the cache owes the device anything, so a volume it seals loses no other file's name (plan pass)
- [x] Tests for the cache alone: with all 64 slots dirty a staged entry is never evicted unlanded, and a failed FAT sector full of zeros stays owed (plan advice)
- [x] Later findings of section 24's reviews that need two or more disk faults at once are settled here
- [x] `fat32_set_basic` (attributes and times in one entry write) settles a failed write by the same rule: the entry's sector landed, torn or not at all
  - Today it puts the old entry back in the cache only, while the device may hold the new or a torn one until a later flush (02-kernel-core/TODO-35 section 10 review). Test: each of the three outcomes, then remount and read the entry.
- [x] Commit: `"fs/fat32: the sector cache decides what a failed write still owes"`
- [x] Round 1: a replace is refused while owed sectors leave fewer than 16 slots, so its source can always be put back (`FAT32: a failed replace keeps its source`)
- [x] Round 1: the entry is judged by the flush's own read-back; an answer in hand is never asked for again (same test)
- [x] Round 1: every write, failed ones too, owes the device a sync, set in `fat32_dev_write` alone (`FAT32: a failed write still owes a sync`)
- [x] Round 1: the repair drops a directory's second name only when it closes a cycle; two parents of one directory are refused (`FAT32: fsck keeps both names of a shared directory`)
- [x] Round 1: size, first cluster, truncate and times go through `fat32_dir_change_entry`, which puts an unconfirmed change back (`FAT32: a failed size leaves one entry`)
- [x] Round 1: a sector that takes no writes keeps its slot and another is taken, a clean one first (`FAT32: the sector cache keeps what did not land`)
- [x] Round 1: the fault table reads the device right after the fault, asserts each repair's result and tears inside a changed entry
- [x] Round 1: the header says what each flush promises, and a refilled slot starts with no old marks
- [x] Round 2: a cycle is proven by the path the repair walked, never by a ".." entry, so a damaged one costs no name (`FAT32: fsck keeps both names of a shared directory`)
- [x] Round 2: a directory whose own name may be in the cache only takes no new files or directories (`FAT32: a directory with an owed name takes no files`)
- [x] Round 2: slots whose writes failed are asked again last, one a call, so a recovered device frees them without a flush (`FAT32: a recovered device frees the cache's slots`)
- [x] Round 2: a flush tells what became of the watched sector alone; another sector's failure changes nothing, and the device is asked once (`FAT32: an entry's result is its own`)
- [x] Round 2: a native overwrite is judged by its own 32 bytes through `fat32_dir_change_entry` (`FAT32: an overwrite ignores other owed entries`)
- [x] Round 2: the header and the docs name the clean shutdown, not the unmount, as what flushes everything; section 18 owns the flush at every unmount
- [x] Plan pass after the rebase: a file whose entry the device may not have takes no data, and its close fails (`FAT32: a file with an owed entry takes no data`)
- [x] Plan pass after the rebase: a new cluster the device refuses fails its operation and leaves nothing owed (`FAT32: a freed cluster owes nothing`)
- [x] Round 8: a new file or directory whose cluster cannot be zeroed is not made, and its cluster is free again (`FAT32: a new entry needs its cluster zeroed`)
- [x] Round 8: a rename over a name whose entry the device may not have is refused with both files as they were (`test_fat32_replace_of_an_owed_entry_keeps_both`)
- [x] Round 8: an entry is changed only once its last change is on the device, whichever operation asks (`fat32_dir_change_entry`)
- [x] Round 9: a rename to the file's own 8.3 name is refused while its entry is owed (`FAT32: a rename to the 8.3 name needs its entry`)
- [x] Round 9: a rename over a name asks for that name's long-name slots too, not only its short entry (`FAT32: a replace needs the whole name`)
- [x] Round 9: a first cluster that landed drops the directory's listing, so a later open sees it though the size failed (`FAT32: a failed growth drops the listing`)
- [x] Round 9: an overwrite nobody can confirm leaves nothing owed of its own, so other files still close (`FAT32: an unverifiable overwrite owes nothing`)
- [x] Round 10: so does one whose first write lands what its entry still owed (`FAT32: an unverifiable overwrite after an owed one`)
- [x] Round 11 at `912083d52`: a rename removes the old name, and a replace frees the old data, only once a device sync made the new one durable (`FAT32: a rename orders its two names`)
- [x] Round 11: an overwrite settles what its entry owes once, and is refused while it does (`FAT32: an overwrite settles the name once`)
- [x] Round 11: an overwrite, a write and a close need the whole name, long-name slots too (`FAT32: changes need the whole name`)
- [x] Round 11: clusters not yet marked free fail the volume's flush, and no other file's close (`FAT32: an owed free fails no other close`)
- [x] Round 11: the power-cut tests read a copy of the device's bytes, so the cache cannot write what is missing (`fx_after_power_cut`)
- [x] Reordered replacement can destroy the destination during repair
  - Closed: round 12 at `889c168eb`; a replace syncs the old name's removal before it switches the target's entry (`FAT32: a rename survives any write first`)
- [x] A free-name rename can recover under neither requested name
  - Closed: round 12 at `889c168eb`; a long name is durable before its short entry goes live (same test)
- [x] A later metadata change can make a completed rename unmountable
  - Closed: round 12 at `889c168eb`; a rename syncs its removal of the old name (same test)
- [x] A previous unsuccessful overwrite can still poison unrelated closes after recovery
  - Closed: round 12 at `889c168eb`; what a sector owes is asked of the device, not of the cache's dirty mark (`scache_sector_owed`)
- [x] An eight-bit checksum makes an unrelated file wait for another file's long name
  - Closed: round 12 at `889c168eb`; a name is owed by the file's own run of slots (`FAT32: changes need the whole name`)
- [x] Rolling back an allocation leaves a reclaim-only sector blocking ordinary flushes
  - Closed: round 12 at `889c168eb`; a failed FAT write is judged again by the bytes the device holds (`FAT32: an owed free fails no other close`)
- [x] Truncate and basic metadata updates bypass whole-name confirmation
  - Closed: round 12 at `889c168eb`; both ask for the whole name (`FAT32: changes need the whole name`)
- [x] Native replacement attributes unrelated directory debt to its own reclamation
  - Closed: round 12 at `889c168eb`; a replace asks for a repair only over its own debts (`test_fat32_replace_asks_no_repair_for_others`)
- [x] A sector of the FAT or a folder is used only when two reads of it agree (`fat32_read_dir_sectors`, `fat32_read_sector`; `FAT32: a wrong read spares the neighbours`)
  - FAT has no checksum, and one changed entry rewrites the whole sector: a neighbour read wrong once was written back wrong.
  - Every lookup, listing, change and repair reads through these two, so none decides on a single read; a scan of the FAT for a free cluster confirms the one it takes.
  - Not covered: two reads wrong in the same way, and a file's own bytes read to fill a partly written sector.
- [x] Plan pass at `8f2ba1722`: a rename taken back is durable before the old name is used again, else the volume is sealed (`FAT32: a rename taken back unproved stops changes`)
  - A replace that puts the source back syncs it too, or asks for a repair (`FAT32: a replace put back unproved asks for a repair`)
- [x] Plan pass at `8f2ba1722`: what a failed write left on the device is judged by two reads that agree (`fat32_read_proved`; `FAT32: one wrong read judges no failed write`)
- [x] Plan pass at `8f2ba1722`: the one-name rule above states its exception, the empty file (Q161)
- [x] Plan pass at `c812eb4f1`: what the old entry holds is durable before a rename copies it (`FAT32: a rename survives any write first`, six shapes)
  - A hidden mark set just before the rename could reach the disk after the new entry: two entries that disagree, which the repair refuses.
- [x] Plan pass at `c812eb4f1`: a long name in two sectors is taken away once its short entry's removal is durable, in every caller (same test)
- [x] Plan pass at `c812eb4f1`: two reads agree by their bytes, not by their checksums (`FAT32: reads agree by their bytes`)
- [x] Plan pass at `09ce25071`: a repair ends only when the device has stored it, at a mount and online, so a second power cut does not bring a removed name back (`FAT32: a rename survives any write first`)
- [x] The scans of the FAT and the comparison of its two copies use sectors that two reads agree on (`FAT32: an older FAT sector changes no count`)
- [x] Plan pass at `0430fb880`: cleared space of a directory is stored before a name or a link makes it reachable (`FAT32: cleared folder space is stored first`)
  - Four places had it: a name over the directory's end, a cluster a directory takes, a new directory's cluster, and an orphaned long-name slot (`fat32_dir_clears_stored`).
- [x] Plan pass at `6ac134580`: a repair first writes what the cache owes, and changes nothing when it cannot (`FAT32: a repair first writes what is owed`)
  - A free that had reached one copy of the FAT was undone there as a mismatch, and then written to the other: the copies differed after a repair that reported success.
- [x] Plan pass at `0fc2626c5`: a repair has the device store what it was handed before it drops a second name, so a power cut leaves the file one (`FAT32: a repair drops no only name`)
- [x] Plan pass at `0fc2626c5`: the two copies of the FAT are equal only when two reads of each agree, read in runs of 64 KiB (`FAT32: a wrong read hides no mismatch`)
- [x] Plan pass at `db37f8f7f`: a repair of the second copy of the FAT reaches the cache too, so no later change undoes it (`FAT32: a mirror repair reaches the cache`)
- [x] Plan pass at `34badcb4c`: an online repair is refused on a volume a fault made read-only, whose cache hides what the disk has (`FAT32: an online repair sees no hidden name`)
- [x] A repair cannot go around the sector cache: lint Check 48 names the functions that may call the device and fails on any other (`scripts/lint/check_fat32_device_access.py`)
- [x] Performance pass at `04e7aae0c`: another file's owed long name costs a write no directory walk (`FAT32: an owed name costs no directory walk`)
- [x] Performance pass: an ordinary flush stops retrying told and reclaim-only sectors at the first that fails again (`FAT32: failing sectors cost a flush one write`)
- [x] Performance pass: a repair finds what is above a directory in logarithmic steps, however deep the tree (`FAT32: a deep tree's ancestors are found`)
  - Whatever cluster numbers a damaged tree gives: the lookup is a tree by the number's bits, at most 28 deep.
- [x] Performance pass at `a67d56ad1`: a name that crosses into another cluster is found through the FAT chain, not by a walk
  - The chain is walked once: the cluster before is remembered and used while its link still says so (`FAT32: the cluster before a name is remembered`).
- [x] Performance pass at `a14ea18a1`: a repair finds the first name of a cluster in at most 28 steps (`FAT32: fsck finds two names in a large directory`)
- [x] Performance pass: a name and its entry in one owed sector are compared with one reading of it
- [x] Performance pass at `f0d9e2157`: a walk of the whole FAT reads ahead in growing runs, not two requests a sector (`FAT32: a count of the free clusters reads the FAT in runs`)
- [x] Performance pass at `0a204eb99`: after a run that failed, the scan reads its sectors one by one, so a bad sector is met at most twice (`FAT32: a count of the free clusters reads the FAT in runs`)
- [x] Performance pass at `a5de6fe08`: an allocation that goes on from the start of the FAT reads in runs again after a failed run (`FAT32: a FAT scan that starts again reads in runs again`)
- [x] Performance pass at `df0de35ca`: every pass over the FAT names its last cluster and starts with nothing of the pass before (`FAT32: a FAT scan that starts again reads in runs again`)
- [x] Completion pass at `49fb74cd2`: the page, the header and this section say which flush tries what again, and name both faults that stop the volume
- [x] Completion pass at `efe706377`: a mirror repair whose write lands but reports an error leaves no old copy in the cache (`FAT32: a mirror repair reaches the cache`)
- [x] Completion pass: after an overwrite nobody can confirm, a directory sector owed from before fails no other file's close (`FAT32: an unverifiable overwrite beside an owed directory`)
- [x] Completion pass: the storage page says how the FAT is scanned, and this section no longer lists finished passes as pending
- [x] Performance pass at `8170ac7c5`: with memory in small pieces the FAT copies are compared in smaller requests, not by the sector (`FAT32: the FAT copies are compared with less memory`)
- [x] Performance passes at `2fbae7884` and `779259e64`: a long name over three clusters finds both clusters before its entry in one walk
  - More than four such files written in turn is the item "Five alternating files can force a complete directory FAT walk on every write" of section 23.
- [x] Performance pass: a retry's own reading is used, slots of one sector share one, and an overwrite asks for the name once (`FAT32: an overwrite asks for the name once`)
- [x] A partial alias-rename rollback can fail an unrelated file's close
  - Closed: the rename stores what it could put back before it returns (`FAT32: a long name put back in part fails no other file`; completion pass at `71f7818d3`)
- [x] The set_basic remount checkpoint does not establish the documented restoration guarantee
  - Closed: the fault table reads the entry on the disk of an immediate power cut (same pass); a change reported as failed may be there whole when the disk kept it and could not be read back, as the storage page now says
- [x] An unrelated pending cluster free forces repair after a successful replacement
  - Closed: a replace asks for no repair over a FAT write that is owed; the volume's flush stores it, and no clean marker goes down before (`FAT32: an owed free asks for no repair after an overwrite`; completion pass at `88d103e2a`)
- [x] A recovered overwrite can mark the volume clean before its free is durable
  - Closed: a shutdown syncs the device before it writes the clean marker (`FAT32: the clean marker is stored after an owed free`; reconciliation pass at `6022e3c50`)

**Test checkpoint:** the fault table passes whole, and fails with the cache rule reverted; the failing-directory-sector and repair tests of section 24 pass, changed only where they expected a write that landed whole to count as failed.

> **Test runner:** `scripts\debug\kernel\run-fs-tests.bat` (SUITE=fs): "FAT32: every directory write that fails, for every operation", "the sector cache keeps what did not land", "a rename waits for what the cache owes" and "fsck drops a name only of one file renamed" pass.

> **Notes:**
> - What shipped: `scache_after_failure()` and `scache_flush_all()` (`fat32_core.c`), one answer per entry change from `fat32_dir_flush_entry()` (`fat32_dir.c`), and create, delete, rename, replace and repair acting on it alone.
> - How it integrates: a directory sector still owed fails its own operation once, then only an explicit flush, the clean shutdown, a repair, a rename to a free name, and writes to and the close of the file whose entry it is.
> - Downstream effects: a write that landed whole though reported failed now counts as done, so section 24's tests of it also fail the read-back.
> - Canonical doc: [`docs/storage/fat32-vfs.md`](../../docs/storage/fat32-vfs.md), Failed writes.
> - Scope boundary: the in-use mark is section 28; lost chains are recovered by 02-kernel-core/TODO-12 section 45; a torn 32-byte entry that nothing repairs before a power cut is outside the model.
> **Verified:** 2026-12-25 | commit `b38c54b2f` | 87/87 items | build OK | tests 121885 kernel PASS, CI parity 121854 PASS | boot matrix 52/53 legs PASS, `map:tcg-96M` fails its wallpaper decode for want of one 14 MiB run (03-memory-concurrency/TODO-03 section 3)
> **Fallback review:** gemini-4-neon-high read the plan on `f4f945315`: the provider refused it by its content rules; every later plan is Astra's.
> **Fallback review:** gemini-4-neon-high read the round on `8a0785ed1`: the provider refused it by its content rules; every other round is Astra's.
> **Quality reviewed:** 2026-12-25 | Astra, 42 passes with a verdict (14 plan, 6 round, 16 performance, 4 completion, 2 reconciliation; two of them the fallback's) | round chain stopped by the spiral detector; the last performance pass ended at P3 and the last reconciliation with no finding, both on `b38c54b2f` | 3 P3 open in section 23, 2 P2 of rare double faults open in section 28 | scope: kernel-code-quality

---

## 27. Names and paths as long as Windows allows

**Release:** 1

> **Spawned-by:** §25 (review)

> **User impact:** a Chinese, Japanese or Korean file name of 86 to 255 characters, which Windows and Linux store, is shown by its 8.3 name and cannot be given; a folder tree copied from Windows fails where its path passes 511 bytes; and on drive C: a name of 252 characters or more is cut short without an error.

The VFS holds a name in 256 bytes and a path in 512. Windows allows 255 UTF-16 units a name (765 bytes of UTF-8) and 32,767 units a path. Section 25 settled on refusing what does not fit (Q162); this section makes it fit.

- [ ] A VFS name holds 255 UTF-16 units of any script: the directory entry, node and FAT32 listing take it from storage sized for the name, not from a longer fixed array in each, and no kernel stack grows
- [ ] A path holds 32,767 units: open, create, rename, delete, the current directory and module paths; a longer one is refused by name, never cut
- [ ] Renaming a folder checks its open descendants' paths: a handle under it whose new path would pass the limit refuses the rename, so no open file's `fo->path` outgrows `VFS_MAX_PATH` (XREF: 02-kernel-core/TODO-12 section 48)
- [ ] IXFS stores the same names: today `src/kernel/fs/ixfs/ixfs_ops.c` cuts a name at 251 bytes on create, mkdir and rename; until its on-disk entry holds more, it refuses the name
- [ ] FAT32 lists, opens and creates names up to 255 units, and the 8.3 fallback for long ones goes
- [ ] Tests: 255 Chinese characters and 255 emoji units on FAT32, 252 to 255 letters on IXFS, a 40-level path past 512 bytes; one character more is refused in each, with nothing written
- [ ] Commit: `"fs/vfs: names and paths as long as Windows allows"`

**Test checkpoint:** a tree of long Chinese names copied from a Linux mount is listed, opened, renamed and deleted whole, and the IXFS cases fail with today's cut put back.

- [x] Partial truncation leaves shared data writable and prevents repair
  - P1, round pass at `79ef6e9bd`, `src/kernel/fs/fat32/fat32_write.c:605-630`
  - Settled in section 25 at `c2f3db01b`: the per-directory owner scan that kept half a cut is removed. A chain two files share is decided over the whole volume in `02-kernel-core/TODO-12` section 45.
- [x] The ownership scan can free the directory containing the file
  - P1, round pass at `79ef6e9bd`, `src/kernel/fs/fat32/fat32_dir.c:844-865`
  - Settled in section 25 at `c2f3db01b`: the scan is removed, and an entry naming the root or its own directory is refused; test "an entry naming its directory is refused".
- [x] A non-root directory can still redirect cleanup to the root
  - P1, round pass at `79ef6e9bd`, `src/kernel/fs/fat32/fat32_ops.c:138-145`
  - Settled in section 25 at `c2f3db01b` by the same refusal and test.
- [x] Cleanup accepts an unrelated directory through its short alias
  - P1, round pass at `79ef6e9bd`, `src/kernel/main/boot_storage.c:409-428`
  - Settled in section 25 at `c2f3db01b`: clean-ups open their directory with `vfs_open_listed`; test "clean-up wants the directory by name".
- [x] Every deletion adds a full directory reread during boot cleanup
  - P2, round pass at `79ef6e9bd`, `src/kernel/fs/fat32/fat32_dir.c:853-869`
  - Settled in section 25 at `c2f3db01b`: the scan that reread the directory is removed.

---

## 28. The FAT32 in-use mark is on the device before the first change

**Release:** 1

> **Spawned-by:** §26 (split)

> **User impact:** a power cut soon after the first write of a session can lose the mark from the drive's own cache, so the next start skips the repair and trusts a half-written volume.

**Approach:**

- **In-use mark.** Setting it, or reading it already set at mount, advances a counter; a device sync records the counter it covered, so a mark only seen on the device counts as not yet synced.
  - One function takes the volume lock for a change: it marks the volume, drops the lock, syncs, takes the lock again and starts its checks over (sealed, read-only, reclaims pending, the counter), until the mark it holds is a synced one. A failed sync refuses the change, and the next one tries again.
  - Every VFS change and an online repair go through it. The mount syncs the mark before its own repair writes anything; a sync that fails there leaves the repair undone and the volume read-only.
  - A mark made by a lookup or a read is synced once when its operation drops the lock, except inside a device flush callback, which already holds the sync mutex; there the next sync covers it.
  - The device sync loops while the counter moved under it, so a mark made in a flush callback is covered by the sync that called it. From a caller that cannot sleep it tries the sync mutex once, as the volume lock does.

- [ ] The first in-use mark of a session, for a write or for a repair asked for, is synced to the device before anything relies on it, outside the volume lock
  - An online repair and the mount's own repair wait for it too, a mark only read at mount included. A failed sync refuses the change.
- [ ] A lookup, a read or a stat that asks for a repair syncs the mark once after it drops the volume lock
- [ ] Test: from a clean mount, FAT[1] is synced in use before the first other device write; put back only what was synced, mount, and see the repair run
- [ ] Test: a failed sync refuses the change and writes nothing else, the next one succeeds, and a lookup inside a flush callback neither hangs nor leaves its mark unsynced
- [ ] An unreadable allocation rollback still blocks unrelated closes (P2, section 26's reconciliation at `6022e3c50`)
  - A FAT sector that held only frees is used for an allocation, and neither its write nor its read-back works; the allocation is undone, but the sector stays the writer's, so every close reports it (`fat32_core.c`, `scache_write_back`)
  - Test: `test_fat32_owed_free_fails_no_other_close` with reads and writes of the sector failing: another file closes
- [ ] Failed publication cleanup can pass a long-name write failure to another file (P2, same pass)
  - `fat32_dir_discard_entries` returns without a flush when the short entry cannot be hidden, with the first long-name slot live in the cache; the next close reports it
  - Test: a create split over two clusters with two free cache slots, the second sector unreadable and the first refused: another file closes
- [ ] After an overwrite nobody can confirm, other files can still be written without a remount
  - P2, completion pass of section 26 at `49fb74cd2`, `src/kernel/fs/fat32/fat32_dir.c:2693-2701`: the volume turns read-only. Keep the entry and its old chain for the repair, and refuse only changes that depend on them.
  - Test: the overwrite and its read-back fail, the device recovers, and another file is written, flushed and read back.
- [ ] Commit: `"fs/fat32: the in-use mark is on the device before the first change"`

**Test checkpoint:** the mark tests pass, and fail with the sync before the first change taken out.

---

## Unit Tests

> Wire into `test_runner_init()` via `test_register_fat32_hardening()` and `test_register_vfs_semantics()` (XREF: `00-infrastructure/TODO-03-kernel-test-harness.md`).
> Boot tests run with `test=1` in boot.conf. FAT32 tests require a mounted FAT32 volume (BlackBox X:\ or test volume).

- [ ] Create `src/kernel/test/test_fat32_hardening.c` with:
  - `fat32_validate_bpb()` rejects zero `BytsPerSec` (returns -1)
  - `fat32_validate_bpb()` rejects non-power-of-two `SecPerClus` (returns -1)
  - `fat32_validate_bpb()` accepts valid BPB from mounted volume (returns 0)
  - FSInfo `FreeCount` matches actual free clusters after `fat32_count_free_clusters()`
  - LFN write: create `"test_long_name.txt"`, read back name matches exactly (case-preserved)
  - LFN delete: delete the LFN file, directory entry slots are marked `0xE5`
  - SFN collision: create `"collision_test_1.txt"` and `"collision_test_2.txt"` -- both get unique 8.3 names
  - 4 GiB guard: `fat32_file_write_vfs()` rejects write that would exceed `0xFFFFFFFF` bytes
  - Timestamp encode: `fat32_filetime_to_fattime()` for 2026-04-04 12:30:00 produces correct FAT date/time fields
- [ ] Create `src/kernel/test/test_vfs_semantics.c` with:
  - `vfs_path_fold("c:\\foo\\Bar")` produces `"C:\\FOO\\BAR"`
  - `vfs_path_fold("X:\\Logs\\kernel.log")` preserves drive letter and backslashes
  - Share-mode: open with WRITE+no-share, second open returns `STATUS_SHARING_VIOLATION`
  - Share-mode: close first handle, second open succeeds
  - Delete-on-close: open with `VFS_DELETE_ON_CLOSE`, second open returns `STATUS_DELETE_PENDING`
  - Delete-on-close: close handle, file no longer exists
  - Byte-range lock: lock 0-1023 exclusive, overlapping lock 512-1535 returns `STATUS_FILE_LOCK_CONFLICT`
  - Byte-range lock: unlock, second lock succeeds
  - Oplock: request Level 1 on file, returns success; second open breaks to Level 2
- [ ] Register in `test_runner_init()`: `test_register_fat32_hardening()`, `test_register_vfs_semantics()`
- [ ] Commit: `"test: add FAT32 hardening + VFS Win32 semantics test suites"`

---

## OS Comparison


| ⭐  | Feature                 | 🪟 Win11                  | 🐧 Linux                       | 🚀 Impossible OS                                           |
| --- | ----------------------- | ------------------------- | ------------------------------ | ---------------------------------------------------------- |
| 💎  | BPB validation + dirty  | ✅ fastfat strict check   | ✅ fat_fill_super + DIRTY      | ✅ §1 -- validate_bpb + dirty                              |
| 💎  | FSInfo FreeCount        | ✅ maintained + scan      | ✅ count_free fallback         | ✅ §2 -- scan + sync                                       |
| 💎  | Dual-FAT mirror         | ✅ both written + repair  | ✅ both written, no repair     | ✅ §3 -- write + compare                                   |
| 💎  | LFN write               | ✅ full LFN R/W           | ✅ fat_add_entries             | ✅ §4 -- full LFN R/W                                      |
| 💎  | FAT32 timestamps        | ✅ FILETIME encode        | ✅ fat_time_unix2fat           | ✅ §5 -- FILETIME + tz bias                                |
| 💎  | FAT32 fsck              | ✅ chkdsk full check      | ✅ fsck.fat cross-link         | ✅ §6 -- cross-link + lost                                 |
| 💎  | Case-insensitive paths  | ✅ per-driver fold        | ✅ per-mount nocase            | ✅ §7 -- per-driver fold                                   |
| 💎  | Share-mode enforcement  | ✅ per-FCB share check    | ✅ POSIX locks                 | ✅ §8 -- per-handle check                                  |
| 💎  | Delete-on-close         | ✅ DELETE_ON_CLOSE flag   | ✅ unlink-then-keep-open       | ✅ §9 -- last-close unlink                                 |
| 💎  | Half-done rename repair | ✅ chkdsk                 | ✅ fsck.fat, when run          | ✅ §24 -- at mount; an empty file keeps both names, logged |
| 💎  | Names in every script   | ✅ UTF-16, 255 units      | ✅ with `utf8` mount           | 🔄 §25 -- every script, 255 bytes; longer names §27        |
| 💎  | Byte-range locks        | ✅ LockFile/UnlockFile    | ✅ fcntl F_SETLK               | ✅ §10 -- vfs_lock_file                                    |
| 💎  | Win32 feature stubs     | ✅ full ADS/ACL/vol       | ❌ POSIX only                  | ✅ §11 -- ADS/vol/reparse                                  |
| 💎  | SFN tail collision      | ✅ ~1-~9, 5-char ~10+     | ✅ fat_gen_ks_short hash       | ✅ §12 -- ~1-~99 loop                                      |
| 💎  | 4 GiB write guard       | ✅ rejects at limit       | ✅ fat_cont_expand check       | ✅ §13 -- write + truncate                                 |
| 💎  | Opportunistic locks     | ✅ L1/L2/Batch/R/RW/RH    | ⚠️ POSIX leases only           | ✅ §14 -- Level 1/2                                        |
| 💎  | VFS_O_TRUNC end-to-end  | ✅ TRUNCATE_EXISTING flag | ✅ POSIX O_TRUNC               | ⬜ §15 -- planned (3 prereqs)                              |
| 💎  | Volume lock             | ✅ Vcb ERESOURCE, IRQs on | ✅ per-volume mutex (`s_lock`) | ✅ §17 -- sleepable mutex, IRQs on, refuses atomic callers |

> After §1-§14, FAT32 matches fastfat.sys spec correctness and exceeds dosfstools with in-kernel fsck.
> §7 (unified VFS case-fold) is the architectural win -- one implementation benefits all filesystem drivers.
> §12-§14 close remaining parity: SFN collision, file size guard, oplocks.

---

## Verification

- [ ] `bash scripts/build.sh clean` → `tail -1 build/build.log` → `=== BUILD OK ===`
- [ ] BPB invalid volume (bad `jmpBoot`): `fat32_init()` returns error; serial shows `[FAT32] BPB validation failed`
- [ ] FSInfo `FreeCount=0xFFFFFFFF`: mount triggers full FAT scan; `FreeCount` correct after scan; FSInfo written on unmount
- [ ] Dual-FAT: corrupt FAT2 manually; mount → serial shows `[FAT32] FAT mismatch ... repairing FAT2`; FAT2 repaired byte-for-byte to match FAT1
- [ ] LFN write: create file `"Long File Name Test.txt"` → directory entry has correct LFN slots; read back name matches; delete → LFN slots zeroed (`0xE5`)
- [ ] Timestamps: create file, check `CrtTime`; write to file, check `WrtTime` updated; read file, check `LstAccDate` updated; timestamps parse to reasonable UTC values
- [ ] fsck: `chkdsk D: /fat32` on clean volume → `0 errors`; inject cross-link → reports cross-link; `/fix` → resolves
- [ ] Case-insensitive: `vfs_open("c:\\impossible\\system32\\cmd.exe")` returns same node as `vfs_open("C:\\Impossible\\System32\\cmd.exe")`
- [ ] Share-mode: open file with `WRITE, no-share`; second open with `READ` → `STATUS_SHARING_VIOLATION`; after close, second open succeeds
- [ ] Delete-on-close: open with `DELETE_ON_CLOSE`; second open returns `STATUS_DELETE_PENDING`; close first handle → file deleted; verify directory no longer contains entry
- [ ] Byte-range lock: lock bytes 0–1023 exclusive; second lock on bytes 512–1535 → `STATUS_FILE_LOCK_CONFLICT`; unlock → second lock succeeds
- [ ] Feature stubs: `FindFirstStreamW` returns only `::$DATA`; `GetFileSecurity` returns Everyone:Full-Control SD; `FSCTL_GET_REPARSE_POINT` → `STATUS_NOT_A_REPARSE_POINT`
- [ ] Commit: `"fs: FAT32 hardening + VFS Win32 semantics -- BPB, LFN, fsck, case-fold, share-mode, locks, stubs"`

> **Test runner:** `scripts\debug\kernel\run-fs-tests.bat` (SUITE=fs) | covers `test_register_fat32_hardening()` + `test_register_vfs_semantics()` once §15 lands tests; existing test_vfs.c suites also run under this bat.
