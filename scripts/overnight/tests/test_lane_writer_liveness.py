#!/usr/bin/env python3
"""Lane process liveness is the recorded PID with its /proc start time (four-lane workflow).

scripts/lanes.py records each writer and heartbeat as a PID with its start time (field 22 of
/proc/<pid>/stat), and a process is running when that PID exists with that start time. These cases
cover the whole class at the function level: a live PID, a dead one, a zombie, a reused PID with a
different start time, a /proc read that fails (which must count as unknown, so nothing starts or is
signalled), and stop, which must confirm the process gone before it reports it. The lifecycle around
these functions (records, reconcile, launches interrupted at every step) is test_lane_lifecycle.py.
Every process a test starts runs in its own session and is killed by process group at teardown.
"""
import importlib.util
import os
import signal
import subprocess
import time
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
_spec = importlib.util.spec_from_file_location("lanes_liveness", REPO / "scripts" / "lanes.py")
lanes = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(lanes)

_procs: list[subprocess.Popen] = []


@pytest.fixture(autouse=True)
def _reap():
    yield
    while _procs:
        p = _procs.pop()
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass                                  # already gone: nothing left to stop
        p.wait(timeout=10)


# A test process lives only while this pytest process does, so a killed run leaves nothing behind.
OWNED = f"while kill -0 {os.getpid()} 2>/dev/null; do sleep 1; done"


def spawn(cmd: str = OWNED) -> subprocess.Popen:
    p = subprocess.Popen(["bash", "-c", cmd], start_new_session=True,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    _procs.append(p)
    return p


def start_time(pid: int) -> str:
    return Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1].split()[19]


def test_a_running_pid_is_alive_with_its_start_time():
    w = spawn()
    assert lanes.proc_identity(w.pid) == (lanes.ALIVE, start_time(w.pid))
    assert lanes.proc_state(w.pid, start_time(w.pid)) == lanes.ALIVE


def test_a_dead_pid_and_a_zombie_are_dead():
    w = spawn()
    start = start_time(w.pid)
    os.killpg(w.pid, signal.SIGKILL)
    for _ in range(100):                          # exited but not yet reaped: a zombie cannot write
        if Path(f"/proc/{w.pid}/stat").read_text().rsplit(") ", 1)[1][0] == "Z":
            break
        time.sleep(0.05)
    assert lanes.proc_state(w.pid, start) == lanes.DEAD
    w.wait(timeout=10)
    assert lanes.proc_state(w.pid, start) == lanes.DEAD


def test_a_reused_pid_with_another_start_time_is_dead():
    w = spawn()
    assert lanes.proc_state(w.pid, str(int(start_time(w.pid)) + 1)) == lanes.DEAD


@pytest.mark.parametrize("shape", ["stat-unreadable", "stat-garbage", "no-proc", "bad-pid"])
def test_a_failed_proc_read_is_unknown(tmp_path, monkeypatch, shape):
    proc = tmp_path / "proc"
    (proc / "self").mkdir(parents=True)
    (proc / "4242").mkdir()
    if shape == "no-proc":
        (proc / "self").rmdir()
    elif shape == "stat-unreadable":
        (proc / "4242" / "stat").mkdir()          # exists, but reading it fails
    elif shape == "stat-garbage":
        (proc / "4242" / "stat").write_text("not a stat line\n")
    monkeypatch.setenv("LANE_WRITER_PROC", str(proc))
    pid = "4242x" if shape == "bad-pid" else 4242
    assert lanes.proc_state(pid, "123") == lanes.UNKNOWN


def test_stop_confirms_the_process_is_gone():
    w = spawn()
    assert lanes.stop_proc(w.pid, start_time(w.pid), 5) == lanes.DEAD
    assert w.wait(timeout=10) is not None
    # A process that ignores TERM is killed after the wait.
    stubborn = spawn(f"trap '' TERM; {OWNED}")
    time.sleep(0.2)                                # the trap is set before TERM arrives
    start = start_time(stubborn.pid)
    assert lanes.stop_proc(stubborn.pid, start, 1) == lanes.DEAD
    assert lanes.proc_state(stubborn.pid, start) == lanes.DEAD


def test_stop_never_signals_an_unknown_process(tmp_path, monkeypatch):
    w = spawn()
    start = start_time(w.pid)
    proc = tmp_path / "proc"
    (proc / "self").mkdir(parents=True)
    (proc / str(w.pid) / "stat").mkdir(parents=True)
    monkeypatch.setenv("LANE_WRITER_PROC", str(proc))
    assert lanes.stop_proc(w.pid, start, 1) == lanes.UNKNOWN
    assert w.poll() is None                       # still running: nothing was signalled


def test_stop_never_signals_a_reused_pid():
    w = spawn()
    assert lanes.stop_proc(w.pid, str(int(start_time(w.pid)) + 1), 1) == lanes.DEAD
    assert w.poll() is None                       # another process holds the PID now: left alone


def _fake_stat(state: str, start: str = "123") -> str:
    fields = [state, *(["0"] * 18), start]          # field 3 is the state, field 22 the start time
    return "4242 (agy) " + " ".join(fields) + "\n"


@pytest.mark.parametrize("dies", [True, False])
def test_a_process_on_its_way_out_is_not_called_unknown(tmp_path, monkeypatch, dies):
    """A writer pane standing down refuses the read of its environment for a moment while its stat still
    shows it running (seen in a full-suite run). _tag_of waits that out: once the process is gone (here a
    zombie) it is not a running process; a process that stays alive and unreadable is still unknown."""
    import threading
    proc = tmp_path / "proc"
    (proc / "self").mkdir(parents=True)
    (proc / "4242" / "environ").mkdir(parents=True)    # exists, cannot be read
    stat = proc / "4242" / "stat"
    stat.write_text(_fake_stat("S"))
    monkeypatch.setenv("LANE_WRITER_PROC", str(proc))
    timer = threading.Timer(0.2, lambda: stat.write_text(_fake_stat("Z"))) if dies else None
    if timer:
        timer.start()
    try:
        assert lanes._tag_of(4242) == ("" if dies else None)
    finally:
        if timer:
            timer.cancel()


def test_finishing_a_stop_keeps_a_newer_request(tmp_path, monkeypatch):
    """Dropping a lane from the stop request after finishing the stop requested at T1 keeps a request
    stamped later (a newer stop published meanwhile), so it is still finished by whoever comes next."""
    monkeypatch.setenv("XDG_STATE_HOME", str(tmp_path))
    lanes._stop_request_update(add=("lane-1",))
    t1 = lanes._stop_request_at()["lane-1"]
    time.sleep(0.01)
    lanes._stop_request_update(add=("lane-1",))                  # the newer stop
    lanes._stop_request_update(drop="lane-1", upto=t1)
    assert lanes._stop_request_at()["lane-1"] > t1
    lanes._stop_request_update(drop="lane-1", upto=lanes._stop_request_at()["lane-1"])
    assert lanes._stop_request_at() == {}


def test_a_batch_of_stubborn_helpers_costs_one_grace_period():
    """Four tagged helpers that ignore TERM are stopped together: one grace period, then KILL for all,
    not one grace period each (performance pass on the four-lane lifecycle)."""
    stubborn = [spawn(f"trap '' TERM; {OWNED}") for _ in range(4)]
    time.sleep(0.3)                                # the traps are set before TERM arrives
    procs = [{"pid": w.pid, "start": start_time(w.pid)} for w in stubborn]
    t0 = time.monotonic()
    lanes._stop_batch(procs, 1.0)
    took = time.monotonic() - t0
    assert all(lanes.proc_state(p["pid"], p["start"]) == lanes.DEAD for p in procs)
    assert took < 3.0, took                        # one 1 s grace, not four


def test_the_main_reaper_runs_with_no_lane_lock_held(monkeypatch):
    """A healthy main tick does its lane-local work under the lane lock and runs the bus reaper (which may
    wait on the shared bus) only after letting the lock go, so a command waiting for main is not held."""
    import contextlib as _cl
    held = []

    @_cl.contextmanager
    def fake_lock(lane, timeout=None):
        held.append(lane)
        try:
            yield
        finally:
            held.remove(lane)
    seen = {}
    monkeypatch.setattr(lanes, "working_map", lambda root: {})
    monkeypatch.setattr(lanes, "lane_lock", fake_lock)
    monkeypatch.setattr(lanes, "reconcile", lambda lane, **kw: {"armed": True, "writer": {"pid": 1}})
    monkeypatch.setattr(lanes, "_stop_request", lambda: set())
    monkeypatch.setattr(lanes, "_running", lambda life, kind: lanes.ALIVE)
    monkeypatch.setattr(lanes, "_tick_alive", lambda lane, life: seen.setdefault("alive_locked", list(held)))
    monkeypatch.setattr(lanes, "_tick_main", lambda lane: seen.setdefault("main_locked", list(held)) and 0 or 0)
    lanes.life_tick(lanes.MAIN)
    assert seen["alive_locked"] == [lanes.MAIN] and seen["main_locked"] == [], seen


def test_an_idle_tick_with_no_work_does_not_reconcile_again(monkeypatch):
    """An idle writer with nothing pending costs no second reconcile (no second /proc and tmux inventory):
    pending work is checked first, and a route is taken from the record the tick already reconciled."""
    def no_reconcile(*a, **kw):
        raise AssertionError("reconciled again")
    monkeypatch.setattr(lanes, "reconcile", no_reconcile)
    monkeypatch.setattr(lanes, "_beat", lambda lane, pid: True)
    monkeypatch.setattr(lanes, "_health", lambda lane, life: None)
    monkeypatch.setattr(lanes, "_idle_secs", lambda lane, life: 10 ** 6)
    monkeypatch.setattr(lanes, "_running", lambda life, kind: lanes.ALIVE)
    monkeypatch.setattr(lanes, "_log", lambda lane, text: (_ for _ in ()).throw(AssertionError(text)))
    calls = []
    monkeypatch.setattr(lanes, "_pending_work", lambda lane: calls.append("pending") or False)
    lanes._tick_alive("lane-1", {"armed": True, "writer": {"pid": 1, "session": "s"}, "recovery": {}})
    assert calls == ["pending"]


if __name__ == "__main__":
    raise SystemExit(pytest.main([__file__, "-q", "-p", "no:cacheprovider"]))
