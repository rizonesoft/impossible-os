#!/usr/bin/env python3
"""The push lock: one push to main at a time, for every session of this repository (the run and the operator's own).

    python3 scripts/push_lock.py -- bash -c 'git fetch -q origin && git rebase -q origin/main && git push origin HEAD:main'

The command runs holding an exclusive flock on the lock file (session_state.push_lock_path), which it inherits, so
the lock lasts while any of it runs; it is stopped with its whole process group after PUSH_SECS.

    python3 scripts/push_lock.py --held     exit 0 inside such a command, 1 anywhere else (.githooks/pre-push asks)
"""
from __future__ import annotations

import contextlib
import fcntl
import os
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import session_state  # noqa: E402

EXIT_REFUSED = 3
EXIT_PUSH_TIMEOUT = 124      # the locked command ran past PUSH_SECS and its group was stopped (timeout's own code)
PUSH_SECS = 3600             # the pre-push gates (the CI-parity suite among them) run before the push
LOCK_POLL = 1.0
QUEUE_SECS = 3600            # the most time in bosun's queue that a push may add to PUSH_SECS
WAIT_DIR_ENV = "IMPOSSIBLE_OS_PUSH_WAIT_DIR"    # scripts/hooks/heavy.sh keeps a non-empty file here while it queues
GROUP_GRACE = 2.0            # seconds a finished command's group has to empty
LOCK_BOUND_SLACK = 5.0       # how much longer the wrapper waits on the lock-bound command than its bound
STOP_SIGNALS = {signal.SIGINT, signal.SIGTERM}


class Refused(Exception):
    """The lock cannot be taken or the command cannot be bound."""


_LOCK_SUPERVISOR = (
    "import os, shutil, signal, subprocess, sys, time\n"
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
    "wait_dir, queue = sys.argv[2], float(sys.argv[3])\n"
    "def _queued():\n"
    "    try:\n"
    "        with os.scandir(wait_dir) as it:\n"
    "            return any(e.stat().st_size for e in it)\n"
    "    except OSError:\n"
    "        return False\n"                       # fail-direction: an unreadable mark adds no time
    "def _wait(p):\n"
    "    global queue\n"
    "    end = time.monotonic() + secs\n"
    "    while True:\n"
    "        start = time.monotonic()\n"
    "        queued = bool(wait_dir) and queue > 0 and _queued()\n"
    "        if start >= end and not queued:\n"
    "            raise subprocess.TimeoutExpired(p.args, secs)\n"
    "        try:\n"
    "            return p.wait(timeout=min(1.0, queue if queued else end - start) if wait_dir else end - start)\n"
    "        except subprocess.TimeoutExpired:\n"
    "            if queued:\n"
    "                spent = min(queue, time.monotonic() - start)\n"
    "                queue -= spent\n"
    "                end += spent\n"
    "p = subprocess.Popen(sys.argv[4:], close_fds=False)\n"
    "rc = 124\n"
    "try:\n"
    "    rc = _wait(p)\n"
    "except subprocess.TimeoutExpired:\n"
    "    shutil.rmtree(wait_dir, ignore_errors=True)\n"   # here too: a wrapper that was killed removes nothing
    "    os.killpg(0, signal.SIGKILL)\n"
    "    rc = 124\n"
    "except SystemExit as _exc:\n"
    "    rc = int(_exc.code) if isinstance(_exc.code, int) else 143\n"
    "finally:\n"
    "    signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGTERM, signal.SIGINT})\n"
    "    _kill_peers()\n"
    "    shutil.rmtree(wait_dir, ignore_errors=True)\n"
    "sys.exit(128 - rc if rc < 0 else rc)\n"
)


def lock_bound(argv: list[str], secs: float, wait_dir: str = "") -> list[str]:
    """`argv` run under a surviving Python group supervisor in the SAME process group (no separate session),
    for a command that holds the push lock: an outer `os.killpg(proc.pid, SIGKILL)` kills the supervisor,
    the direct child, and every grandchild atomically; if the outer wrapper is killed, the supervisor enforces
    `secs` via `os.killpg(0, SIGKILL)` and kills any lock-holding peer processes in its group when the direct
    child exits early. Time in which `wait_dir` holds a non-empty file (a heavy job waiting for its slot in bosun's
    queue) does not count toward `secs`, up to QUEUE_SECS in all. `wait_dir` is removed when the command ends."""
    return [sys.executable, "-c", _LOCK_SUPERVISOR, f"{secs:g}", wait_dir, f"{QUEUE_SECS:g}", *argv]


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
    """The push lock, waited for up to `timeout` seconds (PUSH_SECS): one push to main at a
    time. Never taken twice by one process: a second open file would wait on the first."""
    timeout = PUSH_SECS if timeout is None else timeout
    path = session_state.push_lock_path()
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
    """Run `argv` holding the push lock (every session's final rebase and push to main). The command inherits
    the locked descriptor, so the lock lasts while any of it runs, even if this wrapper is killed; it keeps the
    caller's environment, so the pre-push hook still sees the run."""
    if not argv:
        print("push-lock: needs a command after --", file=sys.stderr)
        return 2
    path = session_state.push_lock_path()
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)    # inheritable: the command holds it too
    try:
        end = time.monotonic() + PUSH_SECS + QUEUE_SECS     # the longest another push may hold it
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
    waits = tempfile.TemporaryDirectory(prefix="push-wait-", ignore_cleanup_errors=True)
    try:
        bound = lock_bound(argv, max(0.0, end - time.monotonic()), waits.name)
    except Refused as exc:
        print(f"push-lock: {exc}", file=sys.stderr)
        return EXIT_REFUSED
    old = signal.signal(signal.SIGTERM, lambda *_: sys.exit(128 + signal.SIGTERM))
    # The bound leads the group and holds the lock descriptor with it: if this wrapper is killed outright, the
    # bound still stops the command at `end` and the lock is freed then.
    env = {**os.environ, "IMPOSSIBLE_OS_PUSH_LOCK_HELD": "1", "IMPOSSIBLE_OS_PUSH_LOCK_FD": str(fd),
           WAIT_DIR_ENV: waits.name}
    proc = subprocess.Popen(bound, pass_fds=(fd,), process_group=0, env=env)  # LIFECYCLE-WAIVER: stopped with its group below
    try:
        try:
            rc = proc.wait(timeout=max(0.0, end - time.monotonic()) + QUEUE_SECS + GROUP_GRACE + LOCK_BOUND_SLACK)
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
        waits.cleanup()


def _parent(pid: int) -> int:
    """PID's parent from /proc, 0 when it cannot be read."""
    try:
        return int(Path(f"/proc/{pid}/stat").read_text(errors="replace").rsplit(") ", 1)[1].split()[1])
    except (OSError, ValueError, IndexError):
        return 0


def held() -> bool:
    """True only when this process, or a process above it, has an open file description holding an exclusive flock on
    the lock file, at the descriptor push_locked handed down. A supervisor may keep that descriptor to itself so that
    what it starts cannot outlive the lock (imports_needs_job.py does): its child runs under the lock all the same.
    Reads /proc only: it never acquires or upgrades a lock."""
    raw_fd = os.environ.get("IMPOSSIBLE_OS_PUSH_LOCK_FD", "").strip()
    if os.environ.get("IMPOSSIBLE_OS_PUSH_LOCK_HELD") != "1" or not raw_fd.isdigit() or int(raw_fd) <= 2:
        return False
    try:
        lock = os.stat(session_state.push_lock_path())
    except OSError:
        return False
    pid = os.getpid()
    while pid > 1:
        try:
            st = os.stat(f"/proc/{pid}/fd/{int(raw_fd)}")
            info = Path(f"/proc/{pid}/fdinfo/{int(raw_fd)}").read_text(encoding="utf-8", errors="replace")
        except OSError:
            st, info = None, ""
        if st is not None and (st.st_dev, st.st_ino) == (lock.st_dev, lock.st_ino) \
                and any(ln.startswith("lock:") and {"FLOCK", "WRITE"} <= set(ln.split()) for ln in info.splitlines()):
            return True
        pid = _parent(pid)
    return False


def main(argv: list[str] | None = None) -> int:
    args = sys.argv[1:] if argv is None else list(argv)
    if args == ["--held"]:
        return 0 if held() else 1
    if args[:1] in (["-h"], ["--help"]):
        print(__doc__)
        return 0
    if args and args[0].startswith("-") and args[0] != "--":    # no command: it would wait for the lock to fail
        print(f"push-lock: unknown option {args[0]}; the command goes after --", file=sys.stderr)
        return 2
    return push_locked(args[1:] if args[:1] == ["--"] else args)


if __name__ == "__main__":
    sys.exit(main())
