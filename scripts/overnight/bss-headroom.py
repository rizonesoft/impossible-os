#!/usr/bin/env python3
"""Kernel image-to-USER_BASE headroom sensor.

WHY THIS EXISTS. `scripts/build.sh` already refuses a build whose kernel image
end has crossed `USER_BASE` ("BSS COLLISION"), but it can only say so AFTER a
full compile -- which is after the design review, the implementation and the
tests are already spent. `01-boot-platform/TODO-13` section 28 was reverted
whole for exactly this, and `02-kernel-core/TODO-33` section 7 lists re-run
items for TODO-22 sections 23/24/25 and TODO-23 sections 1-16 parked the same
way, so the cost has been paid at least five times.

The overshoot is CASCADING, not proportional -- `.text`, `.rodata`, `.data` and
`.bss` each `ALIGN(4K)` and chain -- so a section either fits with room to
spare or overshoots by a whole page, and no amount of care during
implementation predicts it. Measured at `d43b73d2b`: 347 bytes of headroom,
and 859 bytes of `.rodata` growth was enough to trip it.

WHAT THE NUMBER MEANS (v18 close-out, 2026-09-03). The first version reported
`USER_BASE - __kernel_end`, and `__kernel_end` is the linker's PAGE-ROUNDED end
of `.bss`, so the figure hid up to 4,095 bytes of already-spent space and said
"4096 bytes, not tight" on a tree where 79 bytes of `.text` growth would fail
the link. Three sections were designed, reviewed and implemented against that
number on 2026-08-30 and every one was deferred at link time. The sensor now
reads the section headers of `build/kernel.exe` and reports, per page-aligned
section group, how many bytes that group can grow before the image end crosses
`USER_BASE`:

    budget(group) = slack to the group's next page boundary
                  + (free whole pages below USER_BASE) * 4096

`headroom_bytes` is the MINIMUM over groups, because a section's growth lands
wherever the compiler puts it and the smallest budget is the one that binds.
The page-rounded figure is kept as `page_rounded_headroom` so the two can be
compared; it is never the headline.

Since 2026-12-01 (the higher-half relocation roadmap's ceiling decision) the build counts `__kernel_end` equal to
USER_BASE as adjacent, not a collision, so the last free page is growth room
too: budgets were one page short before, which is how a 79-byte figure stood
for 4,175 bytes of real room.

This reads files the build ALREADY produced (`build/kernel.exe`, with
`build/kernel.map` as the fallback), so it costs no model tokens and no extra
build. Advisory by construction: it never fails a build, it reports headroom so
a section that adds kernel `.text`/`.rodata`/`.bss` can park its carriage EARLY
instead of discovering the ceiling twice.

  python3 scripts/overnight/bss-headroom.py            # JSON verdict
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
# Below one page of growth budget a section that adds any kernel .text/.rodata
# is a coin flip, because a single ALIGN(4K) boundary is the whole margin.
TIGHT_BYTES = 4096

_READELF_CANDIDATES = ("llvm-readelf-19", "llvm-readelf", "readelf")
# One deadline for every readelf attempt together (a healthy run takes well
# under a second), so a stalled tool cannot restart the wait for the next one
# and the advisory still falls back to the map well inside the 60 s that
# section-pack.py gives the whole manifest.
READELF_DEADLINE_S = 10.0


def _align_up(v: int) -> int:
    return (v + PAGE - 1) & ~(PAGE - 1)


def _user_base(root: Path) -> int | None:
    """USER_BASE from user/user.ld -- the same derivation scripts/build.sh:396
    uses, so the sensor and the gate can never disagree about the ceiling."""
    ld = root / "user" / "user.ld"
    try:
        text = ld.read_text(encoding="utf-8", errors="replace")
    except Exception:
        return None
    # The FIRST location-counter assignment is the load address. Only a plain
    # hex or decimal literal is read; any other expression is None, and gate()
    # then fails the build rather than skip the check it cannot verify.
    # Comments first: the linker ignores a /* ... */ block, so must we, or a
    # commented-out former base would stand in for the active one.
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


# The firmware-reserved floor: the bootloader refuses any PT_LOAD whose
# destination is not EfiConventionalMemory, and on the measured platform
# ACPIMemoryNVS begins at 0x800000 ("type=ACPIMemoryNVS at=0x00800000",
# 2026-08-17). Without the check the overflow shows only at boot, as "Kernel ELF
# could not be loaded" with no size.
FW_FLOOR = 0x800000


def _map_facts(root: Path) -> dict | None:
    """ONE read of build/kernel.map: the highest BSS object (`obj_end`, the
    `__kernel_end` marker excluded), the marker itself (`kernel_end`, the
    page-aligned EXCLUSIVE image end) and the highest of all (`max_any`).
    Every verdict a caller takes comes from one snapshot, because the Makefile
    rewrites the map in place and two reads can see two files."""
    try:
        text = (root / "build" / "kernel.map").read_text(encoding="utf-8", errors="replace")
    except Exception:
        return None   # fail-direction: no map, no verdict; gate() and headroom() say so
    f = {"obj_end": None, "kernel_end": None, "max_any": None}
    for line in text.splitlines():
        m = re.match(r"^([0-9A-Fa-f]+)\s+[bB]\s+(\S+)", line)
        if not m:
            continue
        v = int(m.group(1), 16)
        key = "kernel_end" if m.group(2) == "__kernel_end" else "obj_end"
        if f[key] is None or v > f[key]:
            f[key] = v
        if f["max_any"] is None or v > f["max_any"]:
            f["max_any"] = v
    return f


def _collides(f: dict | None, limit: int) -> bool:
    """A BSS object at or past `limit` collides; the exclusive end marker only
    past it (equal is adjacent)."""
    if not f:
        return False
    return ((f["obj_end"] is not None and f["obj_end"] >= limit) or
            (f["kernel_end"] is not None and f["kernel_end"] > limit))


def gate(root: Path) -> tuple[int, list[str]]:
    """The build's refusal (scripts/build.sh). 0 = the image fits under both
    ceilings, 1 = it does not or the map cannot prove where it ends."""
    ub = _user_base(root)
    if ub is None:
        return 1, [" x BSS check: user/user.ld has no plain hex or decimal load address; "
                   "the user base cannot be verified"]
    f = _map_facts(root)
    if f is None or f["kernel_end"] is None:
        return 1, [" x BSS check: build/kernel.map has no __kernel_end; the image end cannot be checked"]
    end = f["kernel_end"]
    user_hit, fw_hit = _collides(f, ub), _collides(f, FW_FLOOR)
    if not (user_hit or fw_hit):
        return 0, [f" ok BSS check: kernel image end {end:#x} <= user base {ub:#x}",
                   f" ok Firmware floor: kernel end {end:#x} <= {FW_FLOOR:#x} "
                   f"({(FW_FLOOR - end) // 1024} KiB free)"]
    lines = []
    if user_hit:
        lines.append(f" x BSS COLLISION: kernel image end {end:#x} (highest object "
                     f"{(f['obj_end'] or 0):#x}) past user base {ub:#x}")
    if fw_hit:
        lines.append(f" x FIRMWARE OVERLAP: kernel image ends {end:#x}, past the reserved floor "
                     f"{FW_FLOOR:#x}; the bootloader will refuse this image (PT_LOAD into ACPIMemoryNVS)")
    lines.append("   " + remedy(fw_hit))
    return 1, lines


def remedy(past_floor: bool) -> str:
    """The change that can actually clear a collision. Raising USER_BASE clears
    only a user-base collision by an image that already fits under the
    firmware floor; once the image crosses the floor, nothing but a smaller or
    relocated kernel fits, wherever USER_BASE sits."""
    if not past_floor:
        return ("Reduce kernel static allocations, or raise USER_BASE in user/user.ld "
                f"(up to the firmware floor {FW_FLOOR:#x}, under which this image fits).")
    return ("Reduce kernel .text/.data/.bss or relocate the kernel (the higher-half "
            "relocation roadmap); raising USER_BASE cannot help, the image crosses the "
            f"firmware floor {FW_FLOOR:#x}.")


# One readelf -S row. The Flg column is EMPTY for non-alloc (debug) sections,
# which shifts the trailing columns, so the row is anchored on a flags token of
# letters: only allocated sections carry one, and only those are wanted.
_SECTION_ROW = re.compile(
    r"^\s*\[\s*\d+\]\s+(\S+)\s+\S+\s+([0-9A-Fa-f]{8,16})\s+[0-9A-Fa-f]+\s+"
    r"([0-9A-Fa-f]+)\s+[0-9A-Fa-f]+\s+([A-Za-z]+)\s")


def parse_sections(readelf_text: str) -> list[dict]:
    """Allocated sections (flag `A`) from `readelf -S` output, as
    {name, addr, size, end}, address order. Zero-address rows are ignored."""
    out = []
    for line in readelf_text.splitlines():
        m = _SECTION_ROW.match(line)
        if not m:
            continue
        name, addr, size, flags = m.groups()
        if "A" not in flags:
            continue
        a, s = int(addr, 16), int(size, 16)
        if a == 0:
            continue
        out.append({"name": name, "addr": a, "size": s, "end": a + s})
    out.sort(key=lambda d: d["addr"])
    return out


def _page_groups(sections: list[dict]) -> list[dict]:
    """Merge sections into page-aligned groups. A group starts at a section
    whose address is page-aligned and not inside the previous group; the small
    read-only orphans the linker packs after `.rodata` (`.bootproto`, `.reloc`)
    share `.rodata`'s page and therefore its budget."""
    groups: list[dict] = []
    for s in sections:
        if groups and not (s["addr"] % PAGE == 0 and s["addr"] >= groups[-1]["end"]):
            g = groups[-1]
            g["end"] = max(g["end"], s["end"])
            g["members"].append(s["name"])
            continue
        groups.append({"name": s["name"], "addr": s["addr"], "end": s["end"],
                       "members": [s["name"]]})
    return groups


def budgets(sections: list[dict], user_base: int) -> dict:
    """Exact growth budgets from section headers. See the module docstring for
    the formula; `collided` uses the same page-rounded end build.sh refuses on."""
    groups = _page_groups(sections)
    if not groups:
        return {}
    kernel_end = max(g["end"] for g in groups)
    kernel_end_page = _align_up(kernel_end)
    free_pages = (user_base - kernel_end_page) // PAGE
    # `kernel_end_page` is the exclusive end: equal to USER_BASE is adjacent,
    # not a collision, so every free page is growth room (decided 2026-12-01).
    collided = kernel_end_page > user_base
    tolerated_shifts = max(free_pages, 0)
    per_group = {}
    for g in groups:
        slack = _align_up(g["end"]) - g["end"]
        per_group[g["name"]] = slack + tolerated_shifts * PAGE
    tightest = min(per_group, key=per_group.get)
    return {
        "kernel_end": hex(kernel_end),
        "kernel_end_page": hex(kernel_end_page),
        "page_rounded_headroom": user_base - kernel_end_page,
        "budgets": per_group,
        "tightest": tightest,
        "headroom_bytes": (user_base - kernel_end_page) if collided
                          else per_group[tightest],
        "collided": collided,
    }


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
            r = subprocess.run([tool, "-S", "-W", str(exe)], capture_output=True,
                               text=True, timeout=left)  # deadline: READELF_DEADLINE_S, shared
        except Exception:
            continue
        if r.returncode == 0 and r.stdout:
            return r.stdout
    return None


def _advice(h: dict) -> str:
    if h["collided"]:
        return "COLLIDED -- the build will refuse. " + h["remedy"] + " Do this before implementing."
    gap = h["headroom_bytes"]
    if h.get("precision") == "page-rounded":
        if gap < TIGHT_BYTES:
            return (f"TIGHT -- about {gap} bytes (page-rounded; build kernel.exe for "
                    "the exact per-section budget). A section adding kernel .text/.rodata "
                    "should park its carriage EARLY")
        return (f"OK -- about {gap} bytes of slack (page-rounded; build kernel.exe for "
                "the exact per-section budget)")
    b = ", ".join(f"{k} {v}" for k, v in h["budgets"].items())
    if gap < TIGHT_BYTES:
        return (f"TIGHT -- {gap} bytes of growth in {h['tightest']} before the image "
                f"crosses USER_BASE (per-section budgets: {b}; whole free pages: "
                f"{h['page_rounded_headroom']}). Any few-KiB "
                "addition anywhere in the image fails the link: park the carriage "
                "BEFORE implementing")
    return f"OK -- {gap} bytes of growth before the ceiling (per-section budgets: {b})"


def headroom(root: Path, readelf_text: str | None = None) -> dict:
    """Advisory growth budget, read from ONE artifact: the linked ELF's section
    headers when readable (exact), otherwise the map (page-rounded). The two
    are never combined: the Makefile writes them at different moments, so a
    mixed reading can describe two different images (redesigned 2026-12-01
    after two review waves found mixed-artifact verdicts). Only gate() refuses
    a build, from one map snapshot taken after the link."""
    ub = _user_base(root)
    if ub is None:
        return {"ok": True, "known": False, "reason": "no USER_BASE in user/user.ld"}
    # The binding ceiling is the LOWER of the user base and the firmware floor,
    # exactly as gate() refuses: raising USER_BASE alone frees nothing.
    limit = min(ub, FW_FLOOR)
    if readelf_text is None:
        readelf_text = _readelf_text(root)
    exact = budgets(parse_sections(readelf_text), limit) if readelf_text else {}
    if exact:
        end = int(exact["kernel_end_page"], 16)
        h = {"ok": True, "known": True, "precision": "section-exact",
             "user_base": hex(ub), "ceiling": hex(limit), **exact,
             "bss_end": exact["kernel_end_page"]}
    else:
        facts = _map_facts(root)
        if facts is None:
            # No artifact yet (clean tree) is NOT a finding -- the sensor is
            # advisory and must never turn a missing artifact into a scary verdict.
            return {"ok": True, "known": False,
                    "reason": "no build/kernel.exe, no build/kernel.map, or no USER_BASE yet"}
        if facts["kernel_end"] is None:
            # Every finished build writes __kernel_end, so a map without it is
            # incomplete or mid-rewrite: no figure, unless an object already
            # proves the collision.
            if not _collides(facts, limit):
                return {"ok": True, "known": False,
                        "reason": "build/kernel.map has no __kernel_end (incomplete or being rewritten)"}
            end = facts["obj_end"]
            gap = limit - end
            h = {"ok": True, "known": True, "precision": "page-rounded",
                 "user_base": hex(ub), "ceiling": hex(limit), "bss_end": hex(end),
                 "page_rounded_headroom": gap, "headroom_bytes": gap, "collided": True}
            past_floor = _collides(facts, FW_FLOOR)
        else:
            end = facts["kernel_end"]
            gap = limit - end
            h = {"ok": True, "known": True, "precision": "page-rounded",
                 "user_base": hex(ub), "ceiling": hex(limit), "bss_end": hex(end),
                 "page_rounded_headroom": gap, "headroom_bytes": gap,
                 "collided": _collides(facts, limit)}
            past_floor = _collides(facts, FW_FLOOR)
    if exact:
        past_floor = end > FW_FLOOR
    h["tight"] = h["headroom_bytes"] < TIGHT_BYTES
    h["remedy"] = remedy(bool(past_floor))
    h["advice"] = _advice(h)
    return h


# The live tree at the v18 close-out (HEAD 7cd799909), verbatim from
# `llvm-readelf-19 -S -W build/kernel.exe`. USER_BASE was 0x800000, the map
# said 4096 bytes, and .text had 79.
_CANNED = """\
  [Nr] Name              Type            Address          Off    Size   ES Flg Lk Inf Al
  [ 0]                   NULL            0000000000000000 000000 000000 00      0   0  0
  [ 1] .text             PROGBITS        0000000000100000 001000 327fb1 00  AX  0   0 16
  [ 2] .rodata           PROGBITS        0000000000428000 329000 15c846 00 AMS  0   0 16
  [ 3] .bootproto        PROGBITS        0000000000584848 485848 000038 00   A  0   0  8
  [ 4] .reloc            PROGBITS        0000000000584880 485880 00000a 00   A  0   0  1
  [ 5] .firmware_capsule_refused PROGBITS 000000000058488a 48588a 000004 00   A  0   0  1
  [ 6] .data             PROGBITS        0000000000585000 486000 018c2c 00  WA  0   0 16
  [ 7] .bss              NOBITS          000000000059e000 49ec2c 260ad5 00  WA  0   0 64
  [ 8] .debug_aranges    PROGBITS        0000000000000000 49ec2c 000180 00      0   0  1
  [17] .debug_str        PROGBITS        0000000000000000 c82c6f 06e2d7 01  MS  0   0  1
"""


def _selftest() -> int:
    import tempfile
    fails = []

    def check(name, cond):
        print(("OK   " if cond else "FAIL ") + name)
        if not cond:
            fails.append(name)

    # ---- exact path, from canned section headers ----
    secs = parse_sections(_CANNED)
    check("parse: 8 allocated sections, debug rows ignored",
          [s["name"] for s in secs] == [".text", ".rodata", ".bootproto", ".reloc",
                                        ".firmware_capsule_refused", ".data", ".bss"]
          or len(secs) == 7)
    b = budgets(secs, 0x800000)
    check("live tree: .text is the binding budget at 79 bytes plus the free page",
          b["tightest"] == ".text" and b["budgets"][".text"] == 79 + PAGE)
    check("live tree: headline is the MINIMUM, the free page plus the tightest slack",
          b["headroom_bytes"] == 79 + PAGE and b["page_rounded_headroom"] == PAGE)
    check("live tree: .rodata/.data/.bss budgets are their page slack plus the free page",
          b["budgets"][".rodata"] == 0x585000 - 0x58488e + PAGE
          and b["budgets"][".data"] == 0x59e000 - 0x59dc2c + PAGE
          and b["budgets"][".bss"] == 0x7ff000 - 0x7fead5 + PAGE)
    check("orphans after .rodata share its page group, not their own budget",
          ".bootproto" not in b["budgets"] and ".reloc" not in b["budgets"])
    check("exact figures are each group's slack on top of the whole free pages",
          all(v >= b["page_rounded_headroom"] for v in b["budgets"].values()))
    # Two free pages: every budget grows by exactly one more page.
    b2 = budgets(secs, 0x801000)
    check("two free pages: budgets gain one page each",
          b2["budgets"][".text"] == 79 + 2 * PAGE and b2["tightest"] == ".text"
          and b2["headroom_bytes"] == 79 + 2 * PAGE)
    # The image's page-rounded end exactly AT USER_BASE is adjacent: not collided,
    # with only the in-page slack left (the build accepts it since 2026-12-01).
    b_adj = budgets(secs, 0x7ff000)
    check("end page at USER_BASE: adjacent, not collided, slack only",
          not b_adj["collided"] and b_adj["headroom_bytes"] == 79)
    # REFUSAL DIRECTION: a real collision must still read as collided, with a
    # non-positive headline, so the sensor can never soften what build.sh
    # will refuse. Here .bss ends past USER_BASE.
    b3 = budgets(secs, 0x7fe000)
    check("collision: reported as collided with headroom <= 0",
          b3["collided"] and b3["headroom_bytes"] <= 0)

    with tempfile.TemporaryDirectory() as d:
        r = Path(d)
        (r / "user").mkdir()
        (r / "build").mkdir()
        (r / "user" / "user.ld").write_text("SECTIONS {\n  . = 0x800000;\n}\n")

        # exact path through headroom(): the live tree has the free page plus
        # the .text slack, and the map's exclusive end marker is not a collision
        (r / "build" / "kernel.map").write_text("00000000007ff000 B __kernel_end\n")
        h = headroom(r, readelf_text=_CANNED)
        check("headroom(): exact path reports 79 + one page with map at 4096",
              h["precision"] == "section-exact" and not h["tight"] and not h["collided"]
              and h["headroom_bytes"] == 79 + PAGE and h["page_rounded_headroom"] == PAGE)
        check("headroom(): advice names the binding section",
              ".text" in h["advice"])
        # The end marker exactly AT USER_BASE is adjacent; an object there collides.
        (r / "build" / "kernel.map").write_text("0000000000800000 B __kernel_end\n")
        check("headroom(): __kernel_end equal to USER_BASE is not a collision",
              not _collides(_map_facts(r), 0x800000))
        (r / "build" / "kernel.map").write_text("0000000000800000 b at_base\n")
        check("headroom(): a BSS object at USER_BASE is a collision",
              _collides(_map_facts(r), 0x800000))
        # ONE artifact: section headers, when readable, are the whole reading.
        # A stale or newer map beside them (the Makefile writes the ELF first)
        # can neither invent nor hide a collision in the exact figure.
        (r / "build" / "kernel.map").write_text(
            "00000000007f0000 b obj\n0000000000801000 B __kernel_end\n")
        h = headroom(r, readelf_text=_CANNED)
        check("headroom(): an old overlapping map beside a fitting ELF is not a collision",
              not h["collided"] and h["headroom_bytes"] == 79 + PAGE
              and "Reduce" not in h["advice"])
        (r / "build" / "kernel.map").write_text(
            "00000000006f0000 b obj\n00000000006f1000 B __kernel_end\n")
        (r / "user" / "user.ld").write_text("SECTIONS {\n  . = 0x7fe000;\n}\n")
        h = headroom(r, readelf_text=_CANNED)
        check("headroom(): an overlapping ELF beside a fitting map still collides",
              h["collided"] and h["headroom_bytes"] <= 0)
        (r / "user" / "user.ld").write_text("SECTIONS {\n  . = 0x800000;\n}\n")

        # ---- fallback path (no kernel.exe): page-rounded, marked as such ----
        mp = r / "build" / "kernel.map"
        mp.write_text("00000000007e0000 b some_bss\n00000000007f0000 B __kernel_end\n")
        h = headroom(r, readelf_text="")
        check("fallback roomy: not tight, not collided, marked page-rounded",
              h["known"] and h["precision"] == "page-rounded" and not h["tight"]
              and not h["collided"] and h["headroom_bytes"] == 0x10000)
        mp.write_text("00000000007fe000 b late_bss\n00000000007ff000 B __kernel_end\n")
        h = headroom(r, readelf_text="")
        check("fallback: the end marker, not the highest object, is the end",
              h["bss_end"] == "0x7ff000" and h["headroom_bytes"] == PAGE)
        mp.write_text("00000000007f0000 b obj\n0000000000801000 B __kernel_end\n")
        h = headroom(r, readelf_text="")
        check("fallback collision: reported as collided",
              h["collided"] and h["headroom_bytes"] < 0)
        mp.write_text("0000000000700000 b only_obj\n")
        h = headroom(r, readelf_text="")
        check("fallback: no end marker and no collision is unknown, not a figure",
              not h["known"])
        mp.write_text("0000000000800100 b over_bss\n")
        h = headroom(r, readelf_text="")
        check("fallback: an object past the ceiling is collided without the marker",
              h["known"] and h["collided"] and h["headroom_bytes"] < 0)
        mp.write_text("00000000007f0000 b obj\n00000000007f0000 B __kernel_end\n"
                      "0000000000900000 T a_text_sym\n")
        check("fallback: non-BSS symbols ignored",
              headroom(r, readelf_text="")["bss_end"] == "0x7f0000")
        # The firmware floor binds the advisory as it binds the gate.
        (r / "user" / "user.ld").write_text("SECTIONS {\n  . = 0x900000;\n}\n")
        mp.write_text("00000000007f0000 b obj\n0000000000801000 B __kernel_end\n")
        h = headroom(r, readelf_text="")
        check("advisory: the firmware floor binds under a higher USER_BASE",
              h["collided"] and h["ceiling"] == "0x800000")
        (r / "user" / "user.ld").write_text("SECTIONS {\n  . = 0x800000;\n}\n")

        # ---- gate(): the build's refusal, one implementation ----
        mp = r / "build" / "kernel.map"
        mp.write_text("00000000007f0000 b obj\n0000000000800000 B __kernel_end\n")
        check("gate: image end exactly at USER_BASE passes", gate(r)[0] == 0)
        mp.write_text("00000000007f0000 b obj\n0000000000801000 B __kernel_end\n")
        check("gate: image end one page past USER_BASE fails", gate(r)[0] == 1)
        mp.write_text("0000000000800000 b at_base\n0000000000800000 B __kernel_end\n")
        check("gate: an object at USER_BASE fails even with an adjacent end", gate(r)[0] == 1)
        mp.write_text("0000000000800000 b at_base\n")
        check("gate: a map with no __kernel_end fails, collision or not",
              gate(r)[0] == 1 and "no __kernel_end" in gate(r)[1][0])
        mp.write_text("00000000007f0000 b obj\n")
        check("gate: no __kernel_end below the base still fails", gate(r)[0] == 1)
        (r / "user" / "user.ld").write_text("SECTIONS {\n  . = 0x900000;\n}\n")
        mp.write_text("00000000007f0000 b obj\n0000000000801000 B __kernel_end\n")
        check("gate: the firmware floor binds when USER_BASE is higher",
              gate(r)[0] == 1 and "FIRMWARE" in gate(r)[1][0])
        (r / "user" / "user.ld").write_text("SECTIONS {\n  . = 0x800000;\n}\n")
        rc, lines = gate(r)
        check("gate: equal ceilings, one page over: both named, and no USER_BASE remedy",
              rc == 1 and "BSS COLLISION" in lines[0] and "FIRMWARE" in lines[1]
              and "cannot help" in lines[-1])
        h = headroom(r, readelf_text="")
        check("advisory: the same image's remedy is to shrink or relocate, not raise USER_BASE",
              h["collided"] and "cannot help" in h["advice"])
        # USER_BASE below the floor: the remedy turns on the floor, both sides.
        (r / "user" / "user.ld").write_text("SECTIONS {\n  . = 0x700000;\n}\n")
        rc, lines = gate(r)
        check("gate: base below the floor, image past both: no USER_BASE remedy",
              rc == 1 and len(lines) == 3 and "cannot help" in lines[-1])
        check("advisory: base below the floor, image past both: no USER_BASE remedy",
              "cannot help" in headroom(r, readelf_text="")["advice"])
        mp.write_text("00000000006f0000 b obj\n0000000000701000 B __kernel_end\n")
        rc, lines = gate(r)
        check("gate: base below the floor, image under the floor: raising USER_BASE is offered",
              rc == 1 and len(lines) == 2 and "up to the firmware floor" in lines[-1])
        check("advisory: the same image is offered the USER_BASE remedy",
              "up to the firmware floor" in headroom(r, readelf_text="")["advice"])
        mp.write_text("00000000007f0000 b obj\n0000000000801000 B __kernel_end\n")
        (r / "user" / "user.ld").write_text("SECTIONS {\n  . = 8388608;\n}\n")
        check("gate: a decimal user base is read, and the overlap still fails",
              _user_base(r) == 0x800000 and gate(r)[0] == 1)
        (r / "user" / "user.ld").write_text("SECTIONS {\n  . = BASE + 0x1000;\n}\n")
        mp.write_text("00000000007f0000 b obj\n00000000007f1000 B __kernel_end\n")
        check("gate: an unreadable user base fails rather than skipping",
              gate(r)[0] == 1 and "cannot be verified" in gate(r)[1][0])
        (r / "user" / "user.ld").write_text(
            "/* the old layout:\n . = 0x800000;\n*/\nSECTIONS {\n  . = 0x700000;\n}\n")
        mp.write_text("00000000006f0000 b obj\n00000000007ff000 B __kernel_end\n")
        check("gate: a commented-out base is ignored, the active lower base binds",
              _user_base(r) == 0x700000 and gate(r)[0] == 1)
        (r / "user" / "user.ld").write_text("SECTIONS {\n  . = 0x800000;\n}\n")
        # Section headers present, map markerless: the ELF budget is not given.
        # With section headers readable, a map mid-rewrite (empty, text-only,
        # markerless) changes nothing: the ELF alone is read.
        for txt in ("", "0000000000200000 T text_only\n", "0000000000800100 b over_bss\n"):
            mp.write_text(txt)
            h = headroom(r, readelf_text=_CANNED)
            check(f"advisory: headers readable, map {txt[:24]!r}: the ELF reading stands",
                  h["known"] and h["precision"] == "section-exact" and not h["collided"])
        # Without them, a markerless map gives no figure unless it proves a collision.
        mp.write_text("0000000000700000 b only_obj\n")
        check("advisory: no headers, markerless map: unknown",
              not headroom(r, readelf_text="")["known"])
        mp.write_text("0000000000800100 b over_bss\n")
        h = headroom(r, readelf_text="")
        check("advisory: no headers, markerless map, object past the ceiling collides",
              h["known"] and h["collided"])
        (r / "build" / "kernel.map").unlink()
        check("gate: a missing map fails", gate(r)[0] == 1)

        # readelf attempts share one deadline: a stalled first tool leaves the
        # next only what remains, and none starts once it is spent.
        (r / "build" / "kernel.exe").write_bytes(b"\x7fELF")
        clock = [1000.0]
        seen = []
        def fake_run(cmd, **kw):
            seen.append(kw["timeout"])
            clock[0] += kw["timeout"]      # every tool stalls to its timeout
            raise subprocess.TimeoutExpired(cmd, kw["timeout"])
        saved = (subprocess.run, time.monotonic, shutil.which)
        subprocess.run, time.monotonic = fake_run, (lambda: clock[0])
        shutil.which = lambda t: "/bin/" + t
        try:
            out = _readelf_text(r)
        finally:
            subprocess.run, time.monotonic, shutil.which = saved
        check("readelf: one shared deadline, no restarted wait",
              out is None and len(seen) == 1 and abs(seen[0] - READELF_DEADLINE_S) < 1e-9)
        (r / "build" / "kernel.exe").unlink()

        # missing artifacts are not a finding for the advisory
        h = headroom(r, readelf_text="")
        check("missing artifacts: advisory, not a finding", h["ok"] and not h["known"])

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
