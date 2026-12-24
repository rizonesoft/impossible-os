#!/usr/bin/env python3
"""Run a test suite in a temporary folder of its own, and fail it when it leaves something behind there.

    python3 scripts/clean_tmp.py <command> [args...]

Tests that made folders in /tmp and never removed them had filled the disk with 122 GB in 140,000 entries by
2026-12-24. The folder is TMPDIR for the suite and for everything it starts. It is removed in every case; what was still
in it at the end is named, and a suite that passed but left something exits 1. The suite's own failure keeps its code.

A test module started by hand has no such parent. One whose tests make many folders calls `own()` at its top: all it
makes, and all its children make, goes into one folder that is removed when the interpreter ends.
"""

from __future__ import annotations

import atexit
import os
import pathlib
import shutil
import signal
import subprocess
import sys
import tempfile

SHOWN = 8


def leftovers(folder: pathlib.Path) -> str:
    """What a suite left in FOLDER as one message, or "" for nothing. pytest keeps the tmp_path folders of its last
    three runs by design, in one folder of its own: that is no test's."""
    names = sorted(p.name for p in folder.iterdir() if not p.name.startswith("pytest-of-"))
    if not names:
        return ""
    more = f" and {len(names) - SHOWN} more" if len(names) > SHOWN else ""
    return f"left {len(names)} in its temporary folder: {', '.join(names[:SHOWN])}{more}"


def remove(folder: pathlib.Path) -> None:
    """Remove FOLDER whole, folders a test made read-only included."""
    for root, dirs, _files in os.walk(folder):
        for d in dirs:
            path = os.path.join(root, d)
            if not os.path.islink(path):
                os.chmod(path, 0o700)
    shutil.rmtree(folder, ignore_errors=True)


def own() -> pathlib.Path:
    """Give this interpreter and its children one temporary folder, removed when it ends, failed tests or not."""
    folder, maker = pathlib.Path(tempfile.mkdtemp(prefix="suite-")), os.getpid()
    tempfile.tempdir = os.environ["TMPDIR"] = str(folder)
    atexit.register(lambda: remove(folder) if os.getpid() == maker else None)   # a forked child leaves it alone
    return folder


def main(argv: list[str]) -> int:
    if not argv:
        print("usage: clean_tmp.py <command> [args...]", file=sys.stderr)
        return 2
    folder = pathlib.Path(tempfile.mkdtemp(prefix="suite-"))
    child: subprocess.Popen | None = None

    def stop(signum: int, _frame: object) -> None:
        if child and child.poll() is None:
            child.send_signal(signum)

    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, stop)
    try:
        child = subprocess.Popen(argv, env={**os.environ, "TMPDIR": str(folder)})
        rc = child.wait()  # deadline: whoever started this suite holds its time limit
        left = leftovers(folder)
        if left:
            print(f"clean-tmp: {left}", flush=True)
        return 128 - rc if rc < 0 else rc or int(bool(left))
    finally:
        remove(folder)


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
