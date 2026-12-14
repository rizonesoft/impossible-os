#!/usr/bin/env python3
"""The lane bus push lock: one push to main at a time, for every session (main, the worker lanes, the manual lanes).

    python3 scripts/push_lock.py -- bash -c 'git fetch -q origin && git rebase -q origin/main && git push origin HEAD:main'

The command runs holding an exclusive flock on <lane bus>/push.lock, which it inherits, so the lock lasts while any
of it runs; it is stopped with its whole process group after PUSH_SECS. `.githooks/pre-push` refuses a manual lane's
push made outside it (`lanes.py check-push-lock`). Taken out of the retired scripted integrator (the three-lane simplification, docs/specs/2026-12-14-three-lane-simplification-design.md),
whose `integrate.py push-lock` it replaces; the lock file is the same, so either holds off the other.
"""
from __future__ import annotations

import contextlib
import fcntl
import os
import signal
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import lanes  # noqa: E402

EXIT_REFUSED = 3
EXIT_PUSH_TIMEOUT = 124      # the locked command ran past PUSH_SECS and its group was stopped (timeout's own code)
PUSH_LOCK = "push.lock"      # in the bus directory: one push to main at a time
PUSH_SECS = 3600             # the pre-push gates (the CI-parity suite among them) run before the push
LOCK_POLL = 1.0
GROUP_GRACE = 2.0            # seconds a finished command's group has to empty
LOCK_BOUND_SLACK = 5.0       # how much longer the wrapper waits on the lock-bound command than its bound
STOP_SIGNALS = {signal.SIGINT, signal.SIGTERM}


class Refused(Exception):
    """The lock cannot be taken or the command cannot be bound."""


_LOCK_SUPERVISOR = (
    "import os, signal, subprocess, sys, time\n"
    "secs = float(sys.argv[1])\n"
    "pgid, me = os.getpgrp(), os.getpid()\n"
    "if pgid != me:\n"
    "    os.setpgrp()\n"
    "    pgid = me\n"
    "def _kill_peers():\n"
    "    end = time.monotonic() + 0.5\n"
    "    while True:\n"
    "        peers = []\n"
    "        for name in os.listdir('/proc'):\n"
    "            if not name.isdigit():\n"
    "                continue\n"
    "            pid = int(name)\n"
    "            if pid == me:\n"
    "                continue\n"
    "            try:\n"
    "                st = open(f'/proc/{pid}/stat', 'rb').read()\n"
    "                rp = st.rfind(b')')\n"
    "                parts = st[rp + 2:].split() if rp > 0 else ()\n"
    "                if len(parts) >= 3 and parts[0] != b'Z' and int(parts[2]) == pgid:\n"
    "                    peers.append(pid)\n"
    "            except (OSError, ValueError, IndexError):\n"
    "                pass\n"
    "        if not peers:\n"
    "            break\n"
    "        for pid in peers:\n"
    "            try:\n"
    "                os.kill(pid, signal.SIGKILL)\n"
    "            except ProcessLookupError:\n"
    "                pass\n"
    "        if time.monotonic() >= end:\n"
    "            break\n"
    "        time.sleep(0.02)\n"
    "def _on_sig(signum, _frame):\n"
    "    raise SystemExit(128 + signum)\n"
    "for _s in (signal.SIGTERM, signal.SIGINT):\n"
    "    signal.signal(_s, _on_sig)\n"
    "p = subprocess.Popen(sys.argv[2:], close_fds=False)\n"
    "rc = 124\n"
    "try:\n"
    "    rc = p.wait(timeout=secs)\n"
    "except subprocess.TimeoutExpired:\n"
    "    os.killpg(0, signal.SIGKILL)\n"
    "    rc = 124\n"
    "except SystemExit as _exc:\n"
    "    rc = int(_exc.code) if isinstance(_exc.code, int) else 143\n"
    "finally:\n"
    "    signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGTERM, signal.SIGINT})\n"
    "    _kill_peers()\n"
    "sys.exit(128 - rc if rc < 0 else rc)\n"
)


def lock_bound(argv: list[str], secs: float) -> list[str]:
    """`argv` run under a surviving Python group supervisor in the SAME process group (no separate session),
    for a command that holds the push lock: an outer `os.killpg(proc.pid, SIGKILL)` kills the supervisor,
    the direct child, and every grandchild atomically; if the outer wrapper is killed, the supervisor enforces
    `secs` via `os.killpg(0, SIGKILL)` and kills any lock-holding peer processes in its group when the direct
    child exits early."""
    return [sys.executable, "-c", _LOCK_SUPERVISOR, f"{secs:g}", *argv]


def lock_bound_expired(rc: int) -> bool:
    """Whether a lock-bound command's exit status is its deadline: timeout's own 124, or the SIGKILL it sends
    its group, itself included."""
    return rc in (EXIT_PUSH_TIMEOUT, -signal.SIGKILL, 128 + signal.SIGKILL)


def _group_gone(pgid: int, grace: float, proc: subprocess.Popen | None = None) -> bool:
    """True once no process of group `pgid` is left, waiting up to `grace` seconds for the exiting ones."""
    end = time.monotonic() + grace
    while True:
        if proc is not None:
            proc.poll()
        try:
            os.killpg(pgid, 0)
        except ProcessLookupError:
            return True
        if time.monotonic() >= end:
            return False
        time.sleep(0.02)


def _stop_group(proc: subprocess.Popen) -> None:
    """Stop what is left of `proc`'s process group: SIGTERM, then SIGKILL after GROUP_GRACE, and reap `proc`.
    Blocks termination signals across the entire teardown so a second SIGTERM/SIGINT during GROUP_GRACE
    cannot abort escalation and leave a TERM-ignoring descendant holding the lock."""
    old_mask = signal.pthread_sigmask(signal.SIG_BLOCK, STOP_SIGNALS)
    try:
        for sig in (signal.SIGTERM, signal.SIGKILL):
            if _group_gone(proc.pid, 0.0 if sig == signal.SIGTERM else GROUP_GRACE, proc=proc):
                break
            with contextlib.suppress(ProcessLookupError):
                os.killpg(proc.pid, sig)
        _group_gone(proc.pid, GROUP_GRACE, proc=proc)
        proc.wait()
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)


@contextlib.contextmanager
def push_lock(timeout: float | None = None):
    """The bus directory's push lock, waited for up to `timeout` seconds (PUSH_SECS): one push to main at a
    time. Never taken twice by one process: a second open file would wait on the first."""
    timeout = PUSH_SECS if timeout is None else timeout
    path = lanes.bus_dir() / PUSH_LOCK
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
    try:
        end = time.monotonic() + timeout
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                if time.monotonic() >= end:
                    raise Refused("another push held the push lock past its limit") from None
                time.sleep(LOCK_POLL)
        yield fd
    finally:
        os.close(fd)


def push_locked(argv: list[str]) -> int:
    """Run `argv` holding the bus push lock (every session's final rebase and push to main). The command inherits
    the locked descriptor, so the lock lasts while any of it runs, even if this wrapper is killed; it keeps the
    caller's environment, so the pre-push hook still sees the run."""
    if not argv:
        print("push-lock: needs a command after --", file=sys.stderr)
        return 2
    path = lanes.bus_dir() / PUSH_LOCK
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)    # inheritable: the command holds it too
    try:
        end = time.monotonic() + PUSH_SECS
        while True:
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                break
            except BlockingIOError:
                if time.monotonic() >= end:
                    print("push-lock: another push held the push lock past its limit", file=sys.stderr)
                    return EXIT_REFUSED
                time.sleep(LOCK_POLL)
        return _run_locked(argv, fd, time.monotonic() + PUSH_SECS)
    finally:
        os.close(fd)


def _run_locked(argv: list[str], fd: int, end: float) -> int:
    """Run `argv` lock-bound with the locked descriptor `fd` until `end` (monotonic): a pull or push that stalls
    (transport, a credential helper) is stopped with its whole group then, so it never keeps the lock, even when
    this wrapper is killed outright. The group is also stopped when this wrapper exits early (an interrupt, a
    SIGTERM) and when the command exits leaving a member of its group running, since any member holds the lock."""
    try:
        bound = lock_bound(argv, max(0.0, end - time.monotonic()))
    except Refused as exc:
        print(f"push-lock: {exc}", file=sys.stderr)
        return EXIT_REFUSED
    old = signal.signal(signal.SIGTERM, lambda *_: sys.exit(128 + signal.SIGTERM))
    # The bound leads the group and holds the lock descriptor with it: if this wrapper is killed outright, the
    # bound still stops the command at `end` and the lock is freed then.
    env = {**os.environ, "IMPOSSIBLE_OS_PUSH_LOCK_HELD": "1", "IMPOSSIBLE_OS_PUSH_LOCK_FD": str(fd)}
    proc = subprocess.Popen(bound, pass_fds=(fd,), process_group=0, env=env)  # LIFECYCLE-WAIVER: stopped with its group below
    try:
        try:
            rc = proc.wait(timeout=max(0.0, end - time.monotonic()) + GROUP_GRACE + LOCK_BOUND_SLACK)
        except subprocess.TimeoutExpired:
            rc = EXIT_PUSH_TIMEOUT
        if lock_bound_expired(rc):
            print(f"push-lock: the locked command ran past {PUSH_SECS}s; its process group is stopped",
                  file=sys.stderr)
            return EXIT_PUSH_TIMEOUT
        return rc
    finally:
        _stop_group(proc)
        signal.signal(signal.SIGTERM, old)


def main(argv: list[str] | None = None) -> int:
    args = sys.argv[1:] if argv is None else list(argv)
    return push_locked(args[1:] if args[:1] == ["--"] else args)


if __name__ == "__main__":
    sys.exit(main())
