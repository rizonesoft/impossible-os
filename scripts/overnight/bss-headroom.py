#!/usr/bin/env python3
"""Kernel image placement gate and headroom sensor.

WHAT IT CHECKS. The kernel links in the -2 GiB window and loads physically at
`MM_KERNEL_PHYS_BASE` (include/kernel/mm/memmap_boot.h; the higher-half relocation).
The loader copies each PT_LOAD to its p_paddr and maps it at p_paddr +
`MM_KERNEL_VIRT_BASE`, refusing an image that breaks that offset, and it loads
only into Conventional memory. So a built image is good when:

  * every PT_LOAD keeps p_vaddr - p_paddr == MM_KERNEL_VIRT_BASE, and the
    lowest p_paddr is MM_KERNEL_PHYS_BASE (the linker script and the header
    agree; a linker script cannot include the header);
  * no PT_LOAD's physical interval overlaps a reserved range: the low 1 MiB,
    the user page-table window (user processes still identity-map it and exec
    writes there, todo/answers.md Q3), or OVMF's MEMFD, which is ACPI NVS or
    BootServicesData while the loader runs (todo/answers.md Q125);
  * the image ends inside the 2 GiB kernel window (-mcmodel=kernel).

HISTORY. Until the relocation the image linked at 1 MiB and ended a few KiB
below the user base, and this sensor reported per-section growth budgets in
bytes, because the margin was one page (sections were parked at link time at
least five times). The relocation removed that ceiling: the binding limit is
now the 2 GiB window, which section 7 of the relocation roadmap budgets.

Two readings, never mixed: the linked ELF's program headers when readable
(exact), otherwise `build/kernel.map`'s `__kernel_phys_start` /
`__kernel_phys_end` / `__kernel_start` symbols (one interval, the whole image).
Neither available is "unknown" for the advisory and a refusal for the gate.

  python3 scripts/overnight/bss-headroom.py            # JSON verdict (advisory)
  python3 scripts/overnight/bss-headroom.py --gate     # the build's refusal
  python3 scripts/overnight/bss-headroom.py --selftest
"""
import json
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

PAGE = 4096
TWO_MIB = 0x200000
# The kernel window -mcmodel=kernel can address: [MM_KERNEL_VIRT_BASE, 2^64).
WINDOW_BYTES = 0x80000000
# The window's last page is KPTI's trampoline (KPTI_TRAMPOLINE_VA, kpti.h), so
# the image ends a page short of it (MM_KERNEL_IMAGE_LOAD_SIZE, memmap_boot.h).
LOAD_CEILING = WINDOW_BYTES - PAGE
# Below one page of room any addition to the image fails the link.
TIGHT_BYTES = 4096

# OVMF's MEMFD (edk2 2025.11): SEC page tables at 0x800000, PEI FV, DXE FV to
# about 0x1600000. The loader refuses a PT_LOAD into it (todo/answers.md Q125).
FW_MEMFD = (0x800000, 0x1600000)
LOW_1MIB = (0x0, 0x100000)

_READELF_CANDIDATES = ("llvm-readelf-19", "llvm-readelf", "readelf")
# One deadline for every readelf attempt together, so a stalled tool cannot
# restart the wait for the next one.
READELF_DEADLINE_S = 10.0


def _define(text: str, name: str) -> int | None:
    m = re.search(rf"^#define\s+{name}\s+(0[xX][0-9A-Fa-f]+)U?L*L?\b", text, re.MULTILINE)
    return int(m.group(1), 16) if m else None


def layout(root: Path) -> dict | None:
    """MM_KERNEL_VIRT_BASE and MM_KERNEL_PHYS_BASE from memmap_boot.h."""
    try:
        text = (root / "include" / "kernel" / "mm" / "memmap_boot.h").read_text(
            encoding="utf-8", errors="replace")
    except Exception:
        return None   # fail-direction: no layout, the gate refuses and the advisory is unknown
    virt = _define(text, "MM_KERNEL_VIRT_BASE")
    phys = _define(text, "MM_KERNEL_PHYS_BASE")
    if virt is None or phys is None:
        return None
    return {"virt": virt, "phys": phys}


def _user_base(root: Path) -> int | None:
    """USER_BASE from user/user.ld: the first location-counter assignment, a
    plain hex or decimal literal only (anything else is None, and the gate then
    refuses rather than skip the check)."""
    try:
        text = (root / "user" / "user.ld").read_text(encoding="utf-8", errors="replace")
    except Exception:
        return None
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    m = re.search(r"^\s*\.\s*=\s*([^;]+?)\s*;", text, re.MULTILINE)
    if not m:
        return None
    v = m.group(1)
    if re.fullmatch(r"0[xX][0-9A-Fa-f]+", v):
        return int(v, 16)
    if re.fullmatch(r"[0-9]+", v):
        return int(v, 10)
    return None


def reserved(user_base: int) -> list[tuple[int, int, str]]:
    """Physical ranges no PT_LOAD may touch."""
    win = user_base & ~(TWO_MIB - 1)
    return [
        (LOW_1MIB[0], LOW_1MIB[1], "the low 1 MiB (page tables, boot_info, AP envelope)"),
        (win, win + TWO_MIB, "the user page-table window"),
        (FW_MEMFD[0], FW_MEMFD[1], "OVMF's MEMFD (ACPI NVS or BootServicesData at load)"),
    ]


# One `readelf -l -W` LOAD row: Offset VirtAddr PhysAddr FileSiz MemSiz Flg Align.
_LOAD_ROW = re.compile(
    r"^\s*LOAD\s+0x[0-9A-Fa-f]+\s+0x([0-9A-Fa-f]+)\s+0x([0-9A-Fa-f]+)\s+"
    r"0x([0-9A-Fa-f]+)\s+0x([0-9A-Fa-f]+)\s+([RWE ]+?)\s+0x[0-9A-Fa-f]+\s*$")


# `readelf -l -W`'s total: every program header, LOAD or not.
_PHDR_COUNT = re.compile(r"There are (\d+) program headers?")
_MAX_PHDRS = re.compile(r"^\s*#\s*define\s+ELF_MAX_PHDRS\s+(\d+)\s*$", re.MULTILINE)


def phdr_count(readelf_text: str) -> int | None:
    """The image's total program-header count; None when readelf did not say."""
    m = _PHDR_COUNT.search(readelf_text)
    return int(m.group(1)) if m else None


def _max_phdrs(root: Path) -> int | None:
    """The loader's own limit (load_kernel refuses e_phnum above it)."""
    try:
        m = _MAX_PHDRS.search((root / "src" / "boot" / "uefi" / "bootx64.c").read_text())
    except OSError:
        return None
    return int(m.group(1)) if m else None


def parse_loads(readelf_text: str) -> list[dict]:
    """PT_LOAD segments, as {vaddr, paddr, memsz, flags}, in program-header
    order: the loader reads them in that order, so an out-of-order table is a
    finding, not something to sort away."""
    out = []
    for line in readelf_text.splitlines():
        m = _LOAD_ROW.match(line)
        if not m:
            continue
        v, p, fsz, mem, flg = m.groups()
        if int(mem, 16) == 0 and int(fsz, 16) == 0:
            continue   # an empty segment loads nothing
        out.append({"vaddr": int(v, 16), "paddr": int(p, 16), "memsz": int(mem, 16),
                    "filesz": int(fsz, 16), "flags": flg.replace(" ", "")})
    return out


def _readelf_text(root: Path) -> str | None:
    exe = root / "build" / "kernel.exe"
    if not exe.is_file():
        return None
    deadline = time.monotonic() + READELF_DEADLINE_S
    for tool in _READELF_CANDIDATES:
        if shutil.which(tool) is None:
            continue
        left = deadline - time.monotonic()
        if left <= 0:
            break   # fail-direction: no headers, so the map fallback answers
        try:
            r = subprocess.run([tool, "-l", "-W", str(exe)], capture_output=True,
                               text=True, timeout=left)  # deadline: READELF_DEADLINE_S, shared
        except Exception:
            continue
        if r.returncode == 0 and r.stdout:
            return r.stdout
    return None


def _map_loads(root: Path) -> list[dict] | None:
    """The whole image as one interval, from build/kernel.map's symbols."""
    try:
        text = (root / "build" / "kernel.map").read_text(encoding="utf-8", errors="replace")
    except Exception:
        return None   # fail-direction: no map, no reading
    sym = {}
    for line in text.splitlines():
        m = re.match(r"^([0-9A-Fa-f]+)\s+\S\s+(__kernel_phys_start|__kernel_phys_end|__kernel_start)$",
                     line.strip())
        if m:
            sym[m.group(2)] = int(m.group(1), 16)
    if len(sym) != 3 or sym["__kernel_phys_end"] <= sym["__kernel_phys_start"]:
        return None
    return [{"vaddr": sym["__kernel_start"], "paddr": sym["__kernel_phys_start"],
             "memsz": sym["__kernel_phys_end"] - sym["__kernel_phys_start"], "flags": "?"}]


def check(loads: list[dict], lay: dict, user_base: int) -> list[str]:
    """Every reason the image cannot be loaded; empty when it can. The same
    rules load_kernel applies: page aligned, W^X, each segment starting on the
    page right after the one before, inside the window short of the
    trampoline page."""
    bad = []
    prev_end = None
    for s in loads:
        if s.get("filesz", 0) > s["memsz"]:
            bad.append(f"segment at paddr {s['paddr']:#x} has more file data ({s['filesz']:#x}) than "
                       f"memory ({s['memsz']:#x}); the loader refuses it")
        if s["paddr"] % PAGE:
            bad.append(f"segment at paddr {s['paddr']:#x} is not page aligned; the loader refuses it")
        if "W" in s["flags"] and "E" in s["flags"]:
            bad.append(f"segment at paddr {s['paddr']:#x} is writable and executable; the loader refuses it")
        if prev_end is not None and s["paddr"] != (prev_end + PAGE - 1) & ~(PAGE - 1):
            bad.append(f"segment at paddr {s['paddr']:#x} does not start on the page after the one "
                       f"before (ends {prev_end:#x}); the loader refuses a gap or a reordering")
        prev_end = s["paddr"] + s["memsz"]
        if s["vaddr"] - s["paddr"] != lay["virt"]:
            bad.append(f"segment at paddr {s['paddr']:#x} is linked at {s['vaddr']:#x}, "
                       f"not paddr + MM_KERNEL_VIRT_BASE ({lay['virt']:#x}); the loader refuses it")
        lo, hi = s["paddr"], s["paddr"] + s["memsz"]
        for rlo, rhi, name in reserved(user_base):
            if lo < rhi and hi > rlo:
                bad.append(f"segment [{lo:#x}, {hi:#x}) overlaps {name} [{rlo:#x}, {rhi:#x})")
    if loads and loads[0]["paddr"] != lay["phys"]:
        bad.append(f"image loads at {loads[0]['paddr']:#x}, not MM_KERNEL_PHYS_BASE "
                   f"{lay['phys']:#x}: src/boot/linker.ld and memmap_boot.h disagree")
    end = max((s["paddr"] + s["memsz"] for s in loads), default=0)
    if end > LOAD_CEILING:
        bad.append(f"image ends at physical {end:#x}, past {LOAD_CEILING:#x}: the 2 GiB kernel "
                   f"window less the KPTI trampoline page")
    return bad


def _reading(root: Path, readelf_text: str | None):
    """(loads, how, total program headers): the count only for program headers."""
    if readelf_text is None:
        readelf_text = _readelf_text(root)
    loads = parse_loads(readelf_text) if readelf_text else []
    if loads:
        return loads, "program-headers", phdr_count(readelf_text)
    loads = _map_loads(root)
    return (loads, "map", None) if loads else (None, None, None)


def gate(root: Path, readelf_text: str | None = None) -> tuple[int, list[str]]:
    """The build's refusal (scripts/build.sh). 0 = the image can be loaded."""
    lay = layout(root)
    if lay is None:
        return 1, [" x Kernel image: memmap_boot.h has no MM_KERNEL_VIRT_BASE / "
                   "MM_KERNEL_PHYS_BASE; the placement cannot be checked"]
    ub = _user_base(root)
    if ub is None:
        return 1, [" x Kernel image: user/user.ld has no plain hex or decimal load address; "
                   "the user window cannot be checked"]
    loads, how, nphdr = _reading(root, readelf_text)
    if not loads:
        return 1, [" x Kernel image: neither build/kernel.exe's program headers nor "
                   "build/kernel.map's __kernel_phys_* symbols can be read"]
    if how != "program-headers":
        return 1, [" x Kernel image: build/kernel.exe's program headers cannot be read; the "
                   "symbol map bounds the image but not its segments, so the placement is unproven"]
    limit = _max_phdrs(root)
    if limit is None or nphdr is None:
        return 1, [" x Kernel image: the program-header count or the loader's ELF_MAX_PHDRS "
                   "cannot be read, so the table size is unproven"]
    bad = check(loads, lay, ub)
    if nphdr > limit:
        bad.append(f"{nphdr} program headers, more than the loader's ELF_MAX_PHDRS ({limit})")
    if bad:
        return 1, [" x Kernel image: " + b for b in bad]
    lo = loads[0]["paddr"]
    hi = max(s["paddr"] + s["memsz"] for s in loads)
    return 0, [f" ok Kernel image: physical [{lo:#x}, {hi:#x}) clear of the reserved ranges, "
               f"linked at paddr + {lay['virt']:#x} ({how})"]


def headroom(root: Path, readelf_text: str | None = None) -> dict:
    """Advisory: room left in the 2 GiB kernel window, and whether the build
    will refuse the image. Read from ONE artifact (see the module docstring)."""
    lay = layout(root)
    ub = _user_base(root)
    if lay is None or ub is None:
        return {"ok": True, "known": False, "reason": "no kernel layout or no USER_BASE yet"}
    loads, how, nphdr = _reading(root, readelf_text)
    if not loads:
        # A clean tree is not a finding: the sensor is advisory.
        return {"ok": True, "known": False,
                "reason": "no build/kernel.exe program headers and no usable build/kernel.map"}
    bad = check(loads, lay, ub)
    end = max(s["paddr"] + s["memsz"] for s in loads)
    room = LOAD_CEILING - end
    h = {"ok": True, "known": True, "precision": how,
         "phys_start": hex(loads[0]["paddr"]), "phys_end": hex(end),
         "ceiling": hex(LOAD_CEILING), "headroom_bytes": room, "tightest": "the image",
         "collided": bool(bad), "problems": bad, "tight": (not bad) and room < TIGHT_BYTES}
    h["remedy"] = ("Fix the placement: " + "; ".join(bad)) if bad else \
        "Cut kernel static data; the image is near the end of the 2 GiB kernel window."
    if bad:
        h["advice"] = "COLLIDED -- the build will refuse. " + h["remedy"]
    elif h["tight"]:
        h["advice"] = f"TIGHT -- {room} bytes before the image leaves the kernel window"
    else:
        h["advice"] = f"OK -- {room // (1 << 20)} MiB of the kernel window left"
    return h


# `llvm-readelf-19 -l -W build/kernel.exe` at the relocation (the higher-half relocation).
_CANNED = """\
There are 3 program headers, starting at offset 64

Program Headers:
  Type           Offset   VirtAddr           PhysAddr           FileSiz  MemSiz   Flg Align
  LOAD           0x001000 0xffffffff82000000 0x0000000002000000 0x3c6111 0x3c6111 R E 0x1000
  LOAD           0x3c8000 0xffffffff823c7000 0x00000000023c7000 0x1a0990 0x1a0990 R   0x1000
  LOAD           0x569000 0xffffffff82568000 0x0000000002568000 0x001074 0x195684 RW  0x1000
"""


def _canned(virt: int, phys: int, sizes=(0x3c6111, 0x1a0990, 0x195684)) -> str:
    rows, p = [], phys
    for size, flg in zip(sizes, ("R E", "R  ", "RW ")):
        rows.append(f"  LOAD           0x001000 0x{p + virt:016x} 0x{p:016x} 0x{size:06x} "
                    f"0x{size:06x} {flg} 0x1000")
        p = (p + size + PAGE - 1) & ~(PAGE - 1)
    return (f"There are {len(rows)} program headers, starting at offset 64\n\n"
            "Program Headers:\n" + "\n".join(rows) + "\n")


def _selftest() -> int:
    import tempfile
    fails = []

    def ok(name, cond):
        print(("OK   " if cond else "FAIL ") + name)
        if not cond:
            fails.append(name)

    virt = 0xffffffff80000000
    loads = parse_loads(_CANNED)
    ok("parse: three PT_LOAD rows in physical order",
       [s["paddr"] for s in loads] == [0x2000000, 0x23c7000, 0x2568000]
       and [s["flags"] for s in loads] == ["RE", "R", "RW"])

    with tempfile.TemporaryDirectory() as d:
        r = Path(d)
        (r / "user").mkdir()
        (r / "build").mkdir()
        (r / "include" / "kernel" / "mm").mkdir(parents=True)
        hdr = r / "include" / "kernel" / "mm" / "memmap_boot.h"
        hdr.write_text("#define MM_KERNEL_VIRT_BASE   0xffffffff80000000ULL\n"
                       "#define MM_KERNEL_PHYS_BASE   0x0000000002000000ULL   /* 32 MiB */\n")
        (r / "user" / "user.ld").write_text("SECTIONS {\n  . = 0x800000;\n}\n")
        (r / "src" / "boot" / "uefi").mkdir(parents=True)
        (r / "src" / "boot" / "uefi" / "bootx64.c").write_text("#define ELF_MAX_PHDRS 64\n")
        ok("layout: both constants read from the header",
           layout(r) == {"virt": virt, "phys": 0x2000000})

        rc, lines = gate(r, _CANNED)
        ok("gate: an image wholly above the window and the MEMFD passes", rc == 0)
        h = headroom(r, _CANNED)
        ok("advisory: the same image is known, not collided, not tight",
           h["known"] and not h["collided"] and not h["tight"]
           and h["precision"] == "program-headers"
           and h["headroom_bytes"] == LOAD_CEILING - (0x2568000 + 0x195684))

        # An image straddling the user window is refused by both interfaces.
        hdr.write_text("#define MM_KERNEL_VIRT_BASE   0xffffffff80000000ULL\n"
                       "#define MM_KERNEL_PHYS_BASE   0x0000000000700000ULL\n")
        straddle = _canned(virt, 0x700000)
        rc, lines = gate(r, straddle)
        ok("gate: an image straddling the user window is refused, the window named",
           rc == 1 and any("user page-table window" in x for x in lines))
        h = headroom(r, straddle)
        ok("advisory: the same image is collided", h["known"] and h["collided"])

        # Above the window but inside OVMF's MEMFD (0xA00000, Q3's first choice).
        hdr.write_text("#define MM_KERNEL_VIRT_BASE   0xffffffff80000000ULL\n"
                       "#define MM_KERNEL_PHYS_BASE   0x0000000000A00000ULL\n")
        rc, lines = gate(r, _canned(virt, 0xA00000))
        ok("gate: 0xA00000 clears the window but lands in the MEMFD and is refused",
           rc == 1 and any("MEMFD" in x for x in lines)
           and not any("user page-table window" in x for x in lines))
        hdr.write_text("#define MM_KERNEL_VIRT_BASE   0xffffffff80000000ULL\n"
                       "#define MM_KERNEL_PHYS_BASE   0x0000000002000000ULL\n")

        # The linker script and the header disagree about the base.
        rc, lines = gate(r, _canned(virt, 0x2200000))
        ok("gate: an LMA other than MM_KERNEL_PHYS_BASE is refused",
           rc == 1 and any("disagree" in x for x in lines))
        # A segment that breaks the fixed VMA-LMA offset.
        broken = _CANNED.replace("0xffffffff823c7000", "0xffffffff823c8000")
        rc, lines = gate(r, broken)
        ok("gate: a segment off the fixed offset is refused",
           rc == 1 and any("not paddr + MM_KERNEL_VIRT_BASE" in x for x in lines))
        # The low-linked image of before the relocation.
        rc, lines = gate(r, _canned(0, 0x100000))
        ok("gate: the old 1 MiB identity-linked image is refused",
           rc == 1 and any("linked at" in x for x in lines))

        # ---- map fallback: physical bounds from the symbols ----
        mp = r / "build" / "kernel.map"
        mp.write_text("0000000002000000 T __kernel_phys_start\n"
                      "00000000026fe000 B __kernel_phys_end\n"
                      "ffffffff82000000 T __kernel_start\n")
        rc, lines = gate(r, "")
        ok("map fallback: the gate refuses without program headers", rc == 1 and "unproven" in lines[0])
        h = headroom(r, "")
        ok("map fallback: the advisory is known and marked as the map reading",
           h["known"] and h["precision"] == "map" and not h["collided"])
        mp.write_text("0000000000700000 T __kernel_phys_start\n"
                      "0000000000dfe000 B __kernel_phys_end\n"
                      "ffffffff80700000 T __kernel_start\n")
        hdr.write_text("#define MM_KERNEL_VIRT_BASE   0xffffffff80000000ULL\n"
                       "#define MM_KERNEL_PHYS_BASE   0x0000000000700000ULL\n")
        ok("map fallback: and is collided for the advisory", headroom(r, "")["collided"])
        hdr.write_text("#define MM_KERNEL_VIRT_BASE   0xffffffff80000000ULL\n"
                       "#define MM_KERNEL_PHYS_BASE   0x0000000002000000ULL\n")
        mp.write_text("00000000007fe000 B __kernel_end\n")
        ok("map fallback: a map without the physical symbols is unknown, and the gate refuses",
           not headroom(r, "")["known"] and gate(r, "")[0] == 1)
        mp.unlink()
        ok("missing artifacts: advisory, not a finding", not headroom(r, "")["known"])
        ok("missing artifacts: the gate refuses", gate(r, "")[0] == 1)

        # The loader's segment rules, each refused by the gate as by load_kernel.
        def _rows(rows):
            return f"There are {len(rows)} program headers, starting at offset 64\n\nProgram Headers:\n" + "".join(
                f"  LOAD           0x001000 0x{p + virt:016x} 0x{p:016x} 0x{m:06x} 0x{m:06x} {f} 0x1000\n"
                for p, m, f in rows)
        gap = _rows([(0x2000000, 0x1000, "R E"), (0x2002000, 0x1000, "R  ")])
        ok("gate: a whole page between two segments is refused",
           gate(r, gap)[0] == 1 and any("page after" in x for x in gate(r, gap)[1]))
        odd = _rows([(0x2000000, 0x1000, "R E"), (0x2001800, 0x1000, "R  ")])
        ok("gate: an unaligned segment is refused",
           any("not page aligned" in x for x in gate(r, odd)[1]))
        wx = _rows([(0x2000000, 0x1000, "RWE")])
        ok("gate: a writable executable segment is refused",
           any("writable and executable" in x for x in gate(r, wx)[1]))
        order = _rows([(0x2001000, 0x1000, "R  "), (0x2000000, 0x1000, "R E")])
        ok("gate: segments out of physical order are refused", gate(r, order)[0] == 1)
        top = _rows([(0x2000000, LOAD_CEILING - 0x2000000, "R E")])
        ok("gate: an image ending at the trampoline page passes", gate(r, top)[0] == 0)
        over = _rows([(0x2000000, LOAD_CEILING - 0x2000000 + 1, "R E")])
        ok("gate: an image reaching into the trampoline page is refused",
           any("trampoline" in x for x in gate(r, over)[1]))

        more = _CANNED.replace("0x001000 0xffffffff82000000 0x0000000002000000 0x3c6111 0x3c6111",
                               "0x001000 0xffffffff82000000 0x0000000002000000 0x3c6112 0x3c6111")
        ok("gate: file data past the memory size is refused",
           any("more file data" in x for x in gate(r, more)[1]))
        nomem = _rows([(0x2000000, 0x1000, "R E")]).replace("0x001000 0x001000 R E", "0x001000 0x000000 R E")
        ok("gate: file data in a segment with no memory is refused, not skipped",
           any("more file data" in x for x in gate(r, nomem)[1]))

        # The loader's table limit counts every header, LOAD or not.
        n64 = _rows([(0x2000000 + k * 0x1000, 0x1000, "R  ") for k in range(64)])
        ok("gate: 64 program headers pass", gate(r, n64)[0] == 0)
        n65 = _rows([(0x2000000 + k * 0x1000, 0x1000, "R  ") for k in range(65)])
        ok("gate: 65 program headers are refused",
           any("ELF_MAX_PHDRS (64)" in x for x in gate(r, n65)[1]))
        note = n64.replace("There are 64 program headers", "There are 65 program headers")
        ok("gate: a non-LOAD header taking the total past 64 is refused",
           any("ELF_MAX_PHDRS" in x for x in gate(r, note)[1]))
        nocount = n64.split("\n", 2)[2]
        ok("gate: no program-header count refuses", "unproven" in gate(r, nocount)[1][0])

        # Unreadable inputs refuse rather than skip.
        (r / "user" / "user.ld").write_text("SECTIONS {\n  . = BASE + 0x1000;\n}\n")
        ok("gate: an unreadable user base refuses", gate(r, _CANNED)[0] == 1)
        (r / "user" / "user.ld").write_text("SECTIONS {\n  . = 0x800000;\n}\n")
        hdr.write_text("/* nothing */\n")
        ok("gate: a header without the layout refuses", gate(r, _CANNED)[0] == 1)

        # readelf attempts share one deadline.
        (r / "build" / "kernel.exe").write_bytes(b"\x7fELF")
        clock = [1000.0]
        seen = []

        def fake_run(cmd, **kw):
            seen.append(kw["timeout"])
            clock[0] += kw["timeout"]
            raise subprocess.TimeoutExpired(cmd, kw["timeout"])
        saved = (subprocess.run, time.monotonic, shutil.which)
        subprocess.run, time.monotonic = fake_run, (lambda: clock[0])
        shutil.which = lambda t: "/bin/" + t
        try:
            out = _readelf_text(r)
        finally:
            subprocess.run, time.monotonic, shutil.which = saved
        ok("readelf: one shared deadline, no restarted wait",
           out is None and len(seen) == 1 and abs(seen[0] - READELF_DEADLINE_S) < 1e-9)

    print("bss-headroom selftest " + ("OK" if not fails else f"FAILED: {fails}"))
    return 1 if fails else 0


def main(argv) -> int:
    if "--selftest" in argv:
        return _selftest()
    root = Path(__file__).resolve().parents[2]
    if "--gate" in argv:
        rc, lines = gate(root)
        print("\n".join(lines))
        return rc
    print(json.dumps(headroom(root), indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
