#!/usr/bin/env python3
"""What the sessions of this repository share outside git: where the push lock is, how a small record is read, and
the run's identity record. Read by scripts/push_lock.py, scripts/imports_needs_job.py and the watcher."""
from __future__ import annotations

import errno
import os
import re
import stat
import subprocess
from pathlib import Path

RECORD_MAX = 64 * 1024
_RUN_NAME = re.compile(r"(?!impossible-os-terminal-|impossible-os-watcher$)[A-Za-z0-9_-]{1,64}")   # those are the operator's terminals and the watcher


def state_home() -> Path:
    base = os.environ.get("XDG_STATE_HOME", "")
    if not os.path.isabs(base):                    # the XDG rule: relative is ignored (it would differ per worktree)
        base = os.path.join(os.path.expanduser("~"), ".local", "state")
    return Path(base) / "impossible-os"


def push_lock_path() -> Path:
    """One file for every session. It keeps the place the lane bus gave it, so a checkout from before the lanes
    were removed and one from after still hold each other off."""
    return state_home() / "lanes" / "bus" / "push.lock"


def read_record(path: Path, max_bytes: int = RECORD_MAX) -> bytes:
    """A record's bytes. Anything but a small regular file is an OSError other than FileNotFoundError: a FIFO in its
    place must not hold the reader, and a link to nothing is not an absent record."""
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW | os.O_CLOEXEC)
    with open(fd, "rb") as f:
        st = os.fstat(f.fileno())
        if not stat.S_ISREG(st.st_mode) or st.st_size > max_bytes:
            raise OSError(errno.EINVAL, "not a small regular file", str(path))
        return f.read(max_bytes)


def parse_run_identity(raw: bytes) -> tuple[str, str, str]:
    """(socket, run session, heartbeat session) from a run-identity record, in the one format run-common.sh
    run_load_identity checks: exactly three terminated lines, an absolute socket path, two different session names
    from [A-Za-z0-9_-], neither of them a hands-on terminal's or the watcher's. Anything else is ValueError."""
    try:
        lines = raw.decode("utf-8").split("\n")
    except UnicodeDecodeError:
        lines = []
    if len(lines) != 4 or lines[3] != "" or not lines[0].startswith("/") or "\0" in lines[0] \
            or "\r" in lines[0] or not all(_RUN_NAME.fullmatch(x) for x in lines[1:3]) or lines[1] == lines[2]:
        raise ValueError("not a run identity run.sh writes")
    return lines[0], lines[1], lines[2]


def tmux_absent(r: subprocess.CompletedProcess) -> bool:
    """Whether tmux itself said the server or session is not there. A timeout (125), a permission error or any other
    reply is not absence: the caller cannot tell. The reply must be one of tmux's own diagnostics as a whole line,
    its errno last: a phrase inside a socket path is not one."""
    if r.returncode == 0 or r.returncode == 125:
        return False
    lines = (r.stderr or "").strip().splitlines()
    if len(lines) != 1:
        return False
    line = lines[0]
    return line.startswith(("can't find session: ", "no server running on ", "session not found")) \
        or (line.startswith("error connecting to ") and line.endswith(" (No such file or directory)"))
