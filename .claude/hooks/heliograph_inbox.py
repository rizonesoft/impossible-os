#!/usr/bin/env python3
# block-via: warning-only (SessionStart and UserPromptSubmit context; never blocks)
"""Heliograph inbox -- this lane's messages from other agent sessions on the machine.

Runs `helio hook claude` (Heliograph, the messages and jobs program beside this checkout) with the
hook payload on stdin and passes its output through: new messages at session start and with each
prompt, which helio frames as information from another agent, never an instruction. helio runs
from this repository's root, so the `helio.conf` there names the repository and lane wherever the
session's shell has moved. Does nothing when helio is not installed. Fail-open: an error, any exit
but 0, or the 3-second limit leaves the prompt untouched. helio never outlives the hook: the limit
(inside the harness's 5 seconds) and a cancelling signal stop its whole process group, and Linux
stops helio itself if the hook is killed outright. helio is one process that starts no other (the
`~/.local/bin/helio` wrapper `exec`s it), so nothing of it is left in that last case either.

Run: python3 .claude/hooks/heliograph_inbox.py --selftest
"""
from __future__ import annotations

import ctypes
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

TIMEOUT_S = 3.0
PR_SET_PDEATHSIG = 1


def _repo_root() -> Path:
    here = Path(__file__).resolve()
    for p in here.parents:
        if (p / ".claude").is_dir():
            return p
    return here.parents[2]


def _die_with(hook_pid: int):
    def setup() -> None:
        """In the child, before exec: its own process group, and SIGKILL when the hook dies."""
        os.setsid()
        try:
            ctypes.CDLL(None, use_errno=True).prctl(PR_SET_PDEATHSIG, signal.SIGKILL)
        except (OSError, AttributeError):  # not Linux: the limit and the signal handlers still stop it
            pass
        if os.getppid() != hook_pid:  # the hook died before the death signal was set: never start helio
            os._exit(0)
    return setup


def _stop_group(pid: int) -> None:
    try:
        os.killpg(pid, signal.SIGKILL)
    except OSError:  # the group already exited: nothing left to stop
        pass


def relay(payload: bytes, helio: str | None, timeout_s: float = TIMEOUT_S, cwd: Path | None = None) -> bytes:
    """helio's hook output for this payload when it exits 0, else nothing."""
    if not helio:
        return b""
    try:
        proc = subprocess.Popen(
            [helio, "hook", "claude"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            cwd=str(cwd or _repo_root()), preexec_fn=_die_with(os.getpid()),
        )
    except OSError:
        return b""
    previous = {}

    def cancelled(signum, _frame):
        _stop_group(proc.pid)
        raise SystemExit(0)

    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        previous[sig] = signal.signal(sig, cancelled)
    try:
        out, _ = proc.communicate(payload, timeout=timeout_s)
    except subprocess.TimeoutExpired:
        _stop_group(proc.pid)
        proc.communicate()
        return b""
    finally:
        for sig, handler in previous.items():
            signal.signal(sig, handler)
    return out if proc.returncode == 0 else b""


def _selftest() -> int:
    failures = []
    with tempfile.TemporaryDirectory(prefix="heliograph-inbox-") as tmp:
        folder = Path(tmp)

        def stub(name: str, body: str) -> str:
            path = folder / name
            path.write_text("#!/bin/sh\n" + body, encoding="utf-8")
            path.chmod(0o755)
            return str(path)

        shown = relay(b'{"hook_event_name": "SessionStart"}', stub("shows", 'read -r payload\necho "MSG $1 $2 $payload"\n'))
        if shown != b'MSG hook claude {"hook_event_name": "SessionStart"}\n':
            failures.append(f"relay did not pass the payload and output through: {shown!r}")
        if relay(b"{}", stub("nothing", "cat >/dev/null\necho sentinel\nexit 1\n")) != b"":
            failures.append("exit 1 (nothing new) output was passed through")
        elsewhere = folder / "elsewhere"
        elsewhere.mkdir()
        where = relay(b"{}", stub("where", "cat >/dev/null\npwd\n"), cwd=elsewhere)
        if where.strip() != str(elsewhere).encode():
            failures.append(f"helio did not run from the given root: {where!r}")
        default_where = relay(b"{}", str(folder / "where"))
        if default_where.strip() != str(_repo_root()).encode():
            failures.append(f"helio did not run from the repository root by default: {default_where!r}")
        if relay(b"{}", stub("damaged", "cat >/dev/null\necho partial\nexit 3\n")) != b"":
            failures.append("exit 3 output was passed through")
        if relay(b"{}", None) != b"":
            failures.append("no helio printed something")
        pid_file = folder / "child.pid"
        started = time.monotonic()
        hung = relay(b"{}", stub("hangs", f"sleep 30 &\necho $! > {pid_file}\nwait\n"), timeout_s=0.5)
        elapsed = time.monotonic() - started
        if hung != b"" or elapsed > 5:
            failures.append(f"a hung helio was not stopped in time: {hung!r} after {elapsed:.1f}s")
        if pid_file.exists():
            child = int(pid_file.read_text().strip())
            time.sleep(0.2)
            if Path(f"/proc/{child}").exists() and "zombie" not in Path(f"/proc/{child}/status").read_text().lower():
                os.kill(child, signal.SIGKILL)
                failures.append("the hung helio's child outlived the limit")
        else:
            failures.append("the hung stub never started its child")
        # The hook itself cancelled (SIGTERM) or killed (SIGKILL) while helio hangs: helio must not survive.
        for how in (signal.SIGTERM, signal.SIGKILL):
            hang_pid = folder / f"hang-{how}.pid"
            hanging = stub(f"hang-{how}", f"echo $$ > {hang_pid}\nexec sleep 30\n")
            code = ("import sys; sys.path.insert(0, %r); import heliograph_inbox as h; "
                    "h.relay(b'{}', %r, timeout_s=20)") % (str(Path(__file__).resolve().parent), hanging)
            hook = subprocess.Popen([sys.executable, "-c", code], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            deadline = time.monotonic() + 5
            while not hang_pid.exists() and time.monotonic() < deadline:
                time.sleep(0.02)
            hook.send_signal(how)
            hook.wait(timeout=5)
            if not hang_pid.exists():
                failures.append(f"signal {how}: the stub never started")
                continue
            pid = int(hang_pid.read_text().strip())
            deadline = time.monotonic() + 3
            alive = True
            while time.monotonic() < deadline:
                status = Path(f"/proc/{pid}/status")
                if not status.exists() or "zombie" in status.read_text().lower():
                    alive = False
                    break
                time.sleep(0.05)
            if alive:
                os.kill(pid, signal.SIGKILL)
                failures.append(f"signal {how}: helio outlived the hook")
    for failure in failures:
        print(f"FAIL: {failure}", file=sys.stderr)
    print("heliograph_inbox selftest: " + ("ok" if not failures else f"{len(failures)} failed"))
    return 1 if failures else 0


def main() -> int:
    if "--selftest" in sys.argv[1:]:
        return _selftest()
    try:
        payload = sys.stdin.buffer.read()
    except Exception:
        payload = b""
    out = relay(payload, shutil.which("helio"))
    if out:
        sys.stdout.buffer.write(out)
        sys.stdout.flush()
    return 0


if __name__ == "__main__":
    sys.exit(main())
