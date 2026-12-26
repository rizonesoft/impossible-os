#!/usr/bin/env python3
"""The host IXFS reader (tools/ixfs-mount) on format version 3.

An image from mkfs-ixfs is given a last transaction whose block never reached
its place, as a power cut leaves one: the reader shows the volume as that commit
left it, writes nothing, and takes nothing from a journal that is damaged.
"""
import errno
import concurrent.futures
import itertools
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
VERSION, INODE_START, DATA_START = 1, 9, 11


# A device whose first read of the block at $STALE gives what it held before: zeros. The system's cache keeps such a
# read, so each buffered read of that block gives them again. With $NO_DIRECT there are no direct reads and no cache;
# with $SECTOR they come in that unit only. A direct read that touches $DIRECT_EIO (start+length) fails. Read number
# $WRONG goes wrong once, by $HOW: "eio", "half" (that, after half of it is given), "zeros", or a file with what the device held before; a cached one stays so.
# With $THEN another read, of a later number, goes wrong too, by $THEN_HOW, and both say where. Every read that touches
# $EIO (start+length) fails.
# Each read at $AT writes "at"; the first $BAD of them fail, and those after the first $GOOD.
STALE = """
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
__attribute__((unused)) static ssize_t stale_pread(int fd, void *buf, size_t len, off_t pos)
{
    static int done;
    const char *at = getenv("STALE");
    const off_t from = at ? (off_t)atoll(at) : -1;
    const char *unit = getenv("SECTOR"), *bad = getenv("DIRECT_EIO");
    const int direct = (fcntl(fd, F_GETFL) & O_DIRECT) != 0, none = getenv("NO_DIRECT") != NULL;
    long long start = 0, size = 0;
    ssize_t got;

    if (direct && (none || (unit && (pos % atoi(unit) || len % (size_t)atoi(unit))))) {
        errno = EINVAL;
        return -1;
    }
    if (direct && bad && sscanf(bad, "%lld+%lld", &start, &size) == 2 && pos < start + size && start < pos + (off_t)len) {
        errno = EIO;
        return -1;
    }
    if (getenv("EIO") && sscanf(getenv("EIO"), "%lld+%lld", &start, &size) == 2 && pos < start + size &&
        start < pos + (off_t)len) {
        errno = EIO;
        return -1;
    }
    got = pread(fd, buf, len, pos);
    if (getenv("AT") && pos == atoll(getenv("AT"))) {
        static int seen;

        fputs("at\\n", stderr);
        if (++seen > atoi(getenv("GOOD")) || (getenv("BAD") && seen <= atoi(getenv("BAD")))) {
            errno = EIO;
            return -1;
        }
    }
    if (getenv("WRONG")) {
        static int calls;
        static off_t kept = -1;
        const int then = getenv("THEN") && calls + 1 == atoi(getenv("THEN"));
        const int now = ++calls == atoi(getenv("WRONG")) || then;

        if (now) {
            fputs("wrong\\n", stderr);
            if (getenv("THEN"))
                fprintf(stderr, "place %lld\\n", (long long)pos);
            kept = direct ? -1 : pos;
        }
        if (now || (!direct && !none && pos == kept)) {
            const char *how = getenv(then ? "THEN_HOW" : "HOW");
            int old;

            if (strcmp(how, "eio") == 0 || strcmp(how, "half") == 0) {
                memset((char *)buf + got / 2, 0, how[0] == 'h' ? (size_t)(got - got / 2) : 0);
                errno = EIO;
                return -1;
            }
            memset(buf, 0, (size_t)got);
            old = strcmp(how, "zeros") ? open(how, O_RDONLY) : -1;
            if (old >= 0) {
                got = pread(old, buf, (size_t)got, pos);
                close(old);
            }
        }
        return got;
    }
    if (got > 0 && at && pos < from + 4096 && from < pos + got && (!done || (!direct && !none))) {
        if (!done)
            fputs("stale\\n", stderr);
        done = 1;
        memset(buf, 0, (size_t)got);
    }
    return got;
}
__attribute__((unused)) static int stale_open(const char *path, int flags)
{
    if (getenv("REPLACE"))
        rename(getenv("REPLACE"), getenv("IMAGE"));
    if (getenv("OPEN_ERRNO")) {
        errno = atoi(getenv("OPEN_ERRNO"));
        return -1;
    }
    return open(path, flags);
}
#define open stale_open
#undef _GNU_SOURCE
#undef _POSIX_C_SOURCE
#define pread stale_pread
"""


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
        (cls.tmp / "stale.h").write_text(STALE)
        subprocess.run([*flags, "-std=c11", "-include", cls.tmp / "stale.h",
                        "-I", ROOT / "include", "-o", cls.tmp / "read-stale", mount / "test_ixfs_core.c",
                        mount / "ixfs-core.c", mount / "ixfs-disk.c"], check=True, timeout=120)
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

    def committed(self, seq=1, spoil=None, name_in_it=b"after.txt\0", sealed=False):
        """The fresh image with transaction `seq` recorded and nothing in its place. A `sealed` listing ends in its
        own CRC32C, so every such listing has one and the same sum."""
        image = bytearray(self.fresh)
        name = image.index(b"before.txt", self.sb[DATA_START] * BLOCK)
        block = name // BLOCK
        listing = image[block * BLOCK:(block + 1) * BLOCK].replace(b"before.txt", name_in_it)
        if sealed:
            listing = listing[:-4] + struct.pack("<I", crc32c(listing[:-4]))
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

    def test_a_fresh_volume_reads(self):
        self.assertEqual(self.sb[VERSION], 3)
        out, err = self.read(self.fresh)
        self.assertIn("before.txt", out)
        self.assertEqual(err, "")

    def test_the_last_commit_is_read_from_the_journal(self):
        out, err = self.read(self.committed())
        self.assertIn("after.txt", out)
        self.assertNotIn("before.txt", out)
        self.assertEqual(err, "")

    def test_one_old_read_of_the_journal_is_told_by_a_second(self):
        now = self.committed(sealed=True)
        was = self.committed(sealed=True, name_in_it=b"stale.txt\0")
        differ = [i for i in range(0, len(now), BLOCK) if now[i:i + BLOCK] != was[i:i + BLOCK]]
        self.assertEqual(len(differ), 1, "the two journals differ in the listing alone, and every sum is met")
        self.old_read_is_told(now, was, 5)

    def test_one_old_read_of_a_folder_is_told_by_a_second(self):
        """The same two commits in their places: the folder blocks have one checksum, and only a second read tells."""
        self.old_read_is_told(self.placed(self.committed(sealed=True)),
                              self.placed(self.committed(sealed=True, name_in_it=b"stale.txt\0")), 5)

    def old_read_is_told(self, now, was, least):
        image, old = self.tmp / "image", self.tmp / "was"
        image.write_bytes(now)
        old.write_bytes(was)
        for number in range(1, 40):
            with self.subTest(number=number):
                r = subprocess.run([self.tmp / "read-stale", image, "0"], capture_output=True, text=True, timeout=8,
                                   env={**os.environ, "WRONG": str(number), "HOW": str(old), "NO_DIRECT": "1"})
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertIn("after.txt", r.stdout)
                self.assertNotIn("stale.txt", r.stdout)
            if "wrong" not in r.stderr:
                break
        self.assertGreater(number, least)

    def gpt(self, start=2049):
        """What stands before a partition that starts inside a page."""
        head = bytearray(start * 512)
        struct.pack_into("<Q64xQII", head, 512, 0x5452415020494645, 2, 1, 128)
        struct.pack_into("<Q24xQQ", head, 1024, 1, start, start + len(self.fresh) // 512 - 1)
        return bytes(head)

    def test_one_stale_read_hides_no_commit(self):
        first = self.sb[JOURNAL_START] * BLOCK
        for part, head in (("0", b""), ("1", self.gpt())):
            path = self.tmp / "image"
            path.write_bytes(head + self.committed())
            half = self.sb[JOURNAL_BLOCKS] // 2 * BLOCK
            committed = self.committed()                    # its transaction, and what the transaction leaves out
            last = next(at for at in (first, first + half) if committed[at:at + 512] != self.fresh[at:at + 512])
            count = struct.unpack_from("<I", committed, last + BLOCK + 12)[0]
            blocks = (0, first, first + half, *(last + (i + 1) * BLOCK for i in range(count + 1)),
                      *((self.sb[TABLE] + i) * BLOCK for i in range(1, self.sb[TABLE + 1])),
                      self.sb[INODE_START] * BLOCK)
            for block, more in itertools.product(blocks, ({}, {"NO_DIRECT": "1"}, {"SECTOR": "4096"})):
                with self.subTest(part=part, block=block, more=more):
                    r = subprocess.run([self.tmp / "read-stale", path, part], capture_output=True, text=True,
                                       timeout=8, env={**os.environ, "STALE": str(len(head) + block), **more})
                    self.assertEqual((r.returncode, r.stderr), (0, "stale\n"))
                    self.assertIn("after.txt", r.stdout)

    def test_a_block_with_no_known_sum_is_not_read(self):
        """The table's first block is damaged, so nothing could prove what it covers: two reads each of the superblock
        and both records, one of the whole table, three more of that block, one more of the block beside it (which has to
        come the same twice, since the superblock now vouches for neither), and none after them."""
        path, image = self.tmp / "image", bytearray(self.fresh)
        image[self.sb[TABLE] * BLOCK] ^= 1
        path.write_bytes(image)
        for number in itertools.count(1):
            r = subprocess.run([self.tmp / "read-stale", path, "0"], capture_output=True, text=True, timeout=8,
                               env={**os.environ, "WRONG": str(number), "HOW": str(path), "NO_DIRECT": "1"})
            self.assertNotIn("before.txt", r.stdout)
            if "wrong\n" not in r.stderr:
                break
        self.assertEqual(number - 1, 6 + 5)

    def test_no_table_block_is_asked_for_a_fifth_time(self):
        """Every table block is whole and they do not make the superblock's table, so the table is read again. One that
        comes the same each time leaves an older table, and one that came once and then fails is lost."""
        path, image = self.tmp / "image", bytearray(self.fresh)
        image[:BLOCK] = superblock(image, _26=self.sb[26] ^ 1)
        path.write_bytes(image)
        at = self.sb[TABLE] * BLOCK
        for good in (9, 1):
            r = subprocess.run([self.tmp / "read-stale", path, "0"], capture_output=True, text=True, timeout=8,
                               env={**os.environ, "AT": str(at), "GOOD": str(good), "NO_DIRECT": "1"})
            with self.subTest(good=good):
                self.assertEqual(r.stderr.count("at\n"), 4)
                self.assertEqual("before.txt" in r.stdout, good == 9)
                self.assertIn("older copy" if good == 9 else "the checksum table is damaged", r.stderr)

    def test_each_table_block_has_its_own_four_reads(self):
        """The first block reads only the fourth time, and the second gives an older copy once."""
        path, was, image = self.tmp / "image", self.tmp / "was", bytearray(self.fresh)
        path.write_bytes(image)
        second = (self.sb[TABLE] + 1) * BLOCK
        entries = list(struct.unpack_from(f"<{PER_TABLE}I", image, second))
        entries[0] ^= 1
        struct.pack_into(f"<{PER_TABLE + 1}I", image, second, *entries,
                         crc32c(struct.pack(f"<{PER_TABLE + 1}I", *entries, 1)))
        was.write_bytes(image)
        # before the second comes on its own: two reads each of the superblock and both records
        r = subprocess.run([self.tmp / "read-stale", path, "0"], capture_output=True, text=True, timeout=8,
                           env={**os.environ, "AT": str(self.sb[TABLE] * BLOCK), "GOOD": "9", "BAD": "3",
                                "WRONG": "7", "HOW": str(was), "NO_DIRECT": "1"})
        self.assertIn("before.txt", r.stdout)
        self.assertIn("wrong\n", r.stderr)
        self.assertEqual(r.stderr.count("at\n"), 4)
        self.assertNotIn("older copy", r.stderr)

    def test_an_older_table_block_is_found_beside_a_lost_one(self):
        """The second block is damaged, so the superblock vouches for none of them; any one read gives an older copy of
        the first, or fails."""
        path, was, image = self.tmp / "image", self.tmp / "was", bytearray(self.fresh)
        first = self.sb[TABLE] * BLOCK
        image[first + BLOCK] ^= 1
        path.write_bytes(image)
        entries = [e ^ 1 if e else 0 for e in struct.unpack_from(f"<{PER_TABLE}I", image, first)]
        struct.pack_into(f"<{PER_TABLE + 1}I", image, first, *entries,
                         crc32c(struct.pack(f"<{PER_TABLE + 1}I", *entries, 0)))
        was.write_bytes(image)
        for how in (str(was), "eio", "half", "zeros"):
            for number in itertools.count(1):
                r = subprocess.run([self.tmp / "read-stale", path, "0"], capture_output=True, text=True, timeout=8,
                                   env={**os.environ, "WRONG": str(number), "HOW": how, "NO_DIRECT": "1"})
                if "wrong\n" not in r.stderr:
                    break
                with self.subTest(how=how, number=number):
                    self.assertIn("before.txt", r.stdout)
            self.assertGreater(number, 10)

    def test_a_table_block_read_whole_once_is_lost(self):
        """The second block is damaged on the disk, and one read of it gives an older copy that meets its own sum."""
        path, was, image = self.tmp / "image", self.tmp / "was", bytearray(self.fresh)
        second = (self.sb[TABLE] + 1) * BLOCK
        entries = [123, *struct.unpack_from(f"<{PER_TABLE - 1}I", image, second + 4)]
        struct.pack_into(f"<{PER_TABLE + 1}I", image, second, *entries,
                         crc32c(struct.pack(f"<{PER_TABLE + 1}I", *entries, 1)))
        was.write_bytes(image)
        image[second] ^= 1
        path.write_bytes(image)
        for number in itertools.count(1):
            r = subprocess.run([self.tmp / "read-stale", path, "0"], capture_output=True, text=True, timeout=8,
                               env={**os.environ, "WRONG": str(number), "HOW": str(was), "NO_DIRECT": "1"})
            if "wrong\n" not in r.stderr:
                break
            with self.subTest(number=number):
                self.assertIn("before.txt", r.stdout)
                self.assertIn("the checksum table is damaged", r.stderr)
        self.assertGreater(number, 10)

    def test_a_damaged_version_hides_no_commit(self):
        """Version 3 with a bit lost is 2 or 1, whose journal nobody reads. The volume has a size whose layout holds in
        every version."""
        subprocess.run([self.tmp / "mkfs", "-o", self.tmp / "nine", "-s", "9M", "--populate", self.tmp / "tree"],
                       check=True, timeout=60, stdout=subprocess.DEVNULL)
        self.fresh = (self.tmp / "nine").read_bytes()
        self.sb = SB.unpack_from(self.fresh)
        self.assertIn("after.txt", self.read(self.committed())[0])
        for version in (1, 2):
            image = bytearray(self.committed())
            self.assertEqual(struct.unpack_from("<I", image, 4)[0], 3)
            struct.pack_into("<I", image, 4, version)
            with self.subTest(version=version):
                self.assertIn("the superblock is damaged", self.refused(image))

    def test_any_one_read_may_go_wrong(self):
        """Each read the reader makes in turn: one added later that is not made again fails here."""
        path, before = self.tmp / "image", self.tmp / "before"
        path.write_bytes(self.committed())
        before.write_bytes(self.fresh)
        for how, more in itertools.product(("eio", "half", "zeros", str(before)),
                                          ({}, {"NO_DIRECT": "1"}, {"DIRECT_EIO": "512+512"})):
            for number in itertools.count(1):
                r = subprocess.run([self.tmp / "read-stale", path, "0"], capture_output=True, text=True, timeout=8,
                                   env={**os.environ, "WRONG": str(number), "HOW": how, **more})
                if not r.stderr:
                    break                                   # it makes no read of that number
                with self.subTest(how=how, more=more, number=number):
                    self.assertEqual((r.returncode, r.stderr), (0, "wrong\n"))
                    self.assertIn("after.txt", r.stdout)
                    self.assertNotIn("before.txt", r.stdout)
            self.assertGreater(number, 10)

    def judged(self, path, **env):
        """The image is as it was, and a reader that shows a volume without its last commit says that it is damaged."""
        r = subprocess.run([self.tmp / "read-stale", path, "0"], capture_output=True, text=True, timeout=8,
                           env={**os.environ, "NO_DIRECT": "1", **{k: str(v) for k, v in env.items()}})
        places = [line for line in r.stderr.splitlines() if line.startswith("place ")]
        said = [line for line in r.stderr.splitlines() if line != "wrong" and line not in places]
        well = r.returncode == 0 and "after.txt" in r.stdout and "before.txt" not in r.stdout
        self.assertTrue(well or said, (r.returncode, r.stdout))
        self.assertIn(r.returncode, (0, 1))
        return r.returncode == 0 and "after.txt" in r.stdout, r

    def test_one_bad_block_costs_what_stands_in_it(self):
        """Each block in turn never reads. What a volume holds once and cannot start without ends the read with a message:
        the superblock, the root's inode, that block's checksums, and the journal of a commit that is not in its place."""
        path, image = self.tmp / "image", self.committed()
        path.write_bytes(image)
        root = self.fresh.index(b"before.txt", self.sb[DATA_START] * BLOCK) // BLOCK
        journal = range(self.sb[JOURNAL_START], self.sb[JOURNAL_START] + self.sb[JOURNAL_BLOCKS])
        ended = waits = 0
        for block in range(root + 4):
            with self.subTest(block=block):
                shown, r = self.judged(path, EIO=f"{block * BLOCK}+{BLOCK}")
                ended += not shown
                if block not in (0, self.sb[TABLE], self.sb[INODE_START], root, *journal):
                    self.assertTrue(shown)
                if block == 0:
                    self.assertEqual((r.returncode, ".txt" in r.stdout), (1, False))
                if block in journal and not shown:
                    waits += 1
                    self.assertEqual((r.returncode, ".txt" in r.stdout), (1, False))
                    self.assertIn("a commit may be in it alone", r.stderr)
        self.assertGreater(ended, 3)
        self.assertEqual(waits, 6)      # both records, the descriptor and three blocks
        self.assertEqual(path.read_bytes(), bytes(image))
        path.write_bytes(self.placed(self.committed()))
        for block in (self.sb[TABLE], self.sb[INODE_START], root):
            with self.subTest(placed=block):    # the journal has a copy, and does not hide it
                _, r = self.judged(path, EIO=f"{block * BLOCK}+{BLOCK}")
                self.assertTrue(r.returncode or r.stderr)
                if block != root:
                    self.assertIn("the root folder cannot be read: the volume is not opened", r.stderr)

    def test_a_path_of_any_length_names_its_own_file(self):
        """Two paths with their first 1,023 bytes in common."""
        tree, path = self.tmp / "deep", self.tmp / "deep.img"
        folder = "/".join(c * 250 for c in "abcd")
        (tree / folder).mkdir(parents=True)
        (tree / folder / ("e" * 18)).write_bytes(b"1" * 10)
        (tree / folder / ("e" * 19)).write_bytes(b"2" * 20)
        self.assertEqual(len(f"/{folder}/" + "e" * 18), 1023)
        subprocess.run([self.tmp / "mkfs", "-o", path, "-s", "8M", "--populate", tree],
                       check=True, timeout=60, stdout=subprocess.DEVNULL)
        for n, says in ((18, 10), (19, 20)):
            r = subprocess.run([self.tmp / "read", path, "0", f"/{folder}/" + "e" * n],
                               capture_output=True, text=True, timeout=8)
            self.assertIn("e" * n + f": read {says}\n", r.stdout, r.stderr)

    def test_an_inode_no_kernel_writes_is_not_read(self):
        """The root the superblock names, and a map of fewer blocks than the file says it has: both would read as
        something else, another folder and zeros."""
        inodes = self.sb[INODE_START]
        _, err = self.read(superblock(self.fresh, _12=2) + self.fresh[BLOCK:], rc=1)
        self.assertIn("root folder cannot be read", err)
        _, err = self.read(self.sealed(inodes, 128 + 16, struct.pack("<I", 2)), rc=1)
        self.assertIn("root folder cannot be read", err)
        # a root cut to nothing, or to one entry, and one whose first entry is another's
        for block, at, data in ((inodes, 128 + 8, bytes(8)), (inodes, 128 + 8, struct.pack("<Q", 256)),
                                (self.sb[DATA_START], 0, struct.pack("<I", 2))):
            _, err = self.read(self.sealed(block, at, data), rc=1)
            self.assertIn("root folder cannot be read", err)

    def test_no_file_is_made_of_the_volumes_own_blocks(self):
        """A run in the bitmap, in the inode table or past the end, each under a checksum that is right."""
        tree, path = self.tmp / "own", self.tmp / "own.img"
        tree.mkdir()
        (tree / "f").write_bytes(b"x" * BLOCK)
        subprocess.run([self.tmp / "mkfs", "-o", path, "-s", "8M", "--populate", tree],
                       check=True, timeout=60, stdout=subprocess.DEVNULL)
        image = path.read_bytes()
        table = image[self.sb[INODE_START] * BLOCK:][:BLOCK]
        ino = next(i for i in range(2, BLOCK // 128) if struct.unpack_from("<Q", table, i * 128 + 8)[0] == BLOCK)
        for start, count, reads in ((None, 1, True), (self.sb[7], 1, False), (self.sb[INODE_START], 1, False),
                                    (self.sb[3] - 1, 2, False), (1 << 33, 1, False)):
            node = bytearray(table[ino * 128:][:128])
            if start is not None:
                struct.pack_into("<I", node, 16, count)
                struct.pack_into("<QI", node, 32, start, count)
            fresh, self.fresh = self.fresh, image
            try:
                path.write_bytes(self.sealed(self.sb[INODE_START], ino * 128, bytes(node)))
            finally:
                self.fresh = fresh
            r = subprocess.run([self.tmp / "read", path, "0", "/f"], capture_output=True, text=True, timeout=8)
            with self.subTest(start=start):
                self.assertEqual(f"f: read {BLOCK}\n" in r.stdout, reads, r.stdout + r.stderr)

    def test_a_read_gives_all_it_was_asked_for_or_fails(self):
        """FUSE fills what a short read leaves with zeros, so a bad block in the middle of a request fails all of it."""
        tree, path = self.tmp / "three", self.tmp / "three.img"
        tree.mkdir()
        (tree / "long.txt").write_bytes(b"a" * BLOCK + b"b" * BLOCK + b"c" * 100)
        subprocess.run([self.tmp / "mkfs", "-o", path, "-s", "8M", "--populate", tree],
                       check=True, timeout=60, stdout=subprocess.DEVNULL)
        second = path.read_bytes().index(b"b" * BLOCK)
        for eio, rc, says in ("0+0", 0, 2 * BLOCK + 100), (f"{second}+{BLOCK}", 1, -1):
            with self.subTest(eio=eio):
                r = subprocess.run([self.tmp / "read-stale", path, "0", "long.txt"], capture_output=True, text=True,
                                   timeout=8, env={**os.environ, "NO_DIRECT": "1", "EIO": eio})
                self.assertEqual(r.returncode, rc, r.stderr)
                self.assertIn(f"long.txt: read {says}\n", r.stdout)

    def test_two_faults_at_once_are_said_or_cost_nothing(self):
        """Two reads that go wrong, or one and a block that never reads. A place that gives the same wrong content twice
        in a row is not judged: nothing on the disk tells that from the truth."""
        path, before, image = self.tmp / "image", self.tmp / "before", self.committed()
        path.write_bytes(image)
        before.write_bytes(self.fresh)
        hows = ("eio", "half", "zeros", str(before))
        jobs, first = [], self.sb[JOURNAL_START]
        bad = (0, first, first + 1, first + 2, first + self.sb[JOURNAL_BLOCKS] // 2, first + self.sb[JOURNAL_BLOCKS] // 2 + 1,
               self.sb[TABLE], self.sb[TABLE] + 1, self.sb[INODE_START])
        for number in range(1, 40):
            for block in bad:
                jobs.append({"WRONG": number, "HOW": hows[(number + block) % 4], "EIO": f"{block * BLOCK}+{BLOCK}"})
            for later in range(number + 1, 40, 2):
                jobs.append({"WRONG": number, "HOW": hows[(number + later) % 4], "THEN": later,
                             "THEN_HOW": hows[(number // 4 + later) % 4]})
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            for job, done in [(job, pool.submit(self.judged, path, **job)) for job in jobs]:
                with self.subTest(**job):
                    try:
                        done.result()
                    except AssertionError as wrong:
                        content = {"zeros", str(before)}
                        if not (job.get("THEN") == job["WRONG"] + 1 and {job["HOW"], job["THEN_HOW"]} <= content):
                            raise AssertionError(f"{job}: {wrong}") from wrong
        self.assertEqual(path.read_bytes(), bytes(image))

    def test_a_bad_sector_before_the_partition_is_not_read(self):
        path = self.tmp / "image"
        for start, unit in ((2049, 512), (2051, 1024), (2053, 2048)):
            with self.subTest(start=start, unit=unit):
                path.write_bytes(self.gpt(start) + self.committed())
                r = subprocess.run([self.tmp / "read-stale", path, "1"], capture_output=True, text=True, timeout=8,
                                   env={**os.environ, "SECTOR": str(unit), "DIRECT_EIO": f"{2048 * 512}+512"})
                self.assertEqual((r.returncode, "after.txt" in r.stdout, r.stderr), (0, True, ""))

    def test_a_bad_sector_behind_a_record_takes_nothing_away(self):
        path = self.tmp / "image"
        path.write_bytes(self.committed())
        first = self.sb[JOURNAL_START]
        for block in (0, first, first + self.sb[JOURNAL_BLOCKS] // 2):
            with self.subTest(block=block):
                r = subprocess.run([self.tmp / "read-stale", path, "0"], capture_output=True, text=True, timeout=8,
                                   env={**os.environ, "DIRECT_EIO": f"{block * BLOCK + 512}+512"})
                self.assertEqual((r.returncode, "after.txt" in r.stdout, r.stderr), (0, True, ""))

    def test_a_failed_direct_read_is_not_asked_of_the_cache(self):
        path = self.tmp / "image"
        path.write_bytes(self.committed())
        r = subprocess.run([self.tmp / "read-stale", path, "0"], capture_output=True, text=True, timeout=8,
                           env={**os.environ, "STALE": "0", "DIRECT_EIO": "0+4096"})
        self.assertEqual((r.returncode, "before.txt" in r.stdout, "stale" in r.stderr), (1, False, False))

    def test_no_direct_handle_is_a_failure_unless_there_are_no_direct_reads(self):
        path = self.tmp / "image"
        path.write_bytes(self.committed())
        for error, rc in ((errno.EMFILE, 1), (errno.EINVAL, 0)):
            r = subprocess.run([self.tmp / "read-stale", path, "0"], capture_output=True, text=True, timeout=8,
                               env={**os.environ, "OPEN_ERRNO": str(error)})
            self.assertEqual((r.returncode, "after.txt" in r.stdout), (rc, rc == 0), r.stderr)

    def test_an_image_replaced_while_it_is_opened_is_read_whole_or_not_at_all(self):
        path, other = self.tmp / "image", self.tmp / "other"
        path.write_bytes(self.committed())
        other.write_bytes(self.fresh)
        r = subprocess.run([self.tmp / "read-stale", path, "0"], capture_output=True, text=True, timeout=8,
                           env={**os.environ, "REPLACE": str(other), "IMAGE": str(path)})
        self.assertFalse(other.exists())
        self.assertEqual((r.returncode, "after.txt" in r.stdout), (0, True), r.stderr)

    def placed(self, image):
        """IMAGE with its commit in its place."""
        at = (self.sb[JOURNAL_START] + self.sb[JOURNAL_BLOCKS] // 2 + 1) * BLOCK
        for i in range(struct.unpack_from("<I", image, at + 12)[0]):
            to = struct.unpack_from("<I", image, at + 32 + 8 * i)[0] * BLOCK
            image[to:to + BLOCK] = image[at + (i + 1) * BLOCK:at + (i + 2) * BLOCK]
        return image

    def test_a_damaged_journal_with_no_commit_waiting_is_said(self):
        for spoil in (12, BLOCK + 8, 2 * BLOCK + 900):
            with self.subTest(spoil=spoil):
                image = self.placed(self.committed())
                image[(self.sb[JOURNAL_START] + self.sb[JOURNAL_BLOCKS] // 2) * BLOCK + spoil] ^= 1
                out, err = self.read(image)
                self.assertIn("after.txt", out)
                self.assertIn("no commit waits in it", err)

    def test_a_commit_in_a_damaged_journal_alone_is_not_passed_over(self):
        # the record's count, the descriptor, a block it holds, its superblock
        for spoil in (12, BLOCK + 8, 2 * BLOCK + 900, 4 * BLOCK + 60):
            with self.subTest(spoil=spoil):
                out, err = self.read(self.committed(spoil=spoil), rc=1)
                self.assertNotIn(".txt", out)
                self.assertIn("a commit may be in it alone", err)

    def test_a_number_no_crash_leaves_is_damage(self):
        out, err = self.read(self.committed(seq=3), rc=1)
        self.assertNotIn(".txt", out)
        self.assertIn("a commit may be in it alone", err)

    def test_version_2_is_read(self):
        out, err = self.read(self.version_2())
        self.assertIn("before.txt", out)
        self.assertEqual(err, "")

    def version_2(self, change=()):
        """The fresh image as a volume of version 2, with (offset, bytes) changed."""
        image = bytearray(self.fresh)
        image[:BLOCK] = superblock(image, **{f"_{VERSION}": 2, f"_{TABLE + 1}": 2})
        struct.pack_into("<I", image, 128, crc32c(image[:112]))
        for at, data in change:
            image[at:at + len(data)] = data
        return image

    def test_the_longest_folder_ends(self):
        """2^32 slots less one block, all but the first in a hole: the reader says it cannot be read, and stops there,
        not after a look at each of the 2^28 blocks."""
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
            f.write(struct.pack("<QIQI", self.sb[DATA_START] + shift, 1, 0, blocks - 1))
            f.write(bytes(80 - 32 - 24) + b"\2")
            f.seek((self.sb[DATA_START] + shift) * BLOCK)
            f.write(self.fresh[self.sb[DATA_START] * BLOCK:][:BLOCK])
            f.seek(root + 16)
            f.write(struct.pack("<I", blocks))
            f.truncate(blocks * BLOCK)
        began = resource.getrusage(resource.RUSAGE_CHILDREN).ru_utime
        r = subprocess.run([self.tmp / "read", path, "0"], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertLess(resource.getrusage(resource.RUSAGE_CHILDREN).ru_utime - began, 0.2)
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
        image = self.placed(self.committed())
        image[(self.sb[JOURNAL_START] + self.sb[JOURNAL_BLOCKS] // 2) * BLOCK + 12] ^= 1
        image[:BLOCK] = superblock(image, _16=1, _26=self.sb[26] ^ 1)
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
                self.assertRegex(err, "could not be read|root folder cannot be read")
        # an extent that starts just below 2^64 and would come round to the listing
        node = bytearray(self.fresh[inodes * BLOCK + root:inodes * BLOCK + root + 44])
        struct.pack_into("<Q", node, 8, (listing + 2) * BLOCK)
        struct.pack_into("<I", node, 16, listing + 2)
        struct.pack_into("<QI", node, 32, (1 << 64) - 1, listing + 2)
        out, err = self.read(self.sealed(inodes, root, bytes(node)), rc=1)
        self.assertIn("root folder cannot be read", err)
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

    def test_mkfs_makes_no_two_names_one(self):
        """Names IXFS cannot hold or tell apart: no image is made, and the one that was there stays."""
        for n, names in enumerate((("n" * 252,), ("n" * 251 + "a", "n" * 251 + "b"), ("Readme", "README"))):
            with self.subTest(names=[name[-8:] for name in names]):
                tree, path = self.tmp / f"names{n}", self.tmp / f"names{n}.img"
                tree.mkdir()
                for name in names:
                    (tree / name).write_bytes(b"x")
                path.write_bytes(b"as it was")
                r = subprocess.run([self.tmp / "mkfs", "-o", path, "-s", "8M", "--populate", tree],
                                   capture_output=True, text=True, timeout=60)
                self.assertEqual(r.returncode, 1, r.stdout)
                self.assertRegex(r.stderr, "longer than the 251 bytes|are one name")
                self.assertEqual(path.read_bytes(), b"as it was")

    def test_mkfs_takes_no_offset_it_misreads(self):
        path = self.tmp / "disk"
        for offset in ("0x100000", "", "K", "1Q", "1MB", " 1M", "-1", "+1", "18446744073709551616", "17179869184G"):
            with self.subTest(offset=offset):
                path.write_bytes(b"d" * (9 << 20))
                r = self.mkfs("-o", path, "-s", "8M", "--offset", offset)
                self.assertEqual(r.returncode, 1, r.stdout)
                self.assertIn("not a number of bytes", r.stderr)
                self.assertEqual(path.read_bytes(), b"d" * (9 << 20), "the image was written over")
        r = self.mkfs("-o", path, "-s", "0x800000")
        self.assertEqual((r.returncode, path.stat().st_size), (1, 9 << 20))
        # an offset of nothing is still a place in the image
        r = self.mkfs("-o", path, "-s", "8M", "--offset", "0")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(path.read_bytes()[8 << 20:], b"d" * (1 << 20))

    @unittest.skipUnless(shutil.which("pkg-config") and
                         subprocess.run(["pkg-config", "--exists", "fuse3"], timeout=20).returncode == 0,
                         "needs libfuse3-dev")
    def test_the_mount_builds(self):
        subprocess.run(["make", "-s", "-C", ROOT / "tools/ixfs-mount", f"OUTDIR={self.tmp}/host",
                        "CFLAGS=-O2 -Wall -Wextra -Werror -std=c11 -D_FILE_OFFSET_BITS=64"], check=True, timeout=120)
        self.assertTrue((self.tmp / "host/ixfs-mount").exists())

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
