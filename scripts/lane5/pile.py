#!/usr/bin/env python3
"""Lane 5's review-debt pile, for the Codex session beside the run (operator, 2026-12-12; todo/answers.md Q143).

Prints the open `Spawned-by: section N` follow-up sections no other session owns, buildable ones first, one per line
as `<ready|waits> <file> <section> <title>`. Owned elsewhere and left out: rows any track lists (todo/*-plan.md: the
run's focus plan, lane 10's lane test plan, the weekend plan), domain 00 (the machinery, lane 10 and the run), domains
01 to 05 (lane 4's kernel and boot pile, lane 6's drivers and storage pile), the files of helper lanes 7 and 8, and
lane 14's files.
"""
from __future__ import annotations

import importlib.util
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FOLLOW_UP = re.compile(r"^> \*\*Spawned-by:\*\* section\b", re.M)
OTHER_DOMAINS = ("00-", "01-", "02-", "03-", "04-", "05-")
OTHER_FILES = ("todo/08-graphics-ui/TODO-17-",                                   # lane 8's inventory pile
               "todo/08-graphics-ui/TODO-01-", "todo/08-graphics-ui/TODO-03-", "todo/08-graphics-ui/TODO-04-",
               "todo/08-graphics-ui/TODO-07-", "todo/09-desktop-shell/TODO-02-", "todo/11-apps/TODO-15-")  # lane 14


def _plan():
    spec = importlib.util.spec_from_file_location("todo_plan", ROOT / "scripts" / "todo-plan.py")
    mod = importlib.util.module_from_spec(spec)
    sys.modules["todo_plan"] = mod
    spec.loader.exec_module(mod)
    return mod


def pile(root: Path = ROOT) -> list[tuple[bool, str, int, str]]:
    tp = _plan()
    tracked = set()
    for track in (root / "todo").glob("*-plan.md"):
        if track.name != "implementation-plan.md":
            tracked |= set(re.findall(r"`(D\d+ T\w+ §\d+)`", track.read_text(encoding="utf-8")))
    out = []
    for ref, s in tp.load_sections(root).items():
        path = str(s.path)
        if s.box == "x" or ref in tracked or path.split("/")[1].startswith(OTHER_DOMAINS) \
                or path.startswith(OTHER_FILES):
            continue
        body = re.search(rf"^## {s.n}\. .*?(?=^## |\Z)", (root / path).read_text(encoding="utf-8"), re.M | re.S)
        if body and FOLLOW_UP.search(body.group(0)):
            out.append((tp.buildable(s), path, s.n, s.title))
    return sorted(out, key=lambda r: (not r[0], r[1], r[2]))


if __name__ == "__main__":
    for ready, path, n, title in pile():
        print(f"{'ready' if ready else 'waits'} {path} {n} {title}")
