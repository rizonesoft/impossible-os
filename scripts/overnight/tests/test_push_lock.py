"""The lane bus push lock (scripts/push_lock.py): one push to main at a time for every session.

Moved with the lock out of the retired scripted integrator (the three-lane simplification, docs/specs/2026-12-14-three-lane-simplification-design.md); the cases are the integrator's
push-lock and lock-bound regressions, now against the standalone script.
"""
from __future__ import annotations

import fcntl
import os
import signal
import subprocess
import sys
import time
from pathlib import Path

import pytest

SCRIPTS = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(SCRIPTS))
import push_lock  # noqa: E402

SCRIPT = SCRIPTS / "push_lock.py"


@pytest.fixture(autouse=True)
def bus(tmp_path, monkeypatch):
    """Every test gets its own lane state directory, so the real bus lock is never taken."""
    monkeypatch.setenv("XDG_STATE_HOME", str(tmp_path / "xdg"))
    return push_lock.lanes.bus_dir()


def _gone(pid):
    try:
        return Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1][0] == "Z"
    except FileNotFoundError:
        return True


def _wait_for(path, secs=20):
    end = time.monotonic() + secs
    while not path.exists() or not path.read_text().strip():
        assert time.monotonic() < end, f"{path} never written"
        time.sleep(0.05)
    return path.read_text()


def _lock_taken():
    try:
        with push_lock.push_lock(timeout=0.2):
            return False
    except push_lock.Refused:
        return True


def test_the_command_runs_holding_the_lock_it_inherits(bus):
    """The command holds the push lock (a second taker is refused while it runs), keeps the caller's environment,
    and its exit status is the script's."""
    probe = ("import fcntl,os,sys;fd=os.open(sys.argv[1],os.O_RDWR)\n"
             "mine=[f for f in os.listdir('/proc/self/fd') if f!=str(fd) and\n"
             "      os.path.realpath(f'/proc/self/fd/{f}')==os.path.realpath(sys.argv[1])]\n"
             "if not mine: sys.exit(7)\n"                       # the locked descriptor was not inherited
             "try:\n fcntl.flock(fd,fcntl.LOCK_EX|fcntl.LOCK_NB);sys.exit(9)\n"
             "except BlockingIOError:\n sys.exit(int(os.environ.get('PUSH_LOCK_PROBE','0')))\n")
    lock = bus / push_lock.PUSH_LOCK
    env = dict(os.environ, PUSH_LOCK_PROBE="5")
    r = subprocess.run([sys.executable, str(SCRIPT), "--", sys.executable, "-c", probe, str(lock)],
                       env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode == 5, r.stdout + r.stderr                 # held while it ran, environment kept
    assert push_lock.push_locked([]) == 2


def test_the_lock_file_is_the_one_the_old_integrator_wrapper_took(bus):
    """Old and new callers exclude each other while main still runs an older checkout: same file in the bus dir."""
    assert push_lock.PUSH_LOCK == "push.lock" and bus == push_lock.lanes.state_dir() / "bus"


def test_a_stalled_command_and_its_group_stop_at_the_deadline(tmp_path, monkeypatch):
    """A locked pull or push that stalls is stopped with its whole process group at PUSH_SECS (a grandchild holding
    the inherited lock descriptor included), the script reports the timeout, and the next taker gets the lock."""
    monkeypatch.setattr(push_lock, "PUSH_SECS", 1.0)
    pids = tmp_path / "pids"
    stall = ("import os,subprocess,sys,time\n"
             "g=subprocess.Popen([sys.executable,'-c','import time; time.sleep(60)'],close_fds=False)\n"
             f"open({str(pids)!r},'w').write(f'{{os.getpid()}} {{g.pid}}')\n"
             "time.sleep(60)\n")
    start = time.monotonic()
    assert push_lock.push_locked([sys.executable, "-c", stall]) == push_lock.EXIT_PUSH_TIMEOUT
    assert time.monotonic() - start < 1.0 + push_lock.GROUP_GRACE + 5
    for pid in map(int, pids.read_text().split()):
        try:
            state = Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1][0]
        except FileNotFoundError:
            state = "gone"
        assert state in ("gone", "Z"), (pid, state)
    with push_lock.push_lock(timeout=1.0):                    # the lock is free again
        pass


def test_a_killed_wrapper_still_frees_the_lock_at_the_deadline(tmp_path):
    """The deadline outlives the wrapper: with the wrapper killed outright while its locked command stalls, the
    command keeps the lock only until PUSH_SECS, then its whole group is stopped and the next pusher takes it."""
    pids = tmp_path / "pids"
    # The grandchild ignores TERM and holds the lock descriptor: a deadline that sent TERM first would see the
    # direct child exit and stop waiting while the grandchild kept the lock.
    stall = ("import os,subprocess,sys,time\n"
             "g=subprocess.Popen([sys.executable,'-c','import signal,time; "
             "signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(60)'],close_fds=False)\n"
             f"open({str(pids)!r},'w').write(f'{{os.getpid()}} {{g.pid}}')\n"
             "time.sleep(60)\n")
    code = (f"import sys\nsys.path.insert(0, {str(SCRIPTS)!r})\nimport push_lock\npush_lock.PUSH_SECS = 2.0\n"
            f"sys.exit(push_lock.push_locked([sys.executable, '-c', {stall!r}]))\n")
    wrapper = subprocess.Popen([sys.executable, "-c", code], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        stalled = [int(p) for p in _wait_for(pids).split()]
        wrapper.kill()
        wrapper.wait(timeout=10)
        assert _lock_taken()                                     # the command still holds it: no push can overtake
        start = time.monotonic()
        with push_lock.push_lock(timeout=2.0 + push_lock.GROUP_GRACE + 8):
            assert time.monotonic() - start < 2.0 + push_lock.GROUP_GRACE + 8
        assert all(_gone(p) for p in stalled), stalled
    finally:
        if wrapper.poll() is None:
            wrapper.kill()
            wrapper.wait(timeout=10)


def test_lock_bound_kills_a_grandchild_when_the_direct_child_exits_early(tmp_path):
    lock_file = tmp_path / "push.lock"
    fh = open(lock_file, "a+")
    try:
        fcntl.flock(fh.fileno(), fcntl.LOCK_EX)
        os.set_inheritable(fh.fileno(), True)
        cmd = [sys.executable, "-c", "import subprocess, sys; subprocess.Popen([sys.executable, '-c', "
               "'import time; time.sleep(60)'], close_fds=False)"]
        r = subprocess.run(push_lock.lock_bound(cmd, 30.0), pass_fds=(fh.fileno(),), timeout=10)
        assert r.returncode == 0
    finally:
        fh.close()
    with open(lock_file, "a+") as probe:                       # a surviving grandchild would still hold LOCK_EX
        fcntl.flock(probe.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        fcntl.flock(probe.fileno(), fcntl.LOCK_UN)


def test_killing_the_bound_group_frees_the_lock(tmp_path):
    lock_file = tmp_path / "push-term.lock"
    fh = open(lock_file, "a+")
    try:
        fcntl.flock(fh.fileno(), fcntl.LOCK_EX)
        os.set_inheritable(fh.fileno(), True)
        bound = push_lock.lock_bound([sys.executable, "-c", "import time; time.sleep(60)"], 30.0)
        proc = subprocess.Popen(bound, pass_fds=(fh.fileno(),), start_new_session=True)
        time.sleep(0.3)
        os.killpg(proc.pid, signal.SIGKILL)
        assert proc.wait(timeout=5) == -signal.SIGKILL
        assert push_lock._group_gone(proc.pid, 2.0, proc=proc)
    finally:
        fh.close()
    with open(lock_file, "a+") as probe:
        fcntl.flock(probe.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        fcntl.flock(probe.fileno(), fcntl.LOCK_UN)


def test_stop_group_reaps_a_cooperative_child_promptly(monkeypatch):
    proc = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"], start_new_session=True)
    monkeypatch.setattr(push_lock, "GROUP_GRACE", 2.0)
    t0 = time.monotonic()
    push_lock._stop_group(proc)
    dt = time.monotonic() - t0
    assert proc.poll() is not None and dt < 1.0, f"cooperative child teardown stalled for {dt:.2f}s"


def test_lock_bound_does_not_trap_orphaned_grandchildren_as_zombies():
    """The supervisor must not be a child subreaper, or killed grandchildren inside a push-locked hook stay zombies
    until the whole push ends."""
    probe = (
        "import os, signal, subprocess, sys, time\n"
        "p = subprocess.Popen([sys.executable, '-c', "
        "\"import subprocess, sys, time; c = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(60)']); "
        "print(c.pid, flush=True); time.sleep(60)\"], stdout=subprocess.PIPE, text=True)\n"
        "gpid = int(p.stdout.readline().strip())\n"
        "p.kill(); p.wait()\n"
        "os.kill(gpid, signal.SIGKILL)\n"
        "for _ in range(100):\n"
        "    try:\n"
        "        os.kill(gpid, 0)\n"
        "    except ProcessLookupError:\n"
        "        sys.exit(0)\n"
        "    time.sleep(0.02)\n"
        "sys.exit(1)\n"
    )
    r = subprocess.run(push_lock.lock_bound([sys.executable, "-c", probe], 30.0), timeout=10)
    assert r.returncode == 0


def test_the_retired_integrator_still_forwards_push_lock(bus):
    """A session on an older checkout pushes with `integrate.py push-lock`: it reaches the same lock until every
    live session has rebased; every other verb of the retired integrator is refused."""
    shim = SCRIPTS / "overnight" / "integrate.py"
    probe = "import sys; sys.exit(0 if __import__('os').environ.get('IMPOSSIBLE_OS_PUSH_LOCK_HELD') == '1' else 9)"
    r = subprocess.run([sys.executable, str(shim), "push-lock", "--", sys.executable, "-c", probe],
                       capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r.stdout + r.stderr
    r = subprocess.run([sys.executable, str(shim), "cycle"], capture_output=True, text=True, timeout=60)
    assert r.returncode == 2 and "retired" in r.stderr
