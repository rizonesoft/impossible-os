#!/usr/bin/env python3
"""Check 46: a device is never given a kernel pointer cast to an integer.

The kernel runs linked high (the higher-half relocation), so a pointer is a bus address
only by accident: an image symbol is at MM_KERNEL_VIRT_BASE + its frame, the
boot stack runs at its direct-map alias, and only PMM and heap memory is still
identity-mapped. A descriptor field written as `(uint64_t)(uintptr_t)buf`
works for heap buffers and silently sends the device to a wrong address for a
static or stack buffer: every virtio-blk request header lived on a stack, and
the virtio-input event buffers are static. Every descriptor address goes
through mm_virt_to_dma() (include/kernel/mm/memmap.h) instead.

WHAT THIS CHECK JUDGES: an assignment, in a driver source, to a field a
device reads as a bus address (virtqueue and packed-ring `addr`, xHCI TRB
`parameter`, AHCI PRD `dba`/`dbau` and command-header `ctba`/`ctbau`, NVMe
`prp1`/`prp2`) whose value starts with an integer cast that ends in a cast to
`uintptr_t` (the shape a pointer takes on its way to an integer), or with an
integer cast straight onto a name or an address-of (`(uint64_t)buf`, the
shape the virtio-input event buffers shipped in). A cast onto a name that
says it holds a bus address (`phys`, `bus` or `dma` in it) or a value from
mm_virt_to_dma() passes; such a name is the declaration that the value is
already physical. A translation call stored straight into one of those
fields is refused too: its MM_DMA_INVALID refusal would reach the device, so
every builder translates into a local, checks it, and only then takes a
descriptor (vblk_dma in blk_internal.h). Data flow is not judged: a pointer cast
in a local first and stored later is not seen, and is caught by the proof
boots instead (a device reading a wrong address fails its transfer).

Usage: check_dma_cast.py [--selftest] [--staged] [ROOT]
Exit 0 clean, 1 findings (file:line: text), 2 selftest failure, 3 scan failed.
"""

import re
import subprocess
import sys
from pathlib import Path

FIELDS = r"(?:addr|parameter|dba|dbau|ctba|ctbau|prp1|prp2)"
STORE_RE = re.compile(
    r"(?:\.|->)\s*" + FIELDS + r"\s*=\s*"
    r"(?:\(\s*(?:uint32_t|uint64_t|unsigned\s+long(?:\s+long)?)\s*\)\s*)*"
    r"\(\s*uintptr_t\s*\)"
)
# An integer cast straight onto a name or an address-of; group 1 is the operand.
DIRECT_RE = re.compile(
    r"(?:\.|->)\s*" + FIELDS + r"\s*=\s*"
    r"(?:\(\s*(?:uint32_t|uint64_t|unsigned\s+long(?:\s+long)?)\s*\)\s*)+"
    r"(&?\s*[A-Za-z_][\w.\->\[\]]*)"
)
BUS_NAME_RE = re.compile(r"phys|bus|dma", re.I)
# A translation anywhere in the value stored into a descriptor field, through
# casts and parentheses too: its MM_DMA_INVALID refusal (or a narrowing of it)
# would reach the device. Translate into a local and check it first. `==` is a
# comparison, not a store.
INLINE_RE = re.compile(r"(?:\.|->)\s*" + FIELDS + r"\s*=(?!=)[^;]*?\bmm_virt_to_dma\w*\s*\(")
SCAN_DIRS = ("src/kernel/drivers",)


def strip_comments(text: str) -> str:
    """Blank out comments, keeping newlines so line numbers survive."""
    text = re.sub(r"/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m.group(0)), text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def findings(name: str, text: str) -> list[str]:
    clean = strip_comments(text)
    out = []
    starts = {m.start() for m in STORE_RE.finditer(clean)}
    starts |= {m.start() for m in INLINE_RE.finditer(clean)}
    for m in DIRECT_RE.finditer(clean):
        operand = m.group(1)
        last = re.split(r"\.|->", operand.lstrip("& \t"))[-1]
        if operand.lstrip().startswith("&") or not BUS_NAME_RE.search(last):
            starts.add(m.start())
    for start in sorted(starts):
        line = clean.count("\n", 0, start) + 1
        out.append(f"{name}:{line}: {text.splitlines()[line - 1].strip()}")
    return out


def sources(root: Path, staged: bool) -> list[tuple[str, str]]:
    if staged:
        r = subprocess.run(["git", "-C", str(root), "ls-files", "-s", "--", *SCAN_DIRS],
                           capture_output=True, text=True, timeout=60, check=True)  # deadline: 60 s
        out = []
        for row in r.stdout.splitlines():
            meta, path = row.split("\t", 1)
            if path.endswith(".c"):
                blob = meta.split()[1]
                body = subprocess.run(["git", "-C", str(root), "cat-file", "blob", blob],
                                      capture_output=True, text=True, timeout=60,  # deadline: 60 s
                                      check=True).stdout
                out.append((path, body))
        return out
    out = []
    for d in SCAN_DIRS:
        base = root / d
        if not base.is_dir():
            raise OSError(f"{base} is missing")
        for p in sorted(base.rglob("*.c")):
            out.append((str(p.relative_to(root)), p.read_text(encoding="utf-8", errors="replace")))
    return out


def selftest() -> int:
    bad = [
        "vq->desc[idx].addr  = (uint64_t)buf;",
        "x.addr = (uint64_t)(uintptr_t)&req;",
        "trb.parameter = (uint64_t)(uintptr_t)data;",
        "tbl->prdt[0].dba  = (uint32_t)(uintptr_t)buffer;",
        "p->cmdlist[i].ctba  = (uint32_t)(uintptr_t)tbl_mem;",
        "pvq.ring[d0].addr = (uint64_t)\n        (uintptr_t)header;",
    ]
    good = [
        "vq->desc[idx].addr  = bus;",
        "link->parameter = ring->phys;",
        "cmd.prp1 = (uint64_t)data_phys;",
        "cmd.prp1 = (uint64_t)nc->io_cq_phys;",
        "trb.parameter = (uint64_t)bus_addr;",
        "pvq.ring[i].addr  = 0;",
        "/* x.addr = (uint64_t)(uintptr_t)&req; */",
        "bar_addr = (uint64_t)(bar_val & 0xFFFFFFF0);",
    ]
    # The first bad line is the store the virtio-input event buffers shipped
    # with before the relocation: a pointer cast straight to uint64_t.
    bad += ["e.addr = (uint64_t)&event_bufs[i];", "t.dba = (uint32_t)p->buf;",
            "vq.desc[d0].addr  = mm_virt_to_dma(&req);",
            "indirect[1].addr = mm_virt_to_dma_span_dir(buf, n, 1);",
            "prd->dba = (uint32_t)mm_virt_to_dma(buf);",
            "d.addr = (uint64_t)(mm_virt_to_dma(x));",
            "d.addr = base + mm_virt_to_dma(x);"]
    good += ["vq.desc[d0].addr  = req_bus;",
             "if (d.addr == mm_virt_to_dma(x)) return;"]
    fails = []
    for b in bad:
        if not findings("t.c", b):
            fails.append(f"missed: {b!r}")
    for g in good:
        if findings("t.c", g):
            fails.append(f"false hit: {g!r}")
    for f in fails:
        print("selftest: " + f)
    return 2 if fails else 0


def main(argv: list[str]) -> int:
    if "--selftest" in argv:
        return selftest()
    staged = "--staged" in argv
    rest = [a for a in argv if not a.startswith("--")]
    root = Path(rest[0] if rest else ".").resolve()
    try:
        srcs = sources(root, staged)
    except (OSError, subprocess.SubprocessError, ValueError) as e:
        print(f"check_dma_cast: scan failed: {e}")
        return 3
    hits = [h for name, body in srcs for h in findings(name, body)]
    for h in hits:
        print(h)
    return 1 if hits else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
