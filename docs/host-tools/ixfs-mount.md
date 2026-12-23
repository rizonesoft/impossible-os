<!-- docs: covers=todo/14-host-tools/TODO-02-ixfs-mount.md sources=tools/ixfs-mount,tools/ixfs-mount/mount-ixfs-usb.sh,include/kernel/fs/ixfs_disk.h,tools/make-system-disk.c reviewed=2026-11-23 order=2 -->
# IXFS Mount (Linux)

## What is it?

`ixfs-mount` mounts an IXFS partition from a disk image or a USB drive as an ordinary Linux directory through libfuse3, so a developer can browse and copy Impossible OS files without booting the OS. It is a host tool built by [`tools/build-host.sh`](host-tools-build.md), with a parser of its own over the kernel's on-disk structures. It reads the images the current kernel makes (format version 3) and mounts those read-only; **its write path, for version 2, does not maintain all the metadata the kernel checks**. Read [What is not implemented yet?](#what-is-not-implemented-yet) before mounting anything you care about.

## How does it work?

The tool is four layers in [`tools/ixfs-mount/`](../../tools/ixfs-mount/):

- **Disk layer** ([`ixfs-disk.c`](../../tools/ixfs-mount/ixfs-disk.c)): opens the image or device, reads the GPT and finds the partition by its 1-based index. Index 0 treats the whole file as a bare IXFS volume.
- **Core parser** ([`ixfs-core.c`](../../tools/ixfs-mount/ixfs-core.c)): superblock, inode table, inline extents, directory entries, the block bitmap and the write operations (create, write, delete, rename, flush).
- **On-disk structures** ([`ixfs-structs.h`](../../tools/ixfs-mount/ixfs-structs.h)): the kernel's own [`ixfs_disk.h`](../../include/kernel/fs/ixfs_disk.h), compiled into both. It also holds the rules that say whether a layout, a journal and its last transaction are sound, so the tool opens no volume the kernel refuses for one of them.
- **FUSE front end** ([`ixfs-fuse-linux.c`](../../tools/ixfs-mount/ixfs-fuse-linux.c)): maps `getattr`, `readdir`, `open`, `read`, `write`, `create`, `mkdir`, `unlink`, `rmdir`, `rename` and `truncate` onto the core. It mounts read-write when the block bitmap loads and read-only otherwise, and always passes `-o default_permissions`.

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
| `fusermount -u <mountpoint>` | Unmount; the tool then writes back the block bitmap and superblock if anything changed |
| `tools/ixfs-mount/mount-ixfs-usb.sh [/dev/sdX]` | Auto-detect or name the USB device |
| `ixfs_open`, `ixfs_read_inode`, `ixfs_readdir`, `ixfs_lookup`, `ixfs_read_data`, `ixfs_write_data`, `ixfs_create`, `ixfs_delete`, `ixfs_rename`, `ixfs_flush` | The core API in [`ixfs-core.h`](../../tools/ixfs-mount/ixfs-core.h), meant to be shared with the planned disk-inspect and fsck tools |
| `test_ixfs_core <image> <partition>` | Development check built with `make test` in the tool directory |

## How do I use it?

Build it with libfuse3 installed, then pick the right partition. The default image made by [`tools/make-system-disk.c`](../../tools/make-system-disk.c) has the EFI system partition first, the BlackBox FAT32 partition second and IXFS third; the A/B layout adds a second IXFS slot. The roadmap's examples still say `:2`, which is now the BlackBox partition.

The tool mounts read-write whenever it can load the block bitmap, so always pass `-o ro` and work on a copy of a version 2 volume:

```bash
sudo apt install libfuse3-dev
bash tools/build-host.sh
cp build/system-disk.img /tmp/inspect.img
mkdir -p /tmp/ixfs
build/host-tools/ixfs-mount /tmp/inspect.img:3 /tmp/ixfs -o ro
ls /tmp/ixfs
fusermount -u /tmp/ixfs
```

The development check shows what the parser sees. Against the image built on 2026-12-23 (listing cut):

```text
Disk: partition 3 at offset 203423744 (282066944 bytes)
Sector 0 magic: 0x49584653 (IXFS OK)
IXFS: "Impossible OS" v3, 68864 blocks (63735 free)
Volume is read-only

ROOT directory (inode 1):
  FILE   57032  sysinfo.exe
  DIR     2304  Impossible
  DIR      768  Users

Lookup test: Impossible/ found (inode 31)
```

## What is not implemented yet?

All of the following are filed in section 6 of the roadmap, [Resync the Host Parser with the IXFS v2 On-Disk Format](../../todo/14-host-tools/TODO-02-ixfs-mount.md#6-resync-the-host-parser-with-the-ixfs-v2-on-disk-format).

- **Writes skip metadata the kernel checks.** The kernel keeps a CRC32C table for data blocks, a write-ahead journal, block refcounts and snapshots (see [IXFS Advanced Features](../storage/ixfs-advanced.md)); the host write path updates none of them. Do not mount a real image read-write.
- **Rename stays in one directory.** `ixfs_fuse_rename` resolves only the source's parent, so moving a file into another directory renames it inside its old one.
- **Truncate is partial.** Truncating to zero reports success without freeing blocks; any other size returns `ENOSYS`.
- **No Windows version.** The domain index once described a WinFsp driver; none exists.
- **No test reads the built system image.** `scripts/tests/test_ixfs_host_tools.py` builds the parser and runs it on images from `mkfs-ixfs`; the FUSE front end is not built by any test. See [Host Tools Build](host-tools-build.md#what-is-not-implemented-yet).

## How does it compare with Windows 11 and Linux?

Linux reaches foreign filesystems through FUSE drivers such as `ntfs-3g` and `ext2fsd` fills the same role on Windows; both need a separate loop device or partition step for an image. `ixfs-mount` takes `image:partition` in one argument and the USB script finds the partition by its magic. That is a smaller workflow than either for reading; writing waits for the work above.

## See also

- [IXFS Mount roadmap](../../todo/14-host-tools/TODO-02-ixfs-mount.md)
- [IXFS Core Filesystem](../storage/ixfs-core.md)
- [IXFS Advanced Features](../storage/ixfs-advanced.md)
- [IXFS Consistency Checker](ixfs-fsck.md) and [Disk Image Inspector](disk-inspect.md), which plan to reuse this parser
