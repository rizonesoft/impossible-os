#!/usr/bin/env python3
"""The retired scripted integrator: only its `push-lock` verb is left, forwarding to scripts/push_lock.py.

The integrator was removed by the three-lane system (docs/specs/2026-12-14-three-lane-simplification-design.md; its
code is in git history before this commit). Sessions started on an older checkout still push with
`python3 scripts/overnight/integrate.py push-lock -- <command>`; this forwards them to the same lock, the same
<lane bus>/push.lock, until every live session has rebased. Every other verb is refused.
"""
from __future__ import annotations

import os
import sys
from pathlib import Path

LOCK = Path(__file__).resolve().parents[1] / "push_lock.py"


def main(argv: list[str]) -> int:
    if argv[:1] != ["push-lock"]:
        print("integrate: the scripted integrator is retired; only `push-lock` is left, which forwards to "
              "scripts/push_lock.py", file=sys.stderr)
        return 2
    rest = argv[1:]
    os.execv(sys.executable, [sys.executable, str(LOCK), *(rest[1:] if rest[:1] == ["--"] else rest)])
    return 2   # not reached


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
