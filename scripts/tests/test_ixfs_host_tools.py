#!/usr/bin/env python3
"""The host IXFS reader (tools/ixfs-mount) on format version 3.

An image from mkfs-ixfs is given a last transaction whose block never reached
its place, as a power cut leaves one: the reader shows the volume as that commit
left it, writes nothing, and takes nothing from a journal that is damaged.
"""
import os
import pathlib
import re
import resource
import shutil
import signal
import struct
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
BLOCK = 4096
SB = struct.Struct("<IIIQQIIIIIIII32sIIIIIIIIIIIQI364s")
JOURNAL_START, JOURNAL_BLOCKS, JOURNAL_SEQ, CHECKSUM, SERIAL = 14, 15, 16, 23, 24
TABLE, PER_TABLE = 21, 1023
VERSION, DATA_START = 1, 11


def crc32c(data):
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 if crc & 1 else 0)
    return crc ^ 0xFFFFFFFF


def superblock(image, **change):
    """The image's superblock as a block, with fields changed and sealed again."""
    f = list(SB.unpack_from(image))
    for index, value in change.items():
        f[int(index[1:])] = value
    f[CHECKSUM] = 0
    f[CHECKSUM] = crc32c(SB.pack(*f))
    return SB.pack(*f).ljust(BLOCK, b"\0")


@unittest.skipUnless(shutil.which("gcc"), "needs gcc")
class HostReader(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = pathlib.Path(tempfile.mkdtemp(prefix="ixfs-host-"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        mount = ROOT / "tools/ixfs-mount"
        flags = ["gcc", "-O2", "-Wall", "-Wextra", "-Werror", "-D_FILE_OFFSET_BITS=64"]
        subprocess.run([*flags, "-o", cls.tmp / "mkfs", ROOT / "tools/mkfs-ixfs.c"], check=True, timeout=120)
        subprocess.run([*flags, "-std=c11", "-I", ROOT / "include", "-o", cls.tmp / "read", mount / "test_ixfs_core.c",
                        mount / "ixfs-core.c", mount / "ixfs-disk.c"], check=True, timeout=120)
        subprocess.run([*flags, "-std=c11", "-I", ROOT / "include", "-o", cls.tmp / "writes",
                        mount / "test_ixfs_writes.c", mount / "ixfs-core.c", mount / "ixfs-disk.c"],
                       check=True, timeout=120)
        tree = cls.tmp / "tree"
        tree.mkdir()
        (tree / "before.txt").write_bytes(b"x" * 100)
        subprocess.run([cls.tmp / "mkfs", "-o", cls.tmp / "fresh", "-s", "8M", "--populate", tree],
                       check=True, timeout=60, stdout=subprocess.DEVNULL)
        cls.fresh = (cls.tmp / "fresh").read_bytes()
        cls.sb = SB.unpack_from(cls.fresh)

    def read(self, image, rc=0):
        path = self.tmp / "image"
        path.write_bytes(image)
        r = subprocess.run([self.tmp / "read", path, "0"], capture_output=True, text=True, timeout=8)
        self.assertEqual(path.read_bytes(), bytes(image), "the reader wrote the image")
        self.assertEqual(r.returncode, rc, r.stderr)
        return r.stdout, r.stderr

    def committed(self, seq=1, spoil=None):
        """The fresh image with transaction `seq` recorded and nothing in its place."""
        image = bytearray(self.fresh)
        name = image.index(b"before.txt", self.sb[DATA_START] * BLOCK)
        block = name // BLOCK
        listing = image[block * BLOCK:(block + 1) * BLOCK].replace(b"before.txt", b"after.txt\0")
        table = list(struct.unpack_from(f"<{PER_TABLE}I", image, self.sb[TABLE] * BLOCK))
        table[block] = crc32c(listing)
        own = crc32c(struct.pack(f"<{PER_TABLE + 1}I", *table, 0))
        crcs = [own] + [struct.unpack_from("<I", image, (self.sb[TABLE] + i + 1) * BLOCK - 4)[0]
                        for i in range(1, self.sb[TABLE + 1])]
        blocks = [(block, bytes(listing)), (self.sb[TABLE], struct.pack(f"<{PER_TABLE + 1}I", *table, own)),
                  (0, superblock(image, _16=seq, _26=crc32c(struct.pack(f"<{len(crcs)}I", *crcs))))]
        serial = self.sb[SERIAL]
        desc = struct.pack("<IIII16x", 0x4458584A, serial, seq, len(blocks))
        desc += b"".join(struct.pack("<II", b, crc32c(d)) for b, d in blocks)
        desc = desc.ljust(BLOCK, b"\0")
        rec = struct.pack("<IIIII488x", 0x4358584A, serial, seq, len(blocks), crc32c(desc))
        rec += struct.pack("<I", crc32c(rec))
        at = (self.sb[JOURNAL_START] + (seq & 1) * (self.sb[JOURNAL_BLOCKS] // 2)) * BLOCK
        area = bytearray(rec.ljust(BLOCK, b"\0") + desc + b"".join(d for _, d in blocks))
        if spoil is not None:
            area[spoil] ^= 1
        image[at:at + len(area)] = area
        return image

    def test_a_fresh_volume_reads_and_takes_no_write(self):
        self.assertEqual(self.sb[VERSION], 3)
        out, err = self.read(self.fresh)
        self.assertIn("before.txt", out)
        self.assertIn("read-only", out)
        self.assertEqual(err, "")

    def test_the_last_commit_is_read_from_the_journal(self):
        out, err = self.read(self.committed())
        self.assertIn("after.txt", out)
        self.assertNotIn("before.txt", out)
        self.assertEqual(err, "")

    def test_a_damaged_journal_gives_nothing(self):
        # the record's count, the descriptor, a block it holds, its superblock
        for spoil in (12, BLOCK + 8, 2 * BLOCK + 900, 4 * BLOCK + 60):
            with self.subTest(spoil=spoil):
                out, err = self.read(self.committed(spoil=spoil))
                self.assertIn("before.txt", out)
                self.assertIn("journal is damaged", err)

    def test_a_number_no_crash_leaves_is_damage(self):
        out, err = self.read(self.committed(seq=3))
        self.assertIn("before.txt", out)
        self.assertIn("journal is damaged", err)

    def test_version_2_is_still_written(self):
        image = bytearray(self.fresh)
        image[:BLOCK] = superblock(image, **{f"_{TABLE + 1}": 2})   # 1024 entries a table block, not 1023
        struct.pack_into("<I", image, 4, 2)
        out, _ = self.read(image)
        self.assertIn("read-only", out, "a version number changed by damage opened the volume to writes")
        struct.pack_into("<I", image, 128, crc32c(image[:112]))
        out, _ = self.read(image)
        self.assertIn("read-write", out)

    def version_2(self, change=()):
        """The fresh image as a volume of version 2, with (offset, bytes) changed."""
        image = bytearray(self.fresh)
        image[:BLOCK] = superblock(image, **{f"_{VERSION}": 2, f"_{TABLE + 1}": 2})
        struct.pack_into("<I", image, 128, crc32c(image[:112]))
        for at, data in change:
            image[at:at + len(data)] = data
        return image

    def test_deleting_a_file_frees_only_its_own_blocks(self):
        name = self.fresh.index(b"before.txt", self.sb[DATA_START] * BLOCK)
        listing = name // BLOCK
        node = self.sb[9] * BLOCK + struct.unpack_from("<I", self.fresh, name - 4)[0] * 128
        own = struct.unpack_from("<Q", self.fresh, node + 32)[0]
        cases = {
            "its data": ((), own),
            "a hole longer than the metadata": (((node + 32, struct.pack("<QI", 0, self.sb[3])),), None),
            "bytes in the inode that read as an extent":
                (((node + 32, struct.pack("<QI", listing, 1)), (node + 80, bytes([1, 2]))), None),
        }
        for what, (change, freed) in cases.items():
            with self.subTest(what=what):
                path = self.tmp / "image"
                path.write_bytes(self.version_2(change))
                r = subprocess.run([self.tmp / "read", path, "0", "before.txt"], capture_output=True, text=True, timeout=8)
                self.assertEqual(r.returncode, 0, r.stderr)
                image, start = path.read_bytes(), self.sb[7] * BLOCK
                used = {b for b in range(self.sb[3])
                        if (self.fresh[start + b // 8] & ~image[start + b // 8]) >> b % 8 & 1}
                self.assertEqual(used, {freed} if freed else set())

    def test_a_write_that_fails_is_reported_and_is_the_last(self):
        listing = self.fresh.index(b"before.txt", self.sb[DATA_START] * BLOCK) // BLOCK * BLOCK
        path = self.tmp / "image"
        path.write_bytes(self.version_2())

        def limit():
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE, (listing, listing))

        r = subprocess.run([self.tmp / "read", path, "0", "before.txt"], capture_output=True, text=True, timeout=8,
                           preexec_fn=limit)
        self.assertEqual(r.returncode, 1, "a delete whose folder was not written says it is done")
        start = self.sb[7] * BLOCK
        self.assertEqual(path.read_bytes()[start:start + BLOCK], self.fresh[start:start + BLOCK],
                         "the blocks of a file its folder still names are free")
        name = self.fresh.index(b"before.txt", self.sb[DATA_START] * BLOCK)
        node = self.sb[9] * BLOCK + struct.unpack_from("<I", self.fresh, name - 4)[0] * 128
        self.assertEqual(path.read_bytes()[node:node + 128], self.fresh[node:node + 128],
                         "its folder still names it, and its inode is free")

    def write(self, length, change=(), limit=None):
        """Write `length` bytes over before.txt of a version 2 image: the exit code, what the writer
        said, the file's block, its size afterwards and the image."""
        name = self.fresh.index(b"before.txt", self.sb[DATA_START] * BLOCK)
        node = self.sb[9] * BLOCK + struct.unpack_from("<I", self.fresh, name - 4)[0] * 128
        own = struct.unpack_from("<Q", self.fresh, node + 32)[0]
        path = self.tmp / "image"
        path.write_bytes(self.version_2(change))

        def limited():
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE, ((own + 1) * BLOCK,) * 2)

        r = subprocess.run([self.tmp / "read", path, "0", "before.txt", str(length)], capture_output=True, text=True,
                           timeout=8, preexec_fn=limited if limit else None)
        said = int(re.search(r"^wrote (-?\d+)$", r.stdout, re.M).group(1))
        image = path.read_bytes()
        size = [image[node + i:node + i + 8] for i in range(0, 32, 4)]
        return r.returncode, said, own, [struct.unpack("<Q", s)[0] for s in size], image

    def test_a_long_write_that_fails_part_way_is_a_failure(self):
        code, said, own, _, image = self.write(3 * BLOCK, limit=True)
        self.assertEqual(image[own * BLOCK:(own + 1) * BLOCK], b"w" * BLOCK, "the first block was written")
        self.assertEqual((code, said), (1, -1), "a write that lost its second block says it is done")

    def test_a_write_that_fills_the_volume_keeps_what_fits(self):
        full = ((self.sb[7] * BLOCK, b"\xff" * BLOCK),)
        code, said, _, sizes, _ = self.write(3 * BLOCK, full)
        self.assertEqual((code, said), (0, BLOCK))
        self.assertIn(BLOCK, sizes, "the file on the disk is as long as the write said")

    def test_a_read_only_volume_refuses_a_change(self):
        path = self.tmp / "image"
        path.write_bytes(self.fresh)
        r = subprocess.run([self.tmp / "read", path, "0", "before.txt"], capture_output=True, text=True, timeout=8)
        self.assertIn("read-only", r.stdout)
        self.assertIn("\ndelete -1\n", r.stdout, "a delete on a read-only volume says it is done")
        self.assertEqual(r.returncode, 1)
        self.assertEqual(path.read_bytes(), self.fresh)

        # and so does a write
        r = subprocess.run([self.tmp / "read", path, "0", "before.txt", "100"], capture_output=True, text=True,
                           timeout=8)
        self.assertIn("\nwrote -1\n", r.stdout)
        self.assertEqual((r.returncode, path.read_bytes()), (1, self.fresh))

    def test_a_change_that_cannot_be_made_changes_nothing(self):
        for case in ("no-bitmap", "no-such-inode", "full", "full-parent"):
            with self.subTest(case=case):
                path = self.tmp / "image"
                before = self.version_2()
                path.write_bytes(before)
                r = subprocess.run([self.tmp / "writes", path, case], capture_output=True, text=True, timeout=30)
                self.assertEqual(r.returncode, 0, r.stderr)
                if case != "full-parent":       # which made the files that fill the folder
                    self.assertEqual(path.read_bytes(), bytes(before))

    def test_the_longest_folder_ends(self):
        """2^32 slots less one block, all in a hole: the reader says it cannot be read, and stops."""
        blocks, root = 1 << 28, self.sb[9] * BLOCK + 128
        bitmap, table = blocks // (BLOCK * 8), blocks // 1024
        shift = bitmap + table
        head = superblock(self.fresh, **{f"_{VERSION}": 2, "_3": blocks, "_7": self.sb[DATA_START], "_8": bitmap,
                                         f"_{TABLE}": self.sb[DATA_START] + bitmap, f"_{TABLE + 1}": table,
                                         f"_{DATA_START}": self.sb[DATA_START] + shift})
        path = self.tmp / "long"
        self.addCleanup(path.unlink, missing_ok=True)
        with open(path, "wb") as f:
            f.write(self.fresh)
            f.seek(0)
            f.write(head)
            f.seek(128)
            f.write(struct.pack("<I", crc32c(head[:112])))
            f.seek(root + 8)
            f.write(struct.pack("<Q", 1 << 40))
            f.seek(root + 32)
            f.write(struct.pack("<QI", 0, blocks))
            f.truncate(blocks * BLOCK)
        r = subprocess.run([self.tmp / "read", path, "0"], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn("could not be read", r.stderr)

    def test_a_damaged_block_is_not_read(self):
        image = bytearray(self.fresh)
        name = image.index(b"before.txt", self.sb[DATA_START] * BLOCK)
        image[name] ^= 1
        out, err = self.read(image, rc=1)
        self.assertNotIn("efore.txt", out)
        self.assertIn("could not be read", err)

    def test_a_damaged_table_vouches_for_nothing(self):
        image = bytearray(self.fresh)
        image[self.sb[TABLE] * BLOCK + 4000] ^= 1
        path = self.tmp / "image"
        path.write_bytes(image)
        r = subprocess.run([self.tmp / "read", path, "0"], capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 1)
        self.assertIn("checksum table is damaged", r.stderr)

    def test_an_older_part_of_the_table_is_named(self):
        # every part whole, and the superblock's checksum over them another: a lost write
        image = bytearray(self.fresh)
        image[:BLOCK] = superblock(image, _26=self.sb[26] ^ 1)
        out, err = self.read(image)
        self.assertIn("before.txt", out)
        self.assertIn("older copy", err)
        self.assertNotIn("cannot be read", err)

    def test_a_journal_said_to_cover_the_data_vouches_for_none(self):
        image = bytearray(self.fresh)
        image[image.index(b"before.txt", self.sb[DATA_START] * BLOCK)] ^= 1
        image[:BLOCK] = superblock(image, **{f"_{JOURNAL_BLOCKS}": 0xFFFFFF})
        path = self.tmp / "image"
        path.write_bytes(image)
        r = subprocess.run([self.tmp / "read", path, "0"], capture_output=True, text=True, timeout=30)
        self.assertNotIn("efore.txt", r.stdout, "a damaged block was read with no check")

    def refused(self, image):
        path = self.tmp / "image"
        path.write_bytes(image)
        r = subprocess.run([self.tmp / "read", path, "0"], capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertNotIn("before.txt", r.stdout)
        return r.stderr

    def test_a_damaged_superblock_opens_nothing(self):
        image = bytearray(self.fresh)
        image[40] ^= 1
        self.assertIn("superblock is damaged", self.refused(image))

    def test_a_layout_the_kernel_refuses_opens_nothing(self):
        for field, value in ((2, 8192), (9, self.sb[8] + 1), (8, 2), (9, 0),
                             (JOURNAL_BLOCKS, self.sb[JOURNAL_BLOCKS] + 2),
                             (3, self.sb[3] + 1), (7, 0), (18, self.sb[18] + 1), (TABLE + 1, self.sb[TABLE + 1] + 1)):
            with self.subTest(field=field, value=value):
                image = bytearray(self.fresh)
                image[:BLOCK] = superblock(image, **{f"_{field}": value})
                self.assertIn("superblock is damaged", self.refused(image))

    def test_a_version_2_layout_the_kernel_refuses_opens_nothing(self):
        for field, value in ((3, self.sb[3] + 1), (7, 0), (JOURNAL_START, 0), (JOURNAL_BLOCKS, 1),
                             (18, self.sb[18] + 1), (TABLE + 1, 3)):
            with self.subTest(field=field, value=value):
                image = bytearray(self.fresh)
                image[:BLOCK] = superblock(image, **{f"_{VERSION}": 2, f"_{TABLE + 1}": 2, f"_{field}": value})
                struct.pack_into("<I", image, 128, crc32c(image[:112]))
                self.assertIn("superblock is damaged", self.refused(image))

    def test_version_0_opens_nothing(self):
        image = bytearray(self.fresh)
        image[:BLOCK] = superblock(image, **{f"_{VERSION}": 0})
        self.assertIn("unsupported version 0", self.refused(image))

    def test_a_damaged_journal_over_an_older_table_opens_nothing(self):
        # blocks of two transactions may be in their places, and nothing tells which
        image = self.committed(spoil=12)
        image[:BLOCK] = superblock(image, _26=self.sb[26] ^ 1)
        self.assertIn("the volume cannot be read", self.refused(image))

    def sealed(self, block, at, data):
        """The fresh image with bytes of one block changed, and every checksum over it made to match."""
        image = bytearray(self.fresh)
        image[block * BLOCK + at:block * BLOCK + at + len(data)] = data
        part = (self.sb[TABLE] + block // PER_TABLE) * BLOCK
        struct.pack_into("<I", image, part + block % PER_TABLE * 4, crc32c(image[block * BLOCK:(block + 1) * BLOCK]))
        struct.pack_into("<I", image, part + PER_TABLE * 4, block // PER_TABLE)
        struct.pack_into("<I", image, part + PER_TABLE * 4, crc32c(image[part:part + BLOCK]))
        crcs = [struct.unpack_from("<I", image, (self.sb[TABLE] + i + 1) * BLOCK - 4)[0]
                for i in range(self.sb[TABLE + 1])]
        image[:BLOCK] = superblock(image, _26=crc32c(struct.pack(f"<{len(crcs)}I", *crcs)))
        return image

    def test_a_folder_is_read_within_its_bounds(self):
        inodes, root = self.sb[9], 128
        name = self.fresh.index(b"before.txt", self.sb[DATA_START] * BLOCK)
        listing = name // BLOCK
        self.assertLess(listing, 256)
        out, err = self.read(self.sealed(listing, name % BLOCK, b"after.txt\0"))
        self.assertIn("after.txt", out, "a sealed change reads: what follows is refused for what it says")
        self.assertEqual(err, "")
        # 255 extents, the fifth, past the inode's room, naming the listing again
        more = bytearray(self.fresh[inodes * BLOCK + root:inodes * BLOCK + root + 92])
        struct.pack_into("<Q", more, 8, 2 * BLOCK)
        struct.pack_into("<BBHII", more, 80, listing, 0, 0, 0, 1)
        cases = {
            "an extent past the four an inode holds": (inodes, root, bytes(more)),
            "an extent in the journal": (inodes, root + 32, struct.pack("<Q", self.sb[JOURNAL_START] + 1)),
            "an extent whose number wraps": (inodes, root + 32, struct.pack("<Q", (1 << 32) + listing)),
            "a folder longer than its extents": (inodes, root + 8, struct.pack("<Q", 1 << 40)),
            "a name with no end": (listing, name % BLOCK, b"A" * 252),
            "an inode past the last": (listing, name % BLOCK - 4, struct.pack("<I", (listing - inodes) * 32)),
        }
        for what, (block, at, data) in cases.items():
            with self.subTest(what=what):
                _, err = self.read(self.sealed(block, at, data), rc=1)
                self.assertIn("could not be read", err)
        # an extent that starts just below 2^64 and would come round to the listing
        node = bytearray(self.fresh[inodes * BLOCK + root:inodes * BLOCK + root + 44])
        struct.pack_into("<Q", node, 8, (listing + 2) * BLOCK)
        struct.pack_into("<QI", node, 32, (1 << 64) - 1, listing + 2)
        out, err = self.read(self.sealed(inodes, root, bytes(node)), rc=1)
        self.assertIn("could not be read", err)
        self.assertNotIn("before.txt", out)

    def mkfs(self, *args, **kw):
        return subprocess.run([self.tmp / "mkfs", *args], capture_output=True, text=True, timeout=60, **kw)

    def test_mkfs_cut_short_leaves_no_volume(self):
        path = self.tmp / "cut"
        path.write_bytes(bytes(BLOCK) + self.fresh)

        def limit():
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE, (4 << 20, 4 << 20))

        r = self.mkfs("-o", path, "-s", "8M", "--offset", str(BLOCK), preexec_fn=limit)
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertEqual(path.read_bytes()[BLOCK:2 * BLOCK], bytes(BLOCK), "a superblock over half a volume")
        r = self.mkfs("-o", path, "-s", "8M", "--offset", str(BLOCK))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(path.stat().st_size, BLOCK + (8 << 20))

    def test_mkfs_refuses_what_it_cannot_hold(self):
        r = self.mkfs("-o", self.tmp / "big", "-s", "33G")
        self.assertEqual(r.returncode, 1)
        self.assertIn("32 GiB", r.stderr)
        tree = self.tmp / "gone"
        tree.mkdir()
        os.symlink("nowhere", tree / "link")
        r = self.mkfs("-o", self.tmp / "part", "-s", "8M", "--populate", tree)
        self.assertEqual(r.returncode, 1, "a file was left out and the image called done")
        self.assertIn("link", r.stderr)


if __name__ == "__main__":
    unittest.main()
