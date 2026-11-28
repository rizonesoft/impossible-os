#!/usr/bin/env python3
"""Lane writer liveness is the recorded PID with its start time (four-lane workflow).

scripts/overnight/lane-writer.sh records a writer as "<pid> <start time>" at launch, and liveness is
"that PID exists with that start time". These cases cover the whole class: a dead PID, a reused PID
with a different start time, a /proc read that fails (which must count as alive), an unreadable
record, and stop, which must confirm the writer is gone before it reports success. Every process a
test starts runs in its own session and is killed by process group at teardown.
"""
import os
import signal
import subprocess
import time
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[3]
LIB = REPO / "scripts" / "overnight" / "lane-writer.sh"
ALIVE, DEAD, UNCERTAIN, NONE = 0, 1, 2, 3

_procs: list[subprocess.Popen] = []


@pytest.fixture(autouse=True)
def _reap():
    yield
    while _procs:
        p = _procs.pop()
        try:
            os.killpg(p.pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass
        p.wait(timeout=10)


def spawn(cmd: str = "sleep 600") -> subprocess.Popen:
    p = subprocess.Popen(["bash", "-c", f"exec {cmd}"], start_new_session=True,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    _procs.append(p)
    return p


def lib(script: str, env: dict | None = None, timeout: int = 60) -> subprocess.CompletedProcess:
    return subprocess.run(["bash", "-c", f'. "{LIB}"; {script}'], capture_output=True, text=True,
                          env={**os.environ, **(env or {})}, timeout=timeout)


def start_time(pid: int) -> str:
    stat = Path(f"/proc/{pid}/stat").read_text()
    return stat.rsplit(") ", 1)[1].split()[19]


def check(sdir: Path, env: dict | None = None) -> int:
    return lib(f'lane_writer_check "{sdir}"', env).returncode


def test_recorded_live_writer_is_alive(tmp_path):
    w = spawn()
    assert lib(f'lane_writer_record "{tmp_path}" {w.pid}').returncode == 0
    assert (tmp_path / "writer").read_text().split() == [str(w.pid), start_time(w.pid)]
    assert check(tmp_path) == ALIVE


def test_no_record_and_dead_pid(tmp_path):
    assert check(tmp_path) == NONE
    w = spawn()
    assert lib(f'lane_writer_record "{tmp_path}" {w.pid}').returncode == 0
    os.killpg(w.pid, signal.SIGKILL)
    for _ in range(100):                          # exited but not yet reaped: a zombie cannot write
        if Path(f"/proc/{w.pid}/stat").read_text().rsplit(") ", 1)[1][0] == "Z":
            break
        time.sleep(0.05)
    assert check(tmp_path) == DEAD
    w.wait(timeout=10)
    assert check(tmp_path) == DEAD


def test_reused_pid_with_another_start_time_is_dead(tmp_path):
    w = spawn()
    (tmp_path / "writer").write_text(f"{w.pid} {int(start_time(w.pid)) + 1}\n")
    assert check(tmp_path) == DEAD


def test_record_refuses_a_pid_whose_start_time_cannot_be_read(tmp_path):
    w = spawn()
    os.killpg(w.pid, signal.SIGKILL)
    w.wait(timeout=10)
    assert lib(f'lane_writer_record "{tmp_path}" {w.pid}').returncode != 0
    assert not (tmp_path / "writer").exists()


@pytest.mark.parametrize("shape", ["stat-unreadable", "stat-garbage", "no-proc"])
def test_failed_proc_read_counts_as_alive(tmp_path, shape):
    proc = tmp_path / "proc"
    (proc / "self").mkdir(parents=True)
    if shape == "no-proc":
        (proc / "self").rmdir()
    (proc / "4242").mkdir()
    if shape == "stat-unreadable":
        (proc / "4242" / "stat").mkdir()          # exists, but reading it fails
    elif shape == "stat-garbage":
        (proc / "4242" / "stat").write_text("not a stat line\n")
    sdir = tmp_path / "s"
    sdir.mkdir()
    (sdir / "writer").write_text("4242 123\n")
    assert check(sdir, {"LANE_WRITER_PROC": str(proc)}) == UNCERTAIN


@pytest.mark.parametrize("record", ["", "garbage\n", None])
def test_unreadable_record_counts_as_alive(tmp_path, record):
    if record is None:
        (tmp_path / "writer").mkdir()             # exists, cannot be read as a file
    else:
        (tmp_path / "writer").write_text(record)
    assert check(tmp_path) == UNCERTAIN


def test_stop_confirms_the_writer_is_gone(tmp_path):
    w = spawn()
    lib(f'lane_writer_record "{tmp_path}" {w.pid}')
    assert lib(f'lane_writer_stop "{tmp_path}" 5').returncode == 0
    assert w.wait(timeout=10) is not None
    # A writer that ignores TERM is killed after the wait.
    stubborn = spawn("bash -c 'trap \"\" TERM; while :; do sleep 1; done'")
    lib(f'lane_writer_record "{tmp_path}" {stubborn.pid}')
    assert lib(f'lane_writer_stop "{tmp_path}" 1').returncode == 0
    assert check(tmp_path) == DEAD


def test_stop_never_signals_an_uncertain_writer_and_fails(tmp_path):
    w = spawn()
    proc = tmp_path / "proc"
    (proc / "self").mkdir(parents=True)
    (proc / str(w.pid) / "stat").mkdir(parents=True)
    sdir = tmp_path / "s"
    sdir.mkdir()
    (sdir / "writer").write_text(f"{w.pid} {start_time(w.pid)}\n")
    r = lib(f'lane_writer_stop "{sdir}" 1', {"LANE_WRITER_PROC": str(proc)})
    assert r.returncode == 1
    assert w.poll() is None                       # still running: nothing was signalled


if __name__ == "__main__":
    raise SystemExit(pytest.main([__file__, "-q", "-p", "no:cacheprovider"]))


def test_admitted_launch_is_alive_until_registered_or_expired(tmp_path):
    """An admitted launch (pending record) blocks a second launch; it expires only if nothing registers."""
    assert lib(f'lane_writer_begin "{tmp_path}" tok1').returncode == 0
    assert check(tmp_path) == UNCERTAIN
    assert check(tmp_path, {"LANE_WRITER_PENDING_SECS": "0"}) == DEAD
    w = spawn()
    assert lib(f'lane_writer_register "{tmp_path}" wrong {w.pid}').returncode != 0
    assert lib(f'lane_writer_register "{tmp_path}" tok1 {w.pid}').returncode == 0
    assert lib(f'lane_writer_register "{tmp_path}" tok1 {w.pid}').returncode == 0   # the other side agrees
    assert check(tmp_path) == ALIVE


PANE = "bash -c '. \"$0\" && lane_writer_register \"$1\" \"$2\" \"$$\" || exit 97; shift 2; exec \"$@\"'"


def test_pane_registers_itself_when_the_launcher_dies(tmp_path):
    """The pane command lane.sh builds registers its own PID before it execs the writer, so a launcher
    interrupted after tmux started the pane still leaves a recorded writer, and a retry is refused."""
    assert lib(f'lane_writer_begin "{tmp_path}" tok2').returncode == 0
    pane = spawn(f'{PANE} "{LIB}" "{tmp_path}" tok2 sleep 600')
    for _ in range(100):
        if (tmp_path / "writer").read_text().split()[0] == str(pane.pid):
            break
        time.sleep(0.05)
    assert check(tmp_path) == ALIVE                  # the launcher never registered anything
    assert Path(f"/proc/{pane.pid}/cmdline").read_bytes().startswith(b"sleep")
    # A pane from a launch that was replaced refuses to start its writer.
    assert lib(f'lane_writer_begin "{tmp_path}" tok3').returncode == 0
    stale = spawn(f'{PANE} "{LIB}" "{tmp_path}" tok2 sleep 600')
    assert stale.wait(timeout=10) == 97


def test_single_lane_start_refuses_while_a_lane_writer_may_run(tmp_path):
    """After a stop that could not confirm the writer gone, its record keeps run.sh off the checkout."""
    state = tmp_path / "state"
    sdir = state / "impossible-os" / "lanes" / "sessions" / "main"
    w = spawn()
    lib(f'lane_writer_record "{sdir}" {w.pid}')
    fake_bin = tmp_path / "bin"
    fake_bin.mkdir()
    (fake_bin / "tmux").write_text("#!/bin/sh\nexit 1\n")
    (fake_bin / "tmux").chmod(0o755)
    common = REPO / "scripts" / "overnight" / "run-common.sh"
    env = {**os.environ, "XDG_STATE_HOME": str(state), "PATH": f"{fake_bin}:{os.environ['PATH']}"}

    def admit():
        return subprocess.run(["bash", "-c", f'. "{common}"; run_check_four_lane_conflict'], cwd=tmp_path,
                              env=env, capture_output=True, text=True, timeout=60)

    r = admit()
    assert r.returncode == 2 and "may still be running" in r.stderr, r.stderr
    os.killpg(w.pid, signal.SIGKILL)
    w.wait(timeout=10)
    assert admit().returncode == 0
