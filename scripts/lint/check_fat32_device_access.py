#!/usr/bin/env python3
"""Check 48: the FAT32 driver reaches the device only through its proved, cached paths.

FAT has no checksum, and the driver keeps sectors in a cache that may hold bytes the
disk does not have yet. A read that trusts one device read, or a write that leaves the
cache's copy alone, therefore corrupts a volume quietly: four review passes in a row
found one more repair step that went around the cache. So a device call, or a call of
the helpers that sit right on the device, is allowed only in the functions named here,
each of which was read for this. Everything else uses fat32_read_sector or
fat32_read_dir_sectors (two reads agree, cached bytes win) and fat32_write_sector or
fat32_write_sectors_multi (the cache takes the new bytes). A file's own data may be
read once (fat32_read_sectors_multi).

A new direct call fails the check. Use the paths above; add a function here only when
it must see the disk and not the cache, and say why beside it. The formatter
(fat32_format.c) writes a device that is not mounted and is not judged.

Usage: check_fat32_device_access.py [--selftest] [--staged] [ROOT]
Exit 0 clean, 1 findings (file:line: text), 2 selftest failure, 3 scan failed.
"""

import re
import subprocess
import sys
from pathlib import Path

DRIVER = "src/kernel/fs/fat32"
UNMOUNTED = {"fat32_format.c"}
CALL_RE = re.compile(
    r"\b(blkdev_read|blkdev_write|dev_write|fat32_dev_write|fat32_read_proved|fat32_read_sectors_multi)\s*\(")
FUNCTION_RE = re.compile(r"^[A-Za-z_][\w \t*]*?\b(\w+)\s*\(", re.M)

ALLOWED = {
    "fat32_core.c": {
        # the paths themselves
        "read_proved_part", "dev_write", "fat32_dev_write", "fat32_read_sector",
        "fat32_read_dir_sectors", "fat32_read_sectors_multi", "fat32_write_sectors_multi",
        # the cache writing its own bytes, and asking what the disk has after a failure
        "scache_evict", "scache_write_back", "scache_flush_watch", "scache_invalidate",
        "scache_after_failure", "scache_entries_still_owed", "scache_long_name_owed",
        # a sector that is not in the cache, by two reads that agree
        "fat32_fat_entry_snap",
        # the marker's sector, written before anything else is
        "fat32_set_dirty_marker",
        # compares the two copies as the disk has them, after a flush
        "fat32_compare_repair_fats",
    },
    "fat32_dir.c": {"dir_name_owed"},       # what the disk has of a name
    "fat32_ops.c": {                        # a file's own data
        "fat32_file_read_held", "fat32_file_write_vfs", "fat32_vfs_create", "fat32_zero_span",
    },
}

# These only look at the disk: any other direct call in them is a finding too.
PROVED_READ_ONLY = {"fat32_compare_repair_fats", "fat32_fat_entry_snap", "scache_entries_still_owed",
                    "scache_long_name_owed", "dir_name_owed"}


def strip_comments(text: str) -> str:
    """Blank out comments, keeping newlines so line numbers survive."""
    text = re.sub(r"/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m.group(0)), text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def findings(name: str, text: str) -> list[str]:
    base = name.rsplit("/", 1)[-1]
    if base in UNMOUNTED:
        return []
    clean = strip_comments(text)
    heads = [(m.start(), m.group(1)) for m in FUNCTION_RE.finditer(clean)]
    out = []
    for call in CALL_RE.finditer(clean):
        if clean[clean.rfind("\n", 0, call.start()) + 1:call.start() + 1][:1].strip():
            continue                        # column 0: a declaration or the definition itself
        owner = next((fn for at, fn in reversed(heads) if at < call.start()), "")
        if (owner not in ALLOWED.get(base, set())
                or (owner in PROVED_READ_ONLY and call.group(1) != "fat32_read_proved")):
            line = clean.count("\n", 0, call.start()) + 1
            out.append(f"{name}:{line}: {owner or '(no function)'} calls {call.group(1)}")
    return out


def sources(root: Path, staged: bool) -> list[tuple[str, str]]:
    if not staged:
        files = sorted((root / DRIVER).glob("*.c"))
        found = [(str(p.relative_to(root)), p.read_text(encoding="utf-8", errors="replace")) for p in files]
    else:
        r = subprocess.run(["git", "-C", str(root), "ls-files", "--", DRIVER],
                           capture_output=True, text=True, timeout=60, check=True)
        found = [(p, subprocess.run(["git", "-C", str(root), "show", f":{p}"], capture_output=True, text=True,
                                    timeout=60, check=True).stdout)
                 for p in r.stdout.splitlines() if p.endswith(".c")]
    if not found:
        raise OSError(f"no source under {DRIVER}")
    return found


def selftest() -> int:
    body = "static int {fn}(struct fat32_volume *vol,\n        uint32_t s)\n{{\n    return {call};\n}}\n"
    bad = [("fat32_fsck.c", "fat32_fsck", c) for c in (
        "blkdev_read(vol->dev, s, 1, b)", "blkdev_write(vol->dev, s, 1, b)", "fat32_dev_write(vol, s, 1, b)",
        "fat32_read_proved(vol, s, 1, b)", "fat32_read_sectors_multi(vol, s, 1, b)")]
    # the write that left the cache's copy of the second FAT behind (2026-12-24)
    bad += [("fat32_core.c", "fat32_compare_repair_fats", "fat32_dev_write(vol, s, 1, b)")]
    bad += [("fat32_core.c", "fat32_new_repair", "fat32_dev_write(vol, s, 1, b)"),
            ("fat32_new.c", "fat32_read_sector", "blkdev_read(vol->dev, s, 1, b)")]
    good = [("fat32_fsck.c", "fat32_fsck", "fat32_read_dir_sectors(vol, s, 1, b)"),
            ("fat32_fsck.c", "fat32_fsck", "fat32_write_sectors_multi(vol, s, 1, b)"),
            ("fat32_fsck.c", "fat32_fsck", "0 /* blkdev_read(vol->dev, s, 1, b) */"),
            ("fat32_core.c", "read_proved_part", "blkdev_read(vol->dev, s, 1, b)"),
            ("fat32_format.c", "fat32_format", "blkdev_write(dev, s, 1, b)")]
    fails = [f"missed: {c}" for c in bad if len(findings(c[0], body.format(fn=c[1], call=c[2]))) != 1]
    fails += [f"false hit: {c}" for c in good if findings(c[0], body.format(fn=c[1], call=c[2]))]
    for f in fails:
        print("selftest: " + f)
    return 2 if fails else 0


def main(argv: list[str]) -> int:
    if "--selftest" in argv:
        return selftest()
    rest = [a for a in argv if not a.startswith("--")]
    root = Path(rest[0] if rest else ".").resolve()
    try:
        hits = [h for name, text in sources(root, "--staged" in argv) for h in findings(name, text)]
    except (OSError, subprocess.SubprocessError, ValueError) as e:
        print(f"check_fat32_device_access: scan failed: {e}")
        return 3
    for h in hits:
        print(h)
    return 1 if hits else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
