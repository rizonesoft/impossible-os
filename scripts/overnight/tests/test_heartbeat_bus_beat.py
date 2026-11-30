#!/usr/bin/env python3
"""The Claude heartbeat keeps main's record on the lane bus fresh, and the beat ends with the heartbeat."""

import os
import pathlib
import signal
import subprocess
import sys
import time

REPO = pathlib.Path(__file__).resolve().parents[3]
HEARTBEAT = REPO / "scripts" / "overnight" / "heartbeat.sh"


def _bus_beat_fn() -> str:
    text = HEARTBEAT.read_text()
    start = text.index("bus_beat() {")
    return text[start:text.index("\n}\n", start) + 3]


def _stop_group(proc: subprocess.Popen) -> None:
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except OSError:  # the group already exited
        pass
    proc.wait(timeout=10)


def test_the_heartbeat_starts_the_bus_beat_for_a_claude_run():
    text = HEARTBEAT.read_text()
    assert 'if [ "$RUN_ENGINE" = claude ] && [ -f .conclave/lanes.toml ]; then\n  bus_beat "$$" &' in text
    # Started after the --once branch, so a single tick never leaves a beat behind.
    assert text.index('bus_beat "$$" &') > text.index('if [ "${1:-}" = "--once" ]; then')


def test_bus_beat_beats_main_under_the_heartbeat_pid_and_ends_with_it(tmp_path):
    (tmp_path / "scripts").mkdir()
    log = tmp_path / "beats.log"
    (tmp_path / "scripts" / "lane_bus.py").write_text(
        f"import sys\nopen({str(log)!r}, 'a').write(' '.join(sys.argv[1:]) + '\\n')\n")
    parent = subprocess.Popen(["sleep", "60"], start_new_session=True)
    beat = subprocess.Popen(["bash", "-c", f'ROOT="{tmp_path}"; cd "$ROOT"; {_bus_beat_fn()}\nbus_beat {parent.pid}'],
                            start_new_session=True)
    try:
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline and not (log.exists() and log.read_text()):
            time.sleep(0.1)
        line = log.read_text().strip()
        assert f"beat main --pid {parent.pid} --task orchestrator --status working" in line, line
        assert line.startswith(f"--repo-root {tmp_path} "), line
        _stop_group(parent)
        beat.wait(timeout=8)                       # it checks its parent every 5 s
        assert beat.returncode == 0
    finally:
        _stop_group(parent)
        _stop_group(beat)


if __name__ == "__main__":
    import pytest
    sys.exit(pytest.main([__file__, "-q"]))
