#!/usr/bin/env python3
"""Check 45: no pointer cast applied straight to a page-table entry or CR3.

A page-table entry and CR3 hold PHYSICAL addresses. Casting one to a pointer
dereferences a physical address as if it were virtual, which works only while
low memory is identity-mapped and faults once the kernel runs from the high
half. Every such read goes through mm_phys_to_hhdm() or pt_walk() instead.

The detector strips comments, finds every pointer cast (multiword types too),
steps over any integer casts between it and its value, and reads the operand
(a parenthesised group, or a name with its member, index and call suffixes).
The cast is refused when that operand reaches PTE_ADDR_MASK, a read_cr3*()
accessor or a name containing "cr3" anywhere outside a call to mm_phys_to_hhdm()
or pt_walk(). In a conditional operand only the branches count, since the
condition never supplies the value converted. Matching runs over whole files,
so a cast split across lines is caught too.

A value that passes through a local is followed within the file: a name
assigned from a raw value is raw itself, and a name assigned from a converted
view (mm_phys_to_hhdm or pt_walk) is a page-table view, whose indexed reads are
entries and so raw. Names are tracked per top-level body (a function), so one
function's `frame` does not taint another's.

A translation the scan cannot see (an address rebased onto the kernel image's
linked range by arithmetic, say) carries `pt-cast-ok: <reason>` in a comment on
the line of its assignment or cast; that line is then neither tainted nor
reported. The reason is required. Anything
past plain assignment (macros, helper functions, struct copies) is out of reach
of a source scan; the higher-half move itself is the backstop there, since an
identity-map dereference faults once low memory is unmapped.

Usage: check_pt_cast.py [--selftest] [ROOT]
Exit 0 clean, 1 findings (printed as file:line: text), 2 selftest failure,
3 the scan itself failed (an unreadable file, say).
"""

import os
import re
import sys
from pathlib import Path

CAST_RE = re.compile(r"\(\s*(?:[A-Za-z_]\w*\s+)*[A-Za-z_]\w*\s*(?:const\s*)?\*+\s*\)\s*")
# An integer cast between the pointer cast and its value: (uintptr_t), (uint64_t),
# (unsigned long) and the like. A parenthesised NAME such as (cr3) is not one.
INT_CAST_RE = re.compile(
    r"\(\s*(?:(?:const|volatile|unsigned|signed|long|short|int|char)\s+)*"
    r"(?:[A-Za-z_]\w*_t|unsigned|signed|long|short|int|char)\s*\)\s*"
)
SAFE_CALL_RE = re.compile(r"\b(?:mm_phys_to_hhdm|pt_walk)\s*\(")
RAW_RE = re.compile(r"\b(?:TEST_)?PTE_ADDR_MASK\b|\bread_cr3\w*\s*\(|\b\w*cr3\w*\b")
IDENT_RE = re.compile(r"[A-Za-z_]\w*")
SUFFIX_RE = re.compile(r"\s*(?:->|\.)\s*[A-Za-z_]\w*")
# `name = value;` and `type name = value;`, the value running to the semicolon.
OK_RE = re.compile(r"pt-cast-ok:\s*[A-Za-z]")
ASSIGN_RE = re.compile(r"\b([A-Za-z_]\w*)\s*=(?!=)([^;{}]*);")
VIEW_SRC_RE = re.compile(r"^\s*(?:\([^()]*\*\s*\)\s*)?(?:mm_phys_to_hhdm|pt_walk)\s*\(")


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
    """The cast operand at text[i], past any integer casts: a parenthesised group,
    or a name with its member, index and call suffixes."""
    while True:
        m = INT_CAST_RE.match(text, i)
        if not m:
            break
        i = m.end()
    if i < len(text) and text[i] == "(":
        return text[i: balanced(text, i)]
    m = IDENT_RE.match(text, i)
    if not m:
        return ""
    j = m.end()
    while True:
        s = SUFFIX_RE.match(text, j)
        if s:
            j = s.end()
            continue
        k = j
        while k < len(text) and text[k] in " \t\n":
            k += 1
        if k < len(text) and text[k] in "([":
            j = balanced(text, k) if text[k] == "(" else text.find("]", k) + 1 or len(text)
            continue
        return text[i:j]


def value_part(op: str) -> str:
    """The part of an operand that supplies the value: enclosing groups are
    stripped, and past a top-level `?` only the branches count (recursively),
    never the condition."""
    op = op.strip()
    while op.startswith("(") and balanced(op, 0) == len(op):
        op = op[1:-1].strip()
    depth = 0
    for j, c in enumerate(op):
        if c in "([":
            depth += 1
        elif c in ")]":
            depth -= 1
        elif c == "?" and depth == 0:
            rest = op[j + 1:]
            depth2 = 0
            for k, d in enumerate(rest):
                if d in "([?":
                    depth2 += 1
                elif d in ")]":
                    depth2 -= 1
                elif d == ":" and depth2 == 0:
                    return value_part(rest[:k]) + " , " + value_part(rest[k + 1:])
                elif d == ":":
                    depth2 -= 1
            return value_part(rest)
    return op


def is_raw(expr: str, raw_names, views) -> bool:
    """True when the value of expr comes from a physical address."""
    v = value_part(without_safe_calls(expr))
    if RAW_RE.search(v):
        return True
    for m in IDENT_RE.finditer(v):
        name = m.group(0)
        if re.match(r"\s*(?:->|\.)", v[m.end():]) or re.search(r"(?:->|\.)\s*$", v[: m.start()]):
            continue  # a member access: the raw name is an integer, never a struct
        if name in raw_names:
            return True
        if name in views and re.match(r"\s*\[", v[m.end():]):
            return True
    return False


def taint(clean: str, base: int = 0, ok_lines=frozenset()):
    """(raw_names, views): locals holding a physical value, and locals holding a
    converted page-table view, followed through plain assignment to a fixpoint.
    `base` is clean's offset in the file, for the pt-cast-ok line lookup."""
    raw_names, views = set(), set()
    assigns = [(m.group(1), m.group(2)) for m in ASSIGN_RE.finditer(clean)
               if clean.count("\n", 0, m.start()) + base not in ok_lines]
    changed = True
    while changed:
        changed = False
        for name, value in assigns:
            if VIEW_SRC_RE.match(value) or (value.strip() in views):
                if name not in views:
                    views.add(name)
                    changed = True
            elif name not in raw_names and is_raw(value, raw_names, views):
                raw_names.add(name)
                changed = True
    return raw_names, views


def findings(text: str):
    """(line, snippet) for each refused cast in one file's text."""
    clean = strip_comments(text)
    ok_lines = frozenset(n for n, line in enumerate(text.split("\n"), 1) if OK_RE.search(line))
    bodies, depth, start = [], 0, 0
    for j, c in enumerate(clean):
        if c == "{":
            if depth == 0:
                start = j
            depth += 1
        elif c == "}" and depth > 0:
            depth -= 1
            if depth == 0:
                bodies.append((start, j + 1))
    cache = {}
    for m in CAST_RE.finditer(clean):
        span = next((b for b in bodies if b[0] <= m.start() < b[1]), None)
        if span not in cache:
            cache[span] = (taint(clean[span[0]: span[1]], clean.count("\n", 0, span[0]) + 1, ok_lines)
                           if span else (set(), set()))
        raw_names, views = cache[span]
        line = clean.count("\n", 0, m.start()) + 1
        if line in ok_lines:
            continue
        op = operand(clean, m.end())
        if op and is_raw(op, raw_names, views):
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
    ("pml4 = (uint64_t *)cr3;", True),
    ("pml4 = (uint64_t *)mm_phys_to_hhdm(cr3);", False),
    ("pml4 = (uint64_t *)read_cr3_raw();", True),
    ("pml4 = (uint64_t *)e->cr3;", True),
    ("pml4 = (unsigned long *)read_cr3();", True),
    ("pt = (pte_t *)(uint64_t)(entry & PTE_ADDR_MASK);", True),
    ("pt = (const volatile pte_t *)(uintptr_t)(unsigned long)(e & PTE_ADDR_MASK);", True),
    ("pt = (pte_t *)(read_cr3() == root_phys ? current_view : other_view);", False),
    ("pt = (pte_t *)(use_view ? view : (e & PTE_ADDR_MASK));", True),
    ("pt = (pte_t *)((read_cr3() == root_phys ? current_view : other_view));", False),
    ("pt = (pte_t *)(a ? (b ? v1 : v2) : (c ? v3 : v4));", False),
    ("pt = (pte_t *)(a ? (b ? v1 : (e & PTE_ADDR_MASK)) : v4);", True),
    ("void f(void) {\nuintptr_t root_phys = read_cr3() & PTE_ADDR_MASK;\n"
     "kernel_pml4 = (pte_t *)mm_phys_to_hhdm(root_phys);\n}", False),
    ("void f(void) {\nuintptr_t root_phys = read_cr3() & PTE_ADDR_MASK;\n"
     "kernel_pml4 = (pte_t *)root_phys;\n}", True),
    ("void f(void) {\nuintptr_t a = read_cr3() & PTE_ADDR_MASK;\nuintptr_t b = a + 8;\n"
     "p = (pte_t *)b;\n}", True),
    ("void f(void) {\npte_t *pml4 = (pte_t *)mm_phys_to_hhdm(root);\npdpt = (pte_t *)pml4[i];\n}", True),
    ("void f(void) {\npte_t *pml4 = (pte_t *)mm_phys_to_hhdm(root);\n"
     "pdpt = (pte_t *)mm_phys_to_hhdm(pml4[i] & PTE_ADDR_MASK);\n}", False),
    ("void f(void) {\npte_t *pml4 = (pte_t *)mm_phys_to_hhdm(root);\np = (pte_t *)pml4;\n}", False),
    ("void f(void) {\nuint64_t a = e & PTE_ADDR_MASK;\n"
     "uint64_t v = base + a; /* pt-cast-ok: rebased onto the image */\np = (u8 *)v;\n}", False),
    ("void f(void) {\nuint64_t a = e & PTE_ADDR_MASK;\nuint64_t v = base + a; /* pt-cast-ok: */\n"
     "p = (u8 *)v;\n}", True),
    ("p = (u8 *)(e & PTE_ADDR_MASK); /* pt-cast-ok: firmware identity window */", False),
    ("void f(void) {\nuint64_t frame = e & PTE_ADDR_MASK;\n}\n"
     "void g(struct x *frame) {\np = (void *)frame->rip;\nq = (struct x *)frame;\n}", False),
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
    def walk_error(err):
        raise err  # an unreadable directory must fail the scan, not shrink it

    for top in ("src/kernel", "include/kernel"):
        base = root / top
        if not base.is_dir():
            continue
        paths = []
        for dirpath, _dirs, files in os.walk(base, onerror=walk_error):
            paths.extend(Path(dirpath) / f for f in files if f.endswith((".c", ".h")))
        for path in sorted(paths):
            text = path.read_text(encoding="utf-8", errors="strict")
            for line, snippet in findings(text):
                print(f"{path.relative_to(root)}:{line}: {snippet}")
                hits += 1
    return 1 if hits else 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except Exception as exc:  # noqa: BLE001 -- any scan failure must fail the check, not pass it
        print(f"check_pt_cast: scan failed: {exc}", file=sys.stderr)
        sys.exit(3)
