#!/usr/bin/env python3
"""Check 45: no pointer cast applied straight to a page-table entry or CR3.

A page-table entry and CR3 hold PHYSICAL addresses. Casting one to a pointer
dereferences a physical address as if it were virtual, which works only while
low memory is identity-mapped and faults once the kernel runs from the high
half. Every such read goes through mm_phys_to_hhdm() or pt_walk() instead.

WHAT THIS CHECK JUDGES: the cast's own operand, and nothing else. It strips
comments, finds every pointer cast (multiword types too), steps over integer
casts between the cast and its value, and reads the operand (a parenthesised
group, or a name with its member, index and call suffixes). The cast is
refused when the value of that operand is, by its own text:

- a masked entry (PTE_ADDR_MASK) or CR3 (a read_cr3*() accessor, or a name
  containing "cr3") outside a call to mm_phys_to_hhdm() or pt_walk();
- an indexed read of a page-table view: a name declared `pte_t *` at file
  scope or in the cast's own function (its parameters and locals, every
  declarator of a `pte_t *a, *b` list), or the result of mm_phys_to_hhdm() or
  pt_walk(), grouped or pointer-cast or not. An indexed read is an ENTRY;
  `&view[i]`, the slot's address, is not a read and is not judged.

In a conditional operand only the branches count, at any depth, since the
condition never supplies the value. A cast split across lines is caught.

WHAT IT DOES NOT JUDGE, by design (todo/answers.md Q103): a physical value
that reaches the cast through a local, a helper, a macro or a struct. A text
scan cannot follow values through control flow without a compiler front end,
and three review rounds of a per-function dataflow layer showed it. That class
is closed at run time instead: once the identity map is retired (TODO-33
section 5, with the identity-map-disabled walker test in section 7), every
dereference of a physical address faults, whatever path it took.

Usage: check_pt_cast.py [--selftest] [ROOT]
Exit 0 clean, 1 findings (printed as file:line: text), 2 selftest failure,
3 the scan itself failed (an unreadable file or directory, or a missing
src/kernel or include/kernel under ROOT).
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
VIEW_TYPE_RE = re.compile(r"\bpte_t\b")
DECLARATOR_RE = re.compile(r"^\s*\*+\s*(?:const\s+)?([A-Za-z_]\w*)")
# A redundant group around a bare name, not a call's argument list.
GROUPED_NAME_RE = re.compile(r"(?<![\w\])\]])\(\s*([A-Za-z_]\w*)\s*\)")
# What a converted view becomes once its call is removed from an expression.
VIEW_TOKEN = "__pt_view__"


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
    """Index just past the group that opens at text[i] (`(` or `[`), or len(text)."""
    depth = 0
    for j in range(i, len(text)):
        if text[j] in "([":
            depth += 1
        elif text[j] in ")]":
            depth -= 1
            if depth == 0:
                return j + 1
    return len(text)


def without_safe_calls(expr: str) -> str:
    """Replace every mm_phys_to_hhdm(...) and pt_walk(...) call with a view token:
    the call's argument is translated, but its result is still a table view."""
    while True:
        m = SAFE_CALL_RE.search(expr)
        if not m:
            return expr
        end = balanced(expr, m.end() - 1)
        expr = expr[: m.start()] + VIEW_TOKEN + expr[end:]


def operand(text: str, i: int) -> str:
    """The cast operand at text[i], past any integer casts: a parenthesised group,
    or a name with its member, index and call suffixes."""
    while True:
        m = INT_CAST_RE.match(text, i)
        if not m:
            break
        i = m.end()
    if i < len(text) and text[i] == "(":
        j = balanced(text, i)
    else:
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
            j = balanced(text, k)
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


def view_names(clean: str, lo: int, hi: int):
    """Names declared `pte_t *` in clean[lo:hi]. In a parameter list each comma
    starts a new declaration, so only the first declarator after `pte_t` is
    one; in a statement every declarator up to the `;` is."""
    names = set()
    for m in VIEW_TYPE_RE.finditer(clean, lo, hi):
        depth, seg_start, j, segs = 0, m.end(), m.end(), []
        while j < hi:
            c = clean[j]
            if c in "([{":
                depth += 1
            elif c in ")]}":
                if depth == 0:
                    segs.append(clean[seg_start:j])
                    segs = segs[:1]  # a parameter: one declarator
                    break
                depth -= 1
            elif c == ";" and depth == 0:
                segs.append(clean[seg_start:j])
                break
            elif c == "," and depth == 0:
                segs.append(clean[seg_start:j])
                seg_start = j + 1
            j += 1
        for seg in segs:
            d = DECLARATOR_RE.match(seg.split("=", 1)[0])
            if d:
                names.add(d.group(1))
    return names


def is_raw(op: str, views) -> bool:
    """True when the operand's own text yields a physical address."""
    v = value_part(without_safe_calls(op))
    if RAW_RE.search(v):
        return True
    v = CAST_RE.sub(" ", v)
    while True:
        collapsed = GROUPED_NAME_RE.sub(r" \1", v)
        if collapsed == v:
            break
        v = collapsed
    for m in IDENT_RE.finditer(v):
        name = m.group(0)
        if name != VIEW_TOKEN and name not in views:
            continue
        if re.search(r"(?:->|\.)\s*$", v[: m.start()]):
            continue  # a member that shares the name, not the view
        if re.search(r"&\s*$", v[: m.start()]):
            continue  # &view[i] is the slot's address, not its entry
        if re.match(r"\s*\[", v[m.end():]):
            return True
    return False


def findings(text: str):
    """(line, snippet) for each refused cast in one file's text."""
    clean = strip_comments(text)
    spans, depth, start = [], 0, 0
    for j, c in enumerate(clean):
        if c == "{":
            if depth == 0:
                start = j
            depth += 1
        elif c == "}" and depth > 0:
            depth -= 1
            if depth == 0:
                spans.append((start, j + 1))
    # File scope: the text outside every top-level body, minus each body's
    # own signature (its parameters belong to that body).
    sig_lo, scopes, file_views, prev = [], [], set(), 0
    for lo, hi in spans:
        sig = max(prev, clean.rfind(";", prev, lo) + 1, clean.rfind("}", prev, lo) + 1)
        file_views |= view_names(clean, prev, sig)
        scopes.append((sig, lo, hi))
        prev = hi
    file_views |= view_names(clean, prev, len(clean))
    cache = {}
    for m in CAST_RE.finditer(clean):
        k = next((i for i, (_, lo, hi) in enumerate(scopes) if lo <= m.start() < hi), None)
        if k not in cache:
            cache[k] = file_views if k is None else file_views | view_names(clean, scopes[k][0], scopes[k][2])
        op = operand(clean, m.end())
        if op and is_raw(op, cache[k]):
            line = clean.count("\n", 0, m.start()) + 1
            snippet = " ".join((clean[m.start(): m.end()] + op).split())
            yield line, snippet


SELFTEST = [
    # Masked entries and CR3, in every cast spelling.
    ("pt = (uint64_t *)(pd[i] & PTE_ADDR_MASK);", True),
    ("pml4 = (pte_t *)(uintptr_t)(read_cr3() & PTE_ADDR_MASK);", True),
    ("pml4 = (uint64_t *)read_cr3();", True),
    ("pt = (uint64_t *)\n        (pd[i]\n         & PTE_ADDR_MASK);", True),
    ("pml4 = (uint64_t *)cr3;", True),
    ("pml4 = (uint64_t *)read_cr3_raw();", True),
    ("pml4 = (uint64_t *)e->cr3;", True),
    ("pml4 = (unsigned long *)read_cr3();", True),
    ("pt = (pte_t *)(uint64_t)(entry & PTE_ADDR_MASK);", True),
    ("pt = (const volatile pte_t *)(uintptr_t)(unsigned long)(e & PTE_ADDR_MASK);", True),
    # Translated forms and non-pointer casts pass.
    ("pt = (pte_t *)mm_phys_to_hhdm(pd[i] & PTE_ADDR_MASK);", False),
    ("pt = (pte_t *)(mm_phys_to_hhdm(pd[i] & PTE_ADDR_MASK));", False),
    ("pml4 = (uint64_t *)mm_phys_to_hhdm(cr3);", False),
    ("phys = (uintptr_t)(pte & PTE_ADDR_MASK);", False),
    ("/* (uint64_t *)(e & PTE_ADDR_MASK) */ x = 0;", False),
    # Conditionals: only the branches supply the value, at any depth.
    ("pt = (pte_t *)(read_cr3() == root_phys ? current_view : other_view);", False),
    ("pt = (pte_t *)((read_cr3() == root_phys ? current_view : other_view));", False),
    ("pt = (pte_t *)(a ? (b ? v1 : v2) : (c ? v3 : v4));", False),
    ("pt = (pte_t *)(use_view ? view : (e & PTE_ADDR_MASK));", True),
    ("pt = (pte_t *)(a ? (b ? v1 : (e & PTE_ADDR_MASK)) : v4);", True),
    # Indexed reads of a page-table view are entries; the view itself and a
    # slot's address are not.
    ("static pte_t *kernel_pml4;\nvoid f(void) {\np = (pte_t *)kernel_pml4[0];\n}", True),
    ("static pte_t *kernel_pml4;\nvoid f(void) {\n"
     "p = (pte_t *)mm_phys_to_hhdm(kernel_pml4[0] & PTE_ADDR_MASK);\n}", False),
    ("pte_t *get(pte_t *table, int index) {\nreturn (pte_t *)table[index];\n}", True),
    ("pte_t *get(pte_t *table, int index) {\nreturn (pte_t *)table;\n}", False),
    ("void f(pte_t *pt) {\nslot = (volatile uint64_t *)&pt[i];\n}", False),
    ("p = (pte_t *)pt_walk(root)[index];", True),
    ("p = (pte_t *)mm_phys_to_hhdm(root)[index];", True),
    ("p = (pte_t *)pt_walk(root);", False),
    ("void g(struct frame *f) {\np = (void *)f->rip;\n}", False),
    ("void w(void) {\npte_t *kern_pdpt, *kern_pd;\np = (pte_t *)kern_pd[i];\n}", True),
    ("void w(void) {\npte_t *kern_pdpt = x, *kern_pd = y;\np = (pte_t *)kern_pd[i];\n}", True),
    ("void w(pte_t *t, int *n) {\np = (pte_t *)n[i];\n}", False),
    ("p = (pte_t *)((pte_t *)mm_phys_to_hhdm(root))[i];", True),
    ("p = (pte_t *)((pte_t *)mm_phys_to_hhdm(root));", False),
    ("void f(pte_t *slots) {\n}\nvoid g(void **slots) {\np = (char *)slots[i];\n}", False),
    ("void f(pte_t *slots) {\np = (pte_t *)slots[i];\n}", True),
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
            raise FileNotFoundError(f"{base} is not a directory; nothing to scan")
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
