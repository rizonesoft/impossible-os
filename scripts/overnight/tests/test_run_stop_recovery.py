#!/usr/bin/env python3
"""The run's start and stop under a deadline, a dead tmux and a damaged identity: nothing is killed on a guess."""
import contextlib
import itertools
import importlib.util
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path
import pytest
REPO = Path(__file__).resolve().parents[3]


def test_the_bounded_tmux_wrapper_keeps_the_runs_recorded_server(tmp_path):
    """P1: with a command deadline, run-common.sh's bounded tmux called the binary through `timeout`, which
    never sees the socket-aware function, so a stop asked the caller's server instead of the run's."""
    shim = tmp_path / "bin"
    shim.mkdir()
    log = tmp_path / "tmux-args"
    (shim / "tmux").write_text(f'#!/bin/sh\necho "$*" >> "{log}"\n')
    (shim / "tmux").chmod(0o755)
    script = (f'source "{REPO / "scripts/overnight/run-common.sh"}"; RUN_TMUX_SOCKET=/run/the-runs-server; '
              'tmux list-sessions')
    env = {**os.environ, "PATH": f"{shim}:{os.environ['PATH']}", "RUN_STOP_DEADLINE": str(int(time.time()) + 60)}
    r = subprocess.run(["bash", "-c", script], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r.stderr
    assert log.read_text().split() == ["-S", "/run/the-runs-server", "list-sessions"], log.read_text()


def _shell_tmux(tmp_path, reply: str) -> dict:
    """An environment whose tmux answers every call with REPLY on stderr and status 1 (logged)."""
    shim = tmp_path / "shim"
    shim.mkdir(exist_ok=True)
    (shim / "tmux").write_text(f'#!/bin/sh\necho "$*" >> "{tmp_path / "tmux-calls"}"\necho "{reply}" >&2\nexit 1\n')
    (shim / "tmux").chmod(0o755)
    return {**os.environ, "PATH": f"{shim}:{os.environ['PATH']}"}


@pytest.mark.parametrize("reply, state", [("can't find session: x", 1), ("no server running on /tmp/x", 1),
                                          ("error connecting to /tmp/x (No such file or directory)", 1),
                                          ("error connecting to /tmp/x (Permission denied)", 2),
                                          ("REFUSED: tmux did not answer within the command's deadline", 2)])
def test_the_shell_tells_absent_from_cannot_tell(tmp_path, reply, state):
    """P1: run.sh read any failed has-session as "absent", so a denied socket passed the ownership check and
    the final check, removing the identity while the runner lived."""
    env = _shell_tmux(tmp_path, reply)
    script = f'source "{REPO / "scripts/overnight/run-common.sh"}"; run_session_state =x; echo "rc=$?"; run_verify_session_owner =x; echo "own=$?"'
    r = subprocess.run(["bash", "-c", script], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=60)
    assert f"rc={state}" in r.stdout and f"own={0 if state == 1 else 1}" in r.stdout, (r.stdout, r.stderr)


def test_a_stop_that_cannot_ask_tmux_keeps_the_identity_and_kills_nothing(tmp_path):
    """P1: with the socket refused throughout, run.sh stop removed the identity and reported success."""
    repo = tmp_path / "repo"
    for rel in ("scripts/run.sh", "scripts/overnight/run-common.sh"):
        (repo / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / rel, repo / rel)
    subprocess.run(["git", "init", "-q", str(repo)], check=True, timeout=30)
    ident = repo / ".claude/state/run-identity"
    ident.parent.mkdir(parents=True)
    ident.write_text("/tmp/the-runs-socket\nimpossible-os-run\nimpossible-os-heartbeat\n")
    env = {**_shell_tmux(tmp_path, "error connecting to /tmp/the-runs-socket (Permission denied)"),
           "RUN_MAIN_LOCK": str(tmp_path / "main.lock")}
    r = subprocess.run(["bash", "scripts/run.sh", "stop"], cwd=repo, env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode != 0 and ident.exists(), (r.returncode, r.stdout, r.stderr)
    assert "kill-session" not in (tmp_path / "tmux-calls").read_text()


def test_the_start_deadline_never_reaches_what_the_start_launches(tmp_path):
    """P2: RUN_START_DEADLINE stayed exported, so a tmux server the start created (it copies its client's
    environment) handed it to the heartbeat, whose every tmux call then refused once it passed."""
    script = (f'source "{REPO / "scripts/overnight/run-common.sh"}"; echo ok; '
              'env | grep -c "^RUN_START_\\|^RUN_STOP_DEADLINE" || true')
    env = {**os.environ, "RUN_START_DEADLINE": str(int(time.time()) + 60), "RUN_STOP_DEADLINE": str(int(time.time()) + 60)}
    r = subprocess.run(["bash", "-c", script], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=60)
    assert r.stdout.split() == ["ok", "0"], (r.stdout, r.stderr)


def test_a_runner_lock_timed_out_by_the_deadline_has_the_timeout_status(tmp_path):
    """P2: a runner-lock wait that ran out of the command's deadline exited 1, read as a refusal."""
    lock = tmp_path / "main.lock"
    holder = subprocess.Popen(["flock", str(lock), "sleep", "60"], start_new_session=True)
    try:
        deadline = time.monotonic() + 10
        while subprocess.run(["flock", "-n", str(lock), "true"], timeout=5).returncode == 0:
            assert time.monotonic() < deadline, "the lock was never taken"
            time.sleep(0.05)
        script = f'source "{REPO / "scripts/overnight/run-common.sh"}"; run_acquire_main_lock; echo "rc=$?"'
        env = {**os.environ, "RUN_MAIN_LOCK": str(lock), "RUN_STOP_DEADLINE": str(int(time.time()) + 2)}
        r = subprocess.run(["bash", "-c", script], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=60)
        assert "rc=124" in r.stdout, (r.stdout, r.stderr)
    finally:
        os.killpg(holder.pid, signal.SIGKILL)
        holder.wait(timeout=10)


@pytest.mark.parametrize("reply", ["error connecting to /tmp/no server running/s (Permission denied)",
                                   "error connecting to /tmp/x (No such file or directory) (Permission denied)",
                                   "can't find session: x\nsomething else"])
def test_a_tmux_phrase_inside_another_reply_is_not_absence(tmp_path, reply):
    """P1: the absence phrases matched anywhere in stderr, so a denied socket whose path held one read as
    "no server"."""
    env = _shell_tmux(tmp_path, reply.replace("\n", "\\n"))
    if "\n" in reply:                                 # a two-line reply: written by printf
        shim = tmp_path / "shim" / "tmux"
        shim.write_text(f'#!/bin/sh\nprintf "%s\\n" "can\'t find session: x" "something else" >&2\nexit 1\n')
    script = f'source "{REPO / "scripts/overnight/run-common.sh"}"; run_session_state =x; echo "rc=$?"'
    r = subprocess.run(["bash", "-c", script], cwd=tmp_path, env=env, capture_output=True, text=True, timeout=60)
    assert "rc=2" in r.stdout, (r.stdout, r.stderr)


def test_a_stop_through_a_denied_socket_named_like_absence_keeps_the_identity(tmp_path):
    """P1: the same, end to end: run.sh stop must neither kill nor remove the identity."""
    repo = tmp_path / "repo"
    for rel in ("scripts/run.sh", "scripts/overnight/run-common.sh"):
        (repo / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / rel, repo / rel)
    subprocess.run(["git", "init", "-q", str(repo)], check=True, timeout=30)
    ident = repo / ".claude/state/run-identity"
    ident.parent.mkdir(parents=True)
    ident.write_text("/tmp/no server running/s\nimpossible-os-run\nimpossible-os-heartbeat\n")
    env = {**_shell_tmux(tmp_path, "error connecting to /tmp/no server running/s (Permission denied)"),
           "RUN_MAIN_LOCK": str(tmp_path / "main.lock")}
    r = subprocess.run(["bash", "scripts/run.sh", "stop"], cwd=repo, env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode != 0 and ident.exists(), (r.returncode, r.stdout, r.stderr)
    assert "kill-session" not in (tmp_path / "tmux-calls").read_text()


def test_a_fifo_run_identity_is_refused_at_once(tmp_path):
    """P1: the runner identity was read with a plain read under the runner lock, so a FIFO there hung every later
    lifecycle command."""
    ident = tmp_path / ".claude/state/run-identity"
    ident.parent.mkdir(parents=True)
    os.mkfifo(ident)
    script = f'source "{REPO / "scripts/overnight/run-common.sh"}"; run_load_identity; echo "rc=$?"'
    r = subprocess.run(["bash", "-c", script], cwd=tmp_path, capture_output=True, text=True, timeout=30)
    assert "rc=2" in r.stdout, (r.stdout, r.stderr)


def test_the_shell_reads_a_valid_identity_from_one_snapshot(tmp_path):
    """P1: the identity was opened twice after its check; it is now one bounded snapshot."""
    ident = tmp_path / ".claude/state/run-identity"
    ident.parent.mkdir(parents=True)
    for text, rc in (("/tmp/s\nrun-a\nheart-b\n", 0), ("/tmp/s\nrun-a\nheart-b", 2), ("/tmp/s\nrun-a\nheart-b\nx\n", 2)):
        ident.write_text(text)
        script = f'source "{REPO / "scripts/overnight/run-common.sh"}"; run_load_identity; echo "rc=$? $RUN_SESSION"'
        r = subprocess.run(["bash", "-c", script], cwd=tmp_path, capture_output=True, text=True, timeout=30)
        assert f"rc={rc}" in r.stdout and (rc or "run-a" in r.stdout), (text, r.stdout, r.stderr)


def test_an_identity_read_that_times_out_is_refused(tmp_path):
    """P2: the snapshot's status was the trailing printf's, so bytes from a read that timed out passed."""
    ident = tmp_path / ".claude/state/run-identity"
    ident.parent.mkdir(parents=True)
    ident.write_text("/tmp/s\nrun-a\nheart-b\n")
    shim = tmp_path / "bin"
    shim.mkdir()
    (shim / "timeout").write_text('#!/bin/sh\nprintf "/tmp/s\\nrun-a\\nheart-b\\n"\nexit 124\n')
    (shim / "timeout").chmod(0o755)
    script = f'source "{REPO / "scripts/overnight/run-common.sh"}"; run_load_identity; echo "rc=$?"'
    r = subprocess.run(["bash", "-c", script], cwd=tmp_path, env={**os.environ, "PATH": f"{shim}:{os.environ['PATH']}"},
                       capture_output=True, text=True, timeout=30)
    assert "rc=2" in r.stdout, (r.stdout, r.stderr)


def test_a_damaged_identity_is_reported_never_read_as_not_running(tmp_path):
    """status, attach and watch fell back to the default names on a record they could not read, so a live run with its
    own names showed as stopped and the desktop offered to start a second one (Astra, 2026-12-16)."""
    repo = tmp_path / "repo"
    for rel in ("scripts/run.sh", "scripts/run-desktop.sh", "scripts/overnight/run-common.sh"):
        (repo / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / rel, repo / rel)
    subprocess.run(["git", "init", "-q", str(repo)], check=True, timeout=30)
    ident = repo / ".claude/state/run-identity"
    ident.parent.mkdir(parents=True)
    env = _shell_tmux(tmp_path, "no server running on /tmp/s")
    damaged = (b"/tmp/s\nmy-run\n", b"/tmp/s\nmy\0run\nbeat\n", b"/tmp/\0s\nrun\nbeat\n", b"/tmp/s\nrun\nbe\0at\n")
    for raw, argv in itertools.product(damaged, (["run.sh", "status"], ["run.sh", "attach"], ["run.sh", "watch"], ["run-desktop.sh", "watch"])):
        ident.write_bytes(raw)
        r = subprocess.run(["bash", f"scripts/{argv[0]}", argv[1]], cwd=repo, env=env, capture_output=True, text=True,
                           timeout=60, stdin=subprocess.DEVNULL)
        assert r.returncode == 2 and "not one run.sh writes" in r.stderr, (argv, r.returncode, r.stderr)
        assert "not running" not in r.stdout + r.stderr, (argv, r.stdout)
    assert not (tmp_path / "tmux-calls").exists()
    # A valid record and a tmux that will not answer: not "not running" either, and no offer to start.
    ident.write_text("/tmp/s\nmy-run\nmy-beat\n")
    env = _shell_tmux(tmp_path, "error connecting to /tmp/s (Connection refused)")
    for argv in (["run.sh", "status"], ["run-desktop.sh", "watch"], ["run-desktop.sh", "stop"]):
        r = subprocess.run(["bash", f"scripts/{argv[0]}", argv[1]], cwd=repo, env=env, capture_output=True, text=True,
                           timeout=60, stdin=subprocess.DEVNULL)
        assert r.returncode == 2 and "annot tell" in r.stdout + r.stderr, (argv, r.returncode, r.stdout, r.stderr)
        assert "not running" not in r.stdout, (argv, r.stdout)


def test_the_watchers_verbs_name_its_session_exactly():
    """tmux takes a bare target as a prefix: with the watcher down, `stop` could end a session whose name it begins."""
    text = (REPO / "scripts/watcher/watcher.sh").read_text()
    targets = re.findall(r'-t "?([^" ]*\$SESSION)', text)
    assert targets and all(t == "=$SESSION" for t in targets), targets
