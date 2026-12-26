<!-- docs: covers=todo/14-host-tools/TODO-02-ixfs-mount.md sources=tools/ixfs-mount,tools/ixfs-mount/mount-ixfs-usb.sh,include/kernel/fs/ixfs_disk.h,tools/make-system-disk.c reviewed=2026-12-25 order=2 -->
# IXFS Mount (Linux)

## What is it?

`ixfs-mount` mounts an IXFS partition from a disk image or a USB drive as an ordinary Linux directory through libfuse3, so a developer can browse and copy Impossible OS files without booting the OS. It is a host tool built by [`tools/build-host.sh`](host-tools-build.md), with a parser of its own over the kernel's on-disk structures. It reads the images the current kernel makes (format version 3) and mounts those read-only; **it only reads, whatever the version**. Read [What is not implemented yet?](#what-is-not-implemented-yet) before mounting anything you care about.

## How does it work?

The tool is four layers in [`tools/ixfs-mount/`](../../tools/ixfs-mount/):

- **Disk layer** ([`ixfs-disk.c`](../../tools/ixfs-mount/ixfs-disk.c)): opens the image or device, reads the GPT and finds the partition by its 1-based index. Index 0 treats the whole file as a bare IXFS volume.
- **Core parser** ([`ixfs-core.c`](../../tools/ixfs-mount/ixfs-core.c)): superblock, inode table, inline extents, directory entries and file data.
- **On-disk structures** ([`ixfs-structs.h`](../../tools/ixfs-mount/ixfs-structs.h)): the kernel's own [`ixfs_disk.h`](../../include/kernel/fs/ixfs_disk.h), compiled into both. It also holds the rules that say whether a layout, a journal and its last transaction are sound, so the tool opens no volume the kernel refuses for one of them.
- **FUSE front end** ([`ixfs-fuse-linux.c`](../../tools/ixfs-mount/ixfs-fuse-linux.c)): maps `getattr`, `readdir`, `open` and `read` onto the core. It always mounts read-only (`-o default_permissions,ro`), and the image is opened for reading, so nothing the tool does can change it.

```mermaid
flowchart LR
    I["image.img:3 or /dev/sdb:3"] --> D[ixfs-disk: GPT lookup]
    D --> C[ixfs-core: superblock, inodes, extents]
    C --> F[ixfs-fuse-linux: FUSE callbacks]
    F --> M["/mnt/ixfs"]
```

The USB helper [`tools/ixfs-mount/mount-ixfs-usb.sh`](../../tools/ixfs-mount/mount-ixfs-usb.sh) walks `/sys/block/sd*` and `/sys/block/nvme*`, keeps USB or removable devices, reads the first four bytes of each partition looking for the IXFS magic `0x49584653`, and mounts the first match at `/mnt/ixfs`.

## What are its interfaces?

| Interface | Notes |
| --- | --- |
| `ixfs-mount <image-or-device>:<partition> <mountpoint> [FUSE options]` | Extra arguments are passed to FUSE |
| `fusermount -u <mountpoint>` | Unmount |
| `tools/ixfs-mount/mount-ixfs-usb.sh [/dev/sdX]` | Auto-detect or name the USB device |
| `ixfs_open`, `ixfs_read_inode`, `ixfs_readdir`, `ixfs_lookup`, `ixfs_read_data` | The core API in [`ixfs-core.h`](../../tools/ixfs-mount/ixfs-core.h), meant to be shared with the planned disk-inspect and fsck tools |
| `test_ixfs_core <image> <partition>` | Development check built with `make test` in the tool directory |

## How do I use it?

Build it with libfuse3 installed, then pick the right partition. The default image made by [`tools/make-system-disk.c`](../../tools/make-system-disk.c) has the EFI system partition first, the BlackBox FAT32 partition second and IXFS third; the A/B layout adds a second IXFS slot.

The mount is read-only, so it can look at an image directly:

```bash
sudo apt install libfuse3-dev
bash tools/build-host.sh
mkdir -p /tmp/ixfs
build/host-tools/ixfs-mount build/system-disk.img:3 /tmp/ixfs
ls /tmp/ixfs
fusermount -u /tmp/ixfs
```

The development check shows what the parser sees. Against the image built on 2026-12-23 (listing cut):

```text
Disk: partition 3 at offset 203423744 (282066944 bytes)
Sector 0 magic: 0x49584653 (IXFS OK)
IXFS: "Impossible OS" v3, 68864 blocks (63735 free)

ROOT directory (inode 1):
  FILE   57032  sysinfo.exe
  DIR     2304  Impossible
  DIR      768  Users

Lookup test: Impossible/ found (inode 31)
```

## What is not implemented yet?

All of the following are filed in section 6 of the roadmap, [Resync the Host Parser with the IXFS v2 On-Disk Format](../../todo/14-host-tools/TODO-02-ixfs-mount.md#6-resync-the-host-parser-with-the-ixfs-v2-on-disk-format).

- **A bad block is an error, not zeros.** A read that meets one fails whole with an I/O error, and a volume whose root folder is not whole is not mounted. A bad block inside a folder fails the listing, which still gives the names in its other blocks; opening a file by its name stops at the bad block, so a file behind it does not open yet ([planned](../../todo/05-storage-filesystems/TODO-06-ixfs-core-win32-compat.md#17-review-follow-up-crash-safety-the-redo-journal-and-metadata-checksums)).
- **No writes.** A change to a version 3 volume has to go through its journal, with the checksum table and the block counts kept in step, as the kernel does. The tool had a writer for version 2 until 2026-12-23; it kept none of that, nothing makes such volumes any more, and it was removed (`todo/answers.md` Q186).
- **No Windows version.** The domain index once described a WinFsp driver; none exists.
- **The FUSE front end is not built by any test.** The parser is: `scripts/tests/test_ixfs_host_tools.py` runs it on images from `mkfs-ixfs`, and every healthy boot of `scripts/test-smoke.sh` has it read C: as the kernel left it. The superblock and the journal records are read past the host's cache, twice, where the image's file system has direct reads; elsewhere the cache may answer both reads. See [Host Tools Build](host-tools-build.md#what-is-not-implemented-yet).

## How does it compare with Windows 11 and Linux?

Linux reaches foreign filesystems through FUSE drivers such as `ntfs-3g` and `ext2fsd` fills the same role on Windows; both need a separate loop device or partition step for an image. `ixfs-mount` takes `image:partition` in one argument and the USB script finds the partition by its magic. That is a smaller workflow than either for reading; writing waits for the work above.

## See also

- [IXFS Mount roadmap](../../todo/14-host-tools/TODO-02-ixfs-mount.md)
- [IXFS Core Filesystem](../storage/ixfs-core.md)
- [IXFS Advanced Features](../storage/ixfs-advanced.md)
- [IXFS Consistency Checker](ixfs-fsck.md) and [Disk Image Inspector](disk-inspect.md), which plan to reuse this parser
