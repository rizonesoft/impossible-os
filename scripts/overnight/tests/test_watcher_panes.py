#!/usr/bin/env python3
"""The watcher steers and reads each writer through the pane its own record names (scripts/watcher/panes.py).

Astra, 2026-12-02 (bootloader recovery section round reviews): steer.sh took the first pane running claude/node/agy in
the run session and check.sh captured the selected pane on the default tmux server, so an operator split, a
dead writer pane, or a run on a custom socket beside a same-named default session sent a steer to the wrong
process (logged as delivered) or hid the writer's output. Every tmux server here is private to the test and
killed at teardown.
"""
from __future__ import annotations

import os
import pathlib
import shutil
import subprocess
import sys

import pytest
from pathlib import Path

SCRIPTS = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(SCRIPTS / "watcher"))
import panes  # noqa: E402  the watcher directory is put on the path just above

pytestmark = pytest.mark.skipif(shutil.which("tmux") is None, reason="tmux is not installed")


@pytest.fixture
def servers(tmp_path):
    """make(name) -> socket path of a fresh private tmux server; every server is killed at teardown."""
    made = []
    bin_dir = tmp_path / "bin"
    bin_dir.mkdir()
    for name in ("node", "agy", "codex"):              # a process whose name tmux reports as a writer
        os.symlink(shutil.which("sleep"), bin_dir / name)

    def make(name):
        sock = str(tmp_path / f"{name}.sock")
        made.append(sock)
        return sock
    make.bin = bin_dir
    try:
        yield make
    finally:
        for sock in made:
            subprocess.run(["tmux", "-S", sock, "kill-server"], capture_output=True, timeout=10)


def _tmux(sock, *args):
    return subprocess.run(["tmux", "-S", sock, *args], capture_output=True, text=True, timeout=10, check=True).stdout


def _session(sock, session, cmd):
    _tmux(sock, "new-session", "-d", "-s", session, "-x", "80", "-y", "20", "--", *cmd)
    return _tmux(sock, "list-panes", "-s", "-t", f"={session}", "-F", "#{pane_id}").split()[0]


def _split(sock, session, cmd):
    return _tmux(sock, "split-window", "-d", "-P", "-F", "#{pane_id}", "-t", f"={session}:", "--", *cmd).strip()


def _wait_cmd(sock, pane, want):
    import time
    for _ in range(50):
        out = _tmux(sock, "display-message", "-p", "-t", pane, "#{pane_current_command}").strip()
        if out == want:
            return
        time.sleep(0.1)
    raise AssertionError(f"{pane} never ran {want}")


def _run_root(tmp_path, sock, session, pane=None):
    root = tmp_path / "root"
    (root / ".claude/state").mkdir(parents=True, exist_ok=True)
    (root / ".claude/state/run-identity").write_text(f"{sock}\n{session}\nimpossible-os-heartbeat\n")
    if pane:
        _tmux(sock, "set-environment", "-t", f"={session}", "IMPOSSIBLE_OS_WRITER_PANE", pane)
    return root


def test_main_takes_the_recorded_writer_not_the_first_writer_looking_pane(tmp_path, servers):
    sock = servers("run")
    node = str(servers.bin / "node")
    first = _session(sock, "impossible-os-run", [node, "600"])     # an operator's own claude/node split, first
    writer = _split(sock, "impossible-os-run", [node, "600"])
    _wait_cmd(sock, writer, "node")
    root = _run_root(tmp_path, sock, "impossible-os-run", writer)
    got, why = panes.resolve_main(root)
    assert why == "" and got == (sock, "impossible-os-run", writer), (got, why)
    assert writer != first


def test_main_refuses_a_recorded_pane_that_is_gone_or_not_the_writer(tmp_path, servers):
    sock = servers("run")
    node = str(servers.bin / "node")
    writer = _session(sock, "impossible-os-run", [node, "600"])
    split = _split(sock, "impossible-os-run", ["sleep", "600"])   # the operator's split, a shell-ish process
    _wait_cmd(sock, split, "sleep")
    root = _run_root(tmp_path, sock, "impossible-os-run", split)
    got, why = panes.resolve_main(root)
    assert got is None and "not a writer" in why, (got, why)
    _tmux(sock, "set-environment", "-t", "=impossible-os-run", "IMPOSSIBLE_OS_WRITER_PANE", "%9999")
    got, why = panes.resolve_main(root)
    assert got is None and "not in session" in why, (got, why)
    _tmux(sock, "set-environment", "-t", "=impossible-os-run", "IMPOSSIBLE_OS_WRITER_PANE", writer)
    assert panes.resolve_main(root)[0] == (sock, "impossible-os-run", writer)


def test_a_custom_socket_run_beside_a_same_named_default_session(tmp_path, servers):
    decoy = servers("default")
    real = servers("custom")
    node = str(servers.bin / "node")
    _session(decoy, "impossible-os-run", [node, "600"])            # same name on another server
    writer = _session(real, "impossible-os-run", [node, "600"])
    _wait_cmd(real, writer, "node")
    root = _run_root(tmp_path, real, "impossible-os-run", writer)
    assert panes.resolve_main(root)[0] == (real, "impossible-os-run", writer)


def test_a_lane_resolves_from_its_lifecycle_record(tmp_path, servers, monkeypatch):
    sock = servers("lanes")
    agy = str(servers.bin / "agy")
    writer = _session(sock, "impossible-os-lane-2-x", [agy, "600"])
    _split(sock, "impossible-os-lane-2-x", [agy, "600"])           # a second writer-looking pane
    _wait_cmd(sock, writer, "agy")
    life = {"writer": {"socket": sock, "session": "impossible-os-lane-2-x", "pane": writer}}
    monkeypatch.setattr(panes.lanes, "read_life", lambda lane: (life if lane == "lane-2" else {}, False))
    assert panes.resolve_lane("lane-2")[0] == (sock, "impossible-os-lane-2-x", writer)
    got, why = panes.resolve_lane("lane-5")
    assert got is None and "no recorded writer" in why


def test_steer_and_check_use_the_resolver():
    steer = (SCRIPTS / "watcher/steer.sh").read_text()
    check = (SCRIPTS / "watcher/check.sh").read_text()
    assert 'python3 "$HERE/panes.py" "$T"' in steer and "awk '$2 ~ /^(claude|node|agy)$/" not in steer
    assert 'python3 "$HERE/panes.py"' in check and "/tmp/tmux-$(id -u)/default" not in check


if __name__ == "__main__":
    sys.exit(pytest.main([__file__, "-q", "-p", "no:cacheprovider"]))


def test_a_codex_lane_pane_is_a_writer(tmp_path, servers, monkeypatch):
    """Astra, TODO-08 s97: lanes 4, 5 and 6 run Codex, whose pane tmux reports as `codex`; the watcher must steer and
    read it like any writer."""
    sock = servers("lanes")
    codex = str(servers.bin / "codex")
    writer = _session(sock, "impossible-os-lane-4-x", [codex, "600"])
    _wait_cmd(sock, writer, "codex")
    life = {"writer": {"socket": sock, "session": "impossible-os-lane-4-x", "pane": writer}}
    monkeypatch.setattr(panes.lanes, "read_life", lambda lane: (life if lane == "lane-4" else {}, False))
    assert panes.resolve_lane("lane-4")[0] == (sock, "impossible-os-lane-4-x", writer)


def test_a_steer_uses_the_running_engine_not_the_map(monkeypatch):
    """Astra review of the Codex helper lanes design: an armed agy lane whose map entry was switched to codex still
    runs agy (recovery keeps the recorded engine), so the steer must send agy's Alt+M; the engine comes from the
    lifecycle record, falling back to the map only for a lane never armed."""
    monkeypatch.setattr(panes.lanes, "read_life", lambda lane: ({"engine": "agy"} if lane == "lane-4" else {}, False))
    monkeypatch.setattr(panes.lanes, "working_map", lambda root: {"lanes": {"lane-4": {"engine": "codex"},
                                                                            "lane-5": {"engine": "codex"}}})
    monkeypatch.setattr(panes, "_root", lambda: Path("."))
    assert panes.running_engine("lane-4") == "agy"
    assert panes.running_engine("lane-5") == "codex"
    assert panes.running_engine("main") == "claude"
    steer = (SCRIPTS / "watcher/steer.sh").read_text()
    assert 'python3 "$HERE/panes.py" --engine "$T"' in steer and "tomllib" not in steer
