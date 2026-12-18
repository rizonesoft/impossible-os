<!-- docs: covers=todo/14-host-tools/TODO-08-blackbox-log-extractor.md sources=scripts/tools/read-blackbox.sh,tools/ixfs-mount/extract-logs.sh,tools/make-system-disk.c,tools/boot-timeline/boot_timeline.py reviewed=2026-12-18 order=8 -->
# BlackBox Log Extractor

## What is it?

The BlackBox extractor gets the kernel's logs, boot records and crash reports off the BlackBox partition (`X:\`) of a disk image without booting the OS, so a developer, a CI job or an agent can read them after a run. It is a shell script, [`scripts/tools/read-blackbox.sh`](../../scripts/tools/read-blackbox.sh), built on mtools. The volume is plain FAT32, so a real drive can also simply be plugged into a Windows, Linux or macOS computer and opened.

## How does it work?

**What the OS writes.** The BlackBox partition is the second GPT partition of the system disk, a 128 MiB FAT32 volume labelled `BLACKBOX` ([`tools/make-system-disk.c`](../../tools/make-system-disk.c)). The kernel writes to fixed folders: `Logs\` (per-subsystem logs such as `kernel.log`, `fs.log` and `network.log`, plus `events.jsonl`), `Logs\Serial\` (the serial capture per boot session), `Boot\` (health and history records), `Crash\` and `Crash\WER\`, `Perf\` (`boot-profile.log`, `boot-timeline.json`), `Diag\` and `Tools\`. The layout is described on [BlackBox Service Partition](../boot/blackbox-service-partition.md).

**The extractor that ships.** `read-blackbox.sh` reads the partition's byte offset from `build/system-disk.img.info` (parsed as data, never executed), checks with mtools that a FAT volume is there and that its label is exactly `BLACKBOX`, and then copies every folder with `mcopy`, reporting a count per folder. Without the `.info` file it falls back to a fixed default offset and says so.

```mermaid
flowchart LR
    I[system-disk.img] --> O[.info file: partition offset]
    O --> L[mtools: check the BLACKBOX label]
    L --> X[copy every folder out]
```

## What are its interfaces?

| Interface | Status |
| --- | --- |
| `bash scripts/tools/read-blackbox.sh [image] [outdir]` | Shipped; needs mtools; default output `build/blackbox-extract` |
| `build/system-disk.img.info` with `BB_OFFSET` | Shipped |
| `tools/boot-timeline/boot_timeline.py` for `Perf\boot-timeline.json` | Shipped |

## How do I use it?

After a build and a boot (for example `bash scripts/test-smoke.sh`), extract and read the logs:

```bash
sudo apt install mtools
out=build/blackbox-$(date +%Y%m%d-%H%M%S)
bash scripts/tools/read-blackbox.sh build/system-disk.img "$out"
less "$out"/Logs/kernel.log
jq -c 'select(.lvl == "WARN")' "$out"/Logs/events.jsonl
```

On the image built on 2026-09-30 the script reported 8 files in `Logs/`, 1 in `Logs/Serial/`, 5 in `Boot/`, 2 in `Perf/`, 10 in `Diag/`, 1 in `Tools/` and none in `Crash/`. Each `events.jsonl` line carries `ts`, `lvl`, `sub`, `cpu`, `pid`, `tid`, `msg` and `dropped`; the schema is on [System Logging](../kernel/system-logging.md). Always extract into a new directory: the script copies over whatever is already there and removes nothing, so a reused folder keeps files from an earlier image, such as an old `boot-timeline.json`, and counts them. The partition can also be mounted read-only with the offset from the `.info` file, as the script's header shows.

## What is not implemented yet?

[Section 3 of the roadmap](../../todo/14-host-tools/TODO-08-blackbox-log-extractor.md#3-read-blackboxsh-reads-any-image-or-drive-whole) holds what is left: finding the partition by its GPT name when there is no `.info` file (a real drive, a copied image), refusing a folder that already holds files, and decompressing rotated `.lz4` logs. A separate `blackbox` program was planned until 2026-12-18 and then dropped, because mtools, the operating systems and `jq` already do that reading.

Two problems affect what you extract today:

- **The volume the OS writes is not clean.** `fsck.fat -n` on the partition after one boot reports a `Tools` folder whose `.` entry was overwritten, orphaned long-name entries, a long name whose checksum no longer matches its short name, and a wrong free-cluster count. mtools then shows some files by short name only (`BOOT-T~1.JSO`) and `Diag\boot-reserved.json` is missing. These are kernel FAT32 defects, filed with a reproduction in [section 18 of the FAT32 hardening roadmap](../../todo/05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md#18-post-ship-follow-up-backfill-orphan-cohort-2026-07-31), next to the short-name collision behind the lost `boot-timeline.json`.
- **`tools/ixfs-mount/extract-logs.sh` looks in the wrong place.** It mounts partition 2 through `ixfs-mount` and reads `Impossible/System/Logs`; partition 2 is now the FAT32 BlackBox volume, and logs moved there. Use `read-blackbox.sh`.

## How does it compare with Windows 11 and Linux?

Windows reads its logs with Event Viewer and `wevtutil`, and Linux with `journalctl`, which can also read a journal copied off another machine with `--directory`. Neither can open the other's image without mounting it. The BlackBox volume is plain FAT32 precisely so any host can read it with standard tools.

## See also

- [BlackBox extractor roadmap](../../todo/14-host-tools/TODO-08-blackbox-log-extractor.md)
- [BlackBox Service Partition](../boot/blackbox-service-partition.md)
- [Black Box Artifacts](../boot/black-box-artifacts.md)
- [System Logging](../kernel/system-logging.md)
- [Boot Log Analyzer](serial-analyze.md)
