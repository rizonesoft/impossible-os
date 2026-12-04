#!/usr/bin/env python3
"""Check 45: no pointer cast applied straight to a page-table entry or CR3.

A page-table entry and CR3 hold PHYSICAL addresses. Casting one to a pointer
dereferences a physical address as if it were virtual, which works only while
low memory is identity-mapped and faults once the kernel runs from the high
half. Every such read goes through mm_phys_to_hhdm() or pt_walk() instead.

The detector strips comments, finds every pointer cast, and reads the operand
that follows it (a parenthesised group, or a call). The cast is refused when
that operand reaches PTE_ADDR_MASK or read_cr3() anywhere outside a call to
mm_phys_to_hhdm() or pt_walk(). Matching runs over whole files, so a cast split
across lines is caught too.

Usage: check_pt_cast.py [--selftest] [ROOT]
Exit 0 clean, 1 findings (printed as file:line: text), 2 selftest failure.
"""

import re
import sys
from pathlib import Path

CAST_RE = re.compile(
    r"\(\s*(?:const\s+)?(?:volatile\s+)?(?:struct\s+)?[A-Za-z_]\w*\s*(?:const\s+)?\*+\s*\)"
    r"(?:\s*\(\s*u?intptr_t\s*\))?\s*"
)
SAFE_CALL_RE = re.compile(r"\b(?:mm_phys_to_hhdm|pt_walk)\s*\(")
RAW_RE = re.compile(r"\b(?:TEST_)?PTE_ADDR_MASK\b|\bread_cr3\s*\(")
IDENT_RE = re.compile(r"[A-Za-z_]\w*")


def strip_comments(text: str) -> str:
    """Blank out comments and string literals, keeping newlines and offsets."""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", text[i:j]))
            i = j
        elif text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            out.append(c + " " * (j - i - 2) + (c if j - i >= 2 else ""))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def balanced(text: str, i: int) -> int:
    """Index just past the group that opens at text[i] == '(' (or len(text))."""
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "(":
            depth += 1
        elif text[j] == ")":
            depth -= 1
            if depth == 0:
                return j + 1
    return len(text)


def without_safe_calls(expr: str) -> str:
    """Remove every mm_phys_to_hhdm(...) and pt_walk(...) call from expr."""
    while True:
        m = SAFE_CALL_RE.search(expr)
        if not m:
            return expr
        end = balanced(expr, m.end() - 1)
        expr = expr[: m.start()] + expr[end:]


def operand(text: str, i: int) -> str:
    """The cast operand that starts at text[i]: a group, or an identifier call."""
    if i < len(text) and text[i] == "(":
        return text[i: balanced(text, i)]
    m = IDENT_RE.match(text, i)
    if not m:
        return ""
    j = m.end()
    k = j
    while k < len(text) and text[k] in " \t\n":
        k += 1
    if k < len(text) and text[k] == "(":
        return text[i: balanced(text, k)]
    return text[i:j]


def findings(text: str):
    """(line, snippet) for each refused cast in one file's text."""
    clean = strip_comments(text)
    for m in CAST_RE.finditer(clean):
        op = operand(clean, m.end())
        if op and RAW_RE.search(without_safe_calls(op)):
            line = clean.count("\n", 0, m.start()) + 1
            snippet = " ".join((clean[m.start(): m.end()] + op).split())
            yield line, snippet


SELFTEST = [
    ("pt = (uint64_t *)(pd[i] & PTE_ADDR_MASK);", True),
    ("pml4 = (pte_t *)(uintptr_t)(read_cr3() & PTE_ADDR_MASK);", True),
    ("pml4 = (uint64_t *)read_cr3();", True),
    ("pt = (uint64_t *)\n        (pd[i]\n         & PTE_ADDR_MASK);", True),
    ("pt = (pte_t *)mm_phys_to_hhdm(pd[i] & PTE_ADDR_MASK);", False),
    ("pt = (pte_t *)(mm_phys_to_hhdm(pd[i] & PTE_ADDR_MASK));", False),
    ("phys = (uintptr_t)(pte & PTE_ADDR_MASK);", False),
    ("/* (uint64_t *)(e & PTE_ADDR_MASK) */ x = 0;", False),
]


def selftest() -> int:
    bad = 0
    for src, want in SELFTEST:
        got = any(True for _ in findings(src))
        if got != want:
            print(f"check_pt_cast selftest: {'missed' if want else 'false hit'}: {src!r}")
            bad += 1
    return 2 if bad else 0


def main(argv) -> int:
    if "--selftest" in argv:
        return selftest()
    args = [a for a in argv if not a.startswith("--")]
    root = Path(args[0]) if args else Path(__file__).resolve().parents[2]
    hits = 0
    for top in ("src/kernel", "include/kernel"):
        base = root / top
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if path.suffix not in (".c", ".h") or not path.is_file():
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            for line, snippet in findings(text):
                print(f"{path.relative_to(root)}:{line}: {snippet}")
                hits += 1
    return 1 if hits else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
