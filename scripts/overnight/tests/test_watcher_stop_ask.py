"""`watcher.sh stop --ask`, the desktop's Stop watcher: it stops only on a yes, and only the watcher's own session."""
import os
import pathlib
import subprocess

import pytest

SCRIPT = pathlib.Path(__file__).resolve().parents[2] / "watcher/watcher.sh"


@pytest.mark.parametrize("answer,stops", [("y\n\n", True), ("Yes\n\n", True), ("\n", False), ("n\n", False), ("", False)])
def test_the_desktop_stop_asks_first(tmp_path, answer, stops):
    tmux = tmp_path / "tmux"
    tmux.write_text(f'#!/bin/sh\necho "$*" >> {tmp_path}/calls\n')
    tmux.chmod(0o755)
    r = subprocess.run(["bash", str(SCRIPT), "stop", "--ask"], input=answer, capture_output=True, text=True, timeout=30,
                       env={**os.environ, "PATH": f"{tmp_path}:{os.environ['PATH']}"})
    calls = (tmp_path / "calls").read_text() if (tmp_path / "calls").exists() else ""
    assert r.returncode == 0, r.stderr
    assert ("kill-session -t =impossible-os-watcher\n" in calls) is stops
    assert ("watcher stopped" if stops else "left running") in r.stdout
