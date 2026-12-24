---
schema_version: 1
id: blackbox-log-extractor
domain: 14-host-tools
status: active
title: "TODO-08 -- BlackBox Log Extractor"
---

# TODO-08 -- BlackBox Log Extractor

> **Goal:** Get every log, crash report and boot record off the BlackBox volume (`X:\`) of a disk image or a real drive with one command, without booting the OS.

> [!IMPORTANT]
> **Current state (2026-12-18):** `scripts/tools/read-blackbox.sh` (mtools) already extracts the whole volume and checks its label. The volume is plain FAT32, so Windows, Linux and macOS also open it directly when the drive is attached. What is left is the script's own gaps, in section 3.

> [!NOTE]
> **Cut to one section (operator, 2026-12-18).** The plan for a separate `blackbox` program is dropped: its own GPT parser (§1) and FAT32 reader (§2), `cat` (§4), `events` (§5), `boot` (§6), `verify` (§7), a Windows build (§8) and wrapper scripts (§9). mtools, the operating systems and `jq` already do the reading, and the in-OS Event Viewer does the filtering (13-tools-accessories/TODO-02). The numbers are not used again. Reversal: the old text is in git before this change; a single command that proves worth having returns as a new section.

## Inputs

- [`scripts/tools/read-blackbox.sh`](../../scripts/tools/read-blackbox.sh) -- the extractor that ships
- [`tools/make-system-disk.c`](../../tools/make-system-disk.c) -- GPT layout, partition name and offsets
- -> XREF: `01-boot-platform/TODO-24-blackbox-service-partition.md` -- the volume and what is written to it
- -> XREF: `02-kernel-core/TODO-04-system-logging.md` -- log file formats, the events.jsonl schema and the rotated-log header
- -> XREF: `14-host-tools/TODO-06-disk-inspect.md` -- disk image browser (complementary: raw structures, not log content)

## Outcome

- One command extracts the volume from a disk image or an attached drive into a folder that holds nothing else
- Rotated logs come out readable
- There is one extractor in the tree

## Implementation Order

| S   | Order | Deliverable                                        | Depends On | Status |
| --- | :---: | -------------------------------------------------- | ---------- | :----: |
| 💎  |   3   | `read-blackbox.sh` reads any image or drive, whole | --         |  [ ]   |

> 💎 = parity -- standard tooling expectation for OS development.

---

## 3. `read-blackbox.sh` Reads Any Image or Drive, Whole

**Release:** later

> **Spawned-by:** root

- [ ] Find the partition by its GPT name `BlackBox` when there is no `.info` file beside the image, so a real drive or a copied image works, in place of the fixed default offset; the label check stays
- [ ] Refuse a non-empty output directory unless `--force` clears it first: today the script copies into an existing folder and removes nothing, so a reused folder mixes two images' files
- [ ] Decompress `.N.lz4` rotated logs: parse `klog_lz4_hdr_t` by explicit little-endian offsets, check its CRC32, then LZ4-decompress, as `klog_decompress_rotated` does (XREF: 02-kernel-core/TODO-04 §13)
- [ ] Remove `tools/ixfs-mount/extract-logs.sh`: it mounts partition 2 through `ixfs-mount` and reads `Impossible/System/Logs`, but partition 2 is the BlackBox volume and the logs are in `X:\Logs\`
- [ ] Commit: `"tools: read-blackbox reads any image or drive, whole"`

**Test checkpoint:** On an image with its `.info` file removed, `bash scripts/tools/read-blackbox.sh <image> <empty dir>` extracts the same files as with it; a second run into that folder is refused; a planted `.1.lz4` log comes out as text.

---

## OS Comparison

| S   | Feature                   | 🪟 Win11        | 🐧 Linux         | 🚀 Impossible OS                 |
| --- | ------------------------- | --------------- | ---------------- | -------------------------------- |
| 💎  | Log extraction from image | ⚠️ Mount + copy | ✅ mount -o loop | ✅ read-blackbox.sh (gaps in §3) |

## Unit Tests

- [ ] The section 3 checkpoint as a case in `scripts/test-tooling.sh`, on a small image it builds itself

## Verification

- [ ] `bash scripts/tools/read-blackbox.sh build/system-disk.img <dir>` after a boot: every folder of `X:` is there, and `Logs/kernel.log` holds that boot
