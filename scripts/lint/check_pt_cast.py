#!/usr/bin/env python3
"""Check 45: no pointer cast applied straight to a page-table entry or CR3.

A page-table entry and CR3 hold PHYSICAL addresses. Casting one to a pointer
dereferences a physical address as if it were virtual, which works only while
low memory is identity-mapped and faults once the kernel runs from the high
half. Every such read goes through mm_phys_to_hhdm() or pt_walk() instead.

WHAT THIS CHECK JUDGES: the cast's own operand, by its tokens, and nothing
else. It strips comments, finds every pointer cast (multiword types too),
steps over integer casts between the cast and its value, and reads the operand
(a parenthesised group, or a name with its member, index and call suffixes).
The cast is refused when the value of that operand names a masked entry
(PTE_ADDR_MASK) or CR3 (a call or a name containing "cr3", read_cr3() and
read_cr3_raw() among them). A call to any other function is opaque: its
arguments do not supply the cast's value, so mm_phys_to_hhdm(e & PTE_ADDR_MASK)
and memcpy(dst, &cr3, n) both pass. In a conditional operand only the branches
count, at any depth. A cast split across lines is caught.

WHAT IT DOES NOT JUDGE, by design (todo/answers.md Q103): anything that needs
types or data flow. A physical value that reaches the cast through a local, a
helper, a macro or a struct, and an entry read by indexing a page-table view
(`(pte_t *)table[i]`), are not judged. Review rounds 3 to 6 showed that a text
scan cannot classify either without a compiler front end: a dataflow layer and
then a view-type layer each drew their findings in their own code. That class
is closed at run time instead: once the identity map is retired (TODO-33
section 5, with the identity-map-disabled walker test in section 7), every
dereference of a physical address faults, whatever path it took.

Usage: check_pt_cast.py [--selftest] [--staged] [ROOT]
--staged reads every source from the index, not the working tree, so the
commit gate judges exactly what is being committed (the rule Checks 10/11
follow): a staged cast with a later unstaged fix is refused, and an unstaged
cast beside a clean index does not block.
Exit 0 clean, 1 findings (printed as file:line: text), 2 selftest failure,
3 the scan itself failed (an unreadable file or directory, or a missing
src/kernel or include/kernel under ROOT).
"""

import os
import re
import subprocess
import sys
from pathlib import Path

# A pointer cast: (T *), (const T **), and a pointer to an array, (T (*)[N]).
CAST_RE = re.compile(
    r"\(\s*(?:[A-Za-z_]\w*\s+)*[A-Za-z_]\w*\s*"
    r"(?:(?:\*\s*(?:(?:const|volatile|restrict)\b\s*)*)+|\(\s*\*+\s*\)\s*(?:\[[^\]]*\]\s*)+)\s*\)\s*"
)
# Unary address-of on a name: its value is the storage's address, not the name's.
ADDR_OF_RE = re.compile(
    r"(?:^|(?<=[(,?:=+\-*/|^!~<>]))\s*&\s*[A-Za-z_]\w*"
    r"(?:\s*(?:->|\.)\s*[A-Za-z_]\w*|\s*\[[^\]]*\])*"
)
# An integer cast between the pointer cast and its value: (uintptr_t), (uint64_t),
# (unsigned long) and the like. A parenthesised NAME such as (cr3) is not one.
INT_CAST_RE = re.compile(
    r"\(\s*(?:(?:const|volatile|unsigned|signed|long|short|int|char)\s+)*"
    r"(?:[A-Za-z_]\w*_t|unsigned|signed|long|short|int|char)\s*\)\s*"
)
CALL_RE = re.compile(r"\b([A-Za-z_]\w*)\s*\(")
RAW_RE = re.compile(r"\b(?:TEST_)?PTE_ADDR_MASK\b|\b\w*cr3\w*\b")
IDENT_RE = re.compile(r"[A-Za-z_]\w*")
SUFFIX_RE = re.compile(r"\s*(?:->|\.)\s*[A-Za-z_]\w*")
OPAQUE = "__call__"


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


def opaque_calls(expr: str) -> str:
    """Replace every call whose name does not contain "cr3" with an opaque token:
    a helper's arguments never supply the cast's value. A CR3 accessor's call
    keeps its name, which is what marks it raw."""
    pos = 0
    while True:
        m = CALL_RE.search(expr, pos)
        if not m:
            return expr
        if "cr3" in m.group(1):
            pos = m.end()
            continue
        end = balanced(expr, m.end() - 1)
        expr = expr[: m.start()] + OPAQUE + expr[end:]
        pos = m.start() + len(OPAQUE)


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


def has_top_level_question(expr: str) -> bool:
    depth = 0
    for c in expr:
        if c in "([":
            depth += 1
        elif c in ")]":
            depth -= 1
        elif c == "?" and depth == 0:
            return True
    return False


def branches_inside(expr: str) -> str:
    """Rewrite every parenthesised conditional inside expr to its branches, so a
    conditional nested in a larger operand ((c ? a : b) + off) loses its
    condition too. Groups are visited last-opened first, so inner ones go first."""
    i = len(expr)
    while True:
        i = expr.rfind("(", 0, i)
        if i < 0:
            return expr
        end = balanced(expr, i)
        inner = expr[i + 1: end - 1]
        if has_top_level_question(inner):
            expr = expr[:i] + "(" + value_part(inner) + ")" + expr[end:]


def opaque_subscripts(expr: str) -> str:
    """Replace every subscript with an opaque index: an index selects the value
    and never supplies it, so views[read_cr3() == r ? 0 : 1] is judged by
    `views` alone."""
    i = 0
    while True:
        i = expr.find("[", i)
        if i < 0:
            return expr
        end = balanced(expr, i)
        expr = expr[:i] + "[" + OPAQUE + "]" + expr[end:]
        i += len(OPAQUE) + 2


def is_raw(op: str) -> bool:
    """True when the operand's own tokens name a masked entry or CR3."""
    v = branches_inside(opaque_subscripts(opaque_calls(op)))
    v = ADDR_OF_RE.sub(" " + OPAQUE, value_part(v))
    return bool(RAW_RE.search(v))


def splice(text: str):
    """C translation phase 2: drop every backslash-newline before anything is
    lexed, so a string or a cast continued across lines reads as one line.
    Returns the spliced text and the spliced offsets where a newline was
    removed, to map a position back to its physical line."""
    out, removed, i = [], [], 0
    while True:
        j = text.find("\\\n", i)
        if j < 0:
            out.append(text[i:])
            return "".join(out), removed
        out.append(text[i:j])
        removed.append(sum(len(p) for p in out))
        i = j + 2


def findings(text: str):
    """(line, snippet) for each refused cast in one file's text."""
    # Universal newlines first, as the working-tree read already does, so a
    # staged CRLF blob splices and numbers its lines the same way.
    spliced, removed = splice(text.replace("\r\n", "\n").replace("\r", "\n"))
    if "cr3" not in spliced and "PTE_ADDR_MASK" not in spliced:
        return  # RAW_RE cannot match; checked after splicing so a split marker still counts
    clean = strip_comments(spliced)
    for m in CAST_RE.finditer(clean):
        op = operand(clean, m.end())
        if op and is_raw(op):
            line = clean.count("\n", 0, m.start()) + 1 + sum(1 for r in removed if r <= m.start())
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
    # A pointer to an array is a pointer cast too.
    ("p = (uint64_t (*)[512])read_cr3();", True),
    ("p = (uint64_t (*)[512])mm_phys_to_hhdm(read_cr3());", False),
    # A conditional nested in a larger operand still loses its condition.
    ("p = (char *)((read_cr3() == root ? v1 : v2) + offset);", False),
    ("p = (char *)((read_cr3() == root ? v1 : (e & PTE_ADDR_MASK)) + offset);", True),
    # The address of a CR3 snapshot is its storage, not CR3.
    ("p = (void *)(&cr3);", False),
    ("p = (void *)&cr3;", False),
    ("p = (void *)(&s->saved_cr3);", False),
    ("p = (void *)(cr3);", True),
    # Qualifiers between pointer levels; subscripts; spliced lines.
    ("p = (void *const *)read_cr3();", True),
    ("p = (void *const *)mm_phys_to_hhdm(read_cr3());", False),
    ("p = (pte_t *)views[read_cr3() == root ? 0 : 1];", False),
    ("p = (pte_t *)cr3_views[i];", True),
    ("#define ROOT() ((pte_t *) \\\n    read_cr3())", True),
    ("#define ROOT() ((pte_t *) \\\n    mm_phys_to_hhdm(read_cr3()))", False),
    ("#define ROOT() ((pte_t *) \\\r\n    read_cr3())", True),
    ("p = (void *)read_c\\\nr3();", True),
    ('msg = "a (void *)read_cr3() \\\n still the string";', False),
    ('msg = "first \\\n second"; p = (void *)read_cr3();', True),
    ("p = (void *)(present ? &states[cpu].cr3 : NULL);", False),
    ("p = (void *)(present ? states[cpu].cr3 : NULL);", True),
    # Another helper's arguments are opaque; a CR3 accessor's name is not.
    ("p = (char *)memcpy(dst, &cr3, sizeof(cr3));", False),
    ("p = (void *)vmm_get_kernel_cr3();", True),
    ("p = (void *)lookup(e & PTE_ADDR_MASK);", False),
    ("void g(struct frame *f) {\np = (void *)f->rip;\n}", False),
]


def selftest() -> int:
    bad = 0
    for src, want in SELFTEST:
        got = any(True for _ in findings(src))
        if got != want:
            print(f"check_pt_cast selftest: {'missed' if want else 'false hit'}: {src!r}")
            bad += 1
    return 2 if bad else 0


TOPS = ("src/kernel", "include/kernel")
# Every kernel C source: a .inc fragment is compiled through its includer
# (include/kernel/firmware_quirks_parse.inc through firmware_quirks.c).
SOURCE_SUFFIXES = (".c", ".h", ".inc")
GIT_TIMEOUT = 120  # deadline: the commit gate; a hung git fails the scan


def worktree_sources(root: Path):
    """(relpath, text) for every .c and .h under the kernel trees on disk."""

    def walk_error(err):
        raise err  # an unreadable directory must fail the scan, not shrink it

    for top in TOPS:
        base = root / top
        if not base.is_dir():
            raise FileNotFoundError(f"{base} is not a directory; nothing to scan")
        paths = []
        for dirpath, _dirs, files in os.walk(base, onerror=walk_error):
            paths.extend(Path(dirpath) / f for f in files if f.endswith(SOURCE_SUFFIXES))
        if not paths:
            raise FileNotFoundError(f"{base} holds no C source; nothing to scan")
        for path in sorted(paths):
            yield str(path.relative_to(root)), path.read_text(encoding="utf-8", errors="strict")


def staged_sources(root: Path):
    """(relpath, text) for every .c and .h under the kernel trees in the index."""
    # --no-replace-objects: a local replacement ref must not change which bytes
    # the commit is judged by; the commit records the original blob.
    git = ["git", "--no-replace-objects", "-C", str(root)]
    ls = subprocess.run(
        [*git, "ls-files", "-s", "-z", "--", *TOPS],
        capture_output=True, check=True, timeout=GIT_TIMEOUT,
    ).stdout.decode("utf-8", errors="strict")
    entries = {}
    for rec in filter(None, ls.split("\0")):
        meta, path = rec.split("\t", 1)
        mode, sha, stage = meta.split()
        if stage != "0":
            raise RuntimeError(f"{path} is unmerged in the index; nothing to judge")
        if not path.endswith(SOURCE_SUFFIXES):
            continue
        if mode not in ("100644", "100755"):
            # A symlink's blob is its target's NAME; the compiler reads the
            # target. Same refusal as todo_fence.staged_docs.
            raise RuntimeError(f"{path} is a non-regular index entry (mode {mode}); nothing to judge")
        entries[path] = sha
    for top in TOPS:
        if not any(p.startswith(top + "/") for p in entries):
            raise FileNotFoundError(f"the index holds no C source under {top}; nothing to scan")
    paths = sorted(entries)
    batch = subprocess.run(
        [*git, "cat-file", "--batch"],
        input="".join(entries[p] + "\n" for p in paths).encode(),
        capture_output=True, check=True, timeout=GIT_TIMEOUT,
    ).stdout
    pos = 0
    for path in paths:
        nl = batch.index(b"\n", pos)
        sha, kind, size = batch[pos:nl].decode().split()
        if kind != "blob" or sha != entries[path]:
            raise RuntimeError(f"cat-file returned {kind} {sha} for {path}")
        start = nl + 1
        end = start + int(size)
        yield path, batch[start:end].decode("utf-8", errors="strict")
        pos = end + 1


def main(argv) -> int:
    if "--selftest" in argv:
        return selftest()
    args = [a for a in argv if not a.startswith("--")]
    root = Path(args[0]) if args else Path(__file__).resolve().parents[2]
    sources = staged_sources(root) if "--staged" in argv else worktree_sources(root)
    hits = 0
    for rel, text in sources:
        for line, snippet in findings(text):
            print(f"{rel}:{line}: {snippet}")
            hits += 1
    return 1 if hits else 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except Exception as exc:  # noqa: BLE001 -- any scan failure must fail the check, not pass it
        print(f"check_pt_cast: scan failed: {exc}", file=sys.stderr)
        sys.exit(3)
