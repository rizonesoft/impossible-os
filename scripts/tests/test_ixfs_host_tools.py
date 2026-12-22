#!/usr/bin/env python3
"""The host IXFS reader (tools/ixfs-mount) on format version 3.

An image from mkfs-ixfs is given a last transaction whose block never reached
its place, as a power cut leaves one: the reader shows the volume as that commit
left it, writes nothing, and takes nothing from a journal that is damaged.
"""
import pathlib
import shutil
import struct
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
BLOCK = 4096
SB = struct.Struct("<IIIQQIIIIIIII32sIIIIIIIIIIIQI364s")
JOURNAL_START, JOURNAL_BLOCKS, JOURNAL_SEQ, CHECKSUM, SERIAL = 14, 15, 16, 23, 24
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
        subprocess.run([*flags, "-std=c11", "-o", cls.tmp / "read", mount / "test_ixfs_core.c",
                        mount / "ixfs-core.c", mount / "ixfs-disk.c"], check=True, timeout=120)
        tree = cls.tmp / "tree"
        tree.mkdir()
        (tree / "before.txt").write_bytes(b"x" * 100)
        subprocess.run([cls.tmp / "mkfs", "-o", cls.tmp / "fresh", "-s", "8M", "--populate", tree],
                       check=True, timeout=60, stdout=subprocess.DEVNULL)
        cls.fresh = (cls.tmp / "fresh").read_bytes()
        cls.sb = SB.unpack_from(cls.fresh)

    def read(self, image):
        path = self.tmp / "image"
        path.write_bytes(image)
        r = subprocess.run([self.tmp / "read", path, "0"], capture_output=True, text=True, timeout=30)
        self.assertEqual(path.read_bytes(), bytes(image), "the reader wrote the image")
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout, r.stderr

    def committed(self, seq=1, spoil=None):
        """The fresh image with transaction `seq` recorded and nothing in its place."""
        image = bytearray(self.fresh)
        name = image.index(b"before.txt", self.sb[DATA_START] * BLOCK)
        block = name // BLOCK
        listing = image[block * BLOCK:(block + 1) * BLOCK].replace(b"before.txt", b"after.txt\0")
        blocks = [(block, bytes(listing)), (0, superblock(image, _16=seq))]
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
        for spoil in (12, BLOCK + 8, 2 * BLOCK + 900, 3 * BLOCK + 60):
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
        struct.pack_into("<I", image, 4, 2)
        out, _ = self.read(image)
        self.assertIn("read-write", out)


if __name__ == "__main__":
    unittest.main()
