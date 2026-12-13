#!/usr/bin/env python3
"""Lane 5's review-debt pile, shared with scripts/lane_bus.py (operator, 2026-12-12; todo/answers.md Q143).

Prints the open `Spawned-by: section N` follow-up sections no other session owns, buildable ones first, one per line
as `<ready|waits> <file> <section> <title>`. Owned elsewhere and left out: rows any track lists (todo/*-plan.md: the
run's focus plan, lane 10's lane test plan, the weekend plan), domain 00 (the machinery, lane 10 and the run), domains
01 to 05 (lane 4's kernel and boot pile, lane 6's drivers and storage pile), the files of helper lanes 7 and 8, and
lane 14's files.
"""
from __future__ import annotations

import importlib.util
import os
import re
import stat
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SEC_SIGN = "\u00a7"
FOLLOW_UP = re.compile(r"^> \*\*Spawned-by:\*\* section\b", re.M)
NEEDS_RE = re.compile(r"^(?:>\s*)?\*\*Needs:\*\*[ \t]*(?P<value>.*?)\s*$", re.M)
FENCE_RE = re.compile(r"^[ \t]*(`{3,}|~{3,})")
REF_RE = re.compile(rf"`(D\d+ T\w+ {SEC_SIGN}\d+)`")
PATH_REF_RE = re.compile(r"^todo/(\d\d)-[^/]+/TODO-([A-Za-z0-9]+)(?:-|\.md$)")
OTHER_DOMAINS = ("00-", "01-", "02-", "03-", "04-", "05-")
OTHER_FILES = ("todo/08-graphics-ui/TODO-17-",                                   # lane 8's inventory pile
               "todo/08-graphics-ui/TODO-01-", "todo/08-graphics-ui/TODO-03-", "todo/08-graphics-ui/TODO-04-",
               "todo/08-graphics-ui/TODO-07-", "todo/09-desktop-shell/TODO-02-", "todo/11-apps/TODO-15-")  # lane 14


def strip_fenced(text: str) -> str:
    """Drop fenced code blocks so documentation examples never look like section metadata."""
    out: list[str] = []
    fence: str | None = None
    for line in (text or "").splitlines():
        m = FENCE_RE.match(line)
        if m:
            tok = m.group(1)
            if fence is None:
                fence = tok
            elif tok[0] == fence[0] and len(tok) >= len(fence) and not line[m.end():].strip():
                fence = None
            continue
        if fence is None:
            out.append(line)
    return "\n".join(out)


def parse_needs(text: str) -> list[str]:
    needs: list[str] = []
    for m in NEEDS_RE.finditer(strip_fenced(text)):
        for raw in m.group("value").split(","):
            tok = raw.strip().strip("`")
            if tok and tok.lower() != "none" and tok not in needs:
                needs.append(tok)
    return needs


def tracked_refs(root: Path = ROOT) -> set[str]:
    """Every section ref listed by any track plan (todo/*-plan.md other than implementation-plan.md).
    Raises OSError if a track plan is unreadable or not a regular file."""
    tracked: set[str] = set()
    todo_dir = root / "todo"
    if not todo_dir.is_dir():
        return tracked
    for track in sorted(todo_dir.glob("*-plan.md")):
        if track.name != "implementation-plan.md":
            fd = os.open(track, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
            try:
                if not stat.S_ISREG(os.fstat(fd).st_mode):
                    raise OSError(f"{track} is not a regular file")
                with os.fdopen(fd, "r", encoding="utf-8") as fh:
                    fd = -1
                    tracked |= set(REF_RE.findall(fh.read()))
            finally:
                if fd >= 0:
                    os.close(fd)
    return tracked


def todo_ref(todo_file: str, section: int) -> str | None:
    """Turn a relative todo path and section number into its track ref key."""
    m = PATH_REF_RE.match(todo_file)
    return f"D{m.group(1)} T{m.group(2)} {SEC_SIGN}{section}" if m else None


def is_excluded_path(todo_file: str) -> bool:
    """True when TODO_FILE lies in a domain or file owned outside lane 5."""
    parts = todo_file.split("/")
    if len(parts) < 2:
        return True
    return parts[1].startswith(OTHER_DOMAINS) or todo_file.startswith(OTHER_FILES)


def is_debt_section(todo_file: str, section: int, text: str, tracked: set[str],
                    needs: list[str] | None = None) -> bool:
    """True when (TODO_FILE, SECTION) with body TEXT belongs to lane 5's review-debt pile."""
    if is_excluded_path(todo_file):
        return False
    ref = todo_ref(todo_file, section)
    if ref and ref in tracked:
        return False
    eff_needs = list(needs) if needs is not None else parse_needs(text)
    if eff_needs:
        return False
    return bool(FOLLOW_UP.search(strip_fenced(text)))


def _plan():
    spec = importlib.util.spec_from_file_location("todo_plan", ROOT / "scripts" / "todo-plan.py")
    mod = importlib.util.module_from_spec(spec)
    sys.modules["todo_plan"] = mod
    spec.loader.exec_module(mod)
    return mod


def pile(root: Path = ROOT) -> list[tuple[bool, str, int, str]]:
    tp = _plan()
    tracked = tracked_refs(root)
    out = []
    for ref, s in tp.load_sections(root).items():
        path = str(s.path)
        if s.box == "x" or ref in tracked or is_excluded_path(path) or s.needs:
            continue
        body = re.search(rf"^## {s.n}\. .*?(?=^## |\Z)", (root / path).read_text(encoding="utf-8"), re.M | re.S)
        if body and FOLLOW_UP.search(strip_fenced(body.group(0))):
            out.append((tp.buildable(s), path, s.n, s.title))
    return sorted(out, key=lambda r: (not r[0], r[1], r[2]))


if __name__ == "__main__":
    for ready, path, n, title in pile():
        print(f"{'ready' if ready else 'waits'} {path} {n} {title}")
