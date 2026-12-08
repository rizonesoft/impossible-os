#!/usr/bin/env python3
"""A suite run from inside the live run does not inherit the run's identity."""

import os
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import run_all  # noqa: E402

RUN_ENV = {"OVERNIGHT_SEQUENCER_RUN": "1", "IMPOSSIBLE_OS_LANE_SESSION": "1",
           "TMUX": "/tmp/tmux-0/default,1,0", "TMUX_PANE": "%1", "RUN_ENGINE": "claude",
           "RUN_MAIN_LOCK": "/home/user/.local/state/impossible-os/main-runner.lock",
           # a worker lane's own identity: left set, every lane check in the suites ran as that lane
           # (2026-12-08, 15 false failures and a 32-minute commit on lane-5 and lane-6)
           "IMPOSSIBLE_OS_LANE": "lane-6", "IMPOSSIBLE_OS_LANE_ROLE": "worker",
           "IMPOSSIBLE_OS_LANE_BRANCH": "lane/lane-6", "IMPOSSIBLE_OS_LANE_PROC": "1234:5678",
           "IMPOSSIBLE_OS_LANE_SESSION_NAME": "lane-6", "IMPOSSIBLE_OS_LANE_SESSION_DIR": "/tmp/lane-6"}


def test_run_all_drops_the_run_identity():
    saved = dict(os.environ)
    try:
        os.environ.update(RUN_ENV)
        env = run_all._scrub_env()
    finally:
        os.environ.clear()
        os.environ.update(saved)
    assert not set(RUN_ENV) & set(env)
    assert env["XDG_STATE_HOME"] != os.environ.get("XDG_STATE_HOME") and os.path.isdir(env["XDG_STATE_HOME"])


def test_pytest_drops_the_run_identity(tmp_path):
    probe = tmp_path / "test_probe.py"
    real_state = str(pathlib.Path.home() / ".local/state")
    probe.write_text("import os\ndef test_clean():\n    assert not set(%r) & set(os.environ)\n"
                     "    assert os.environ['XDG_STATE_HOME'] not in (%r, '')\n" % (sorted(RUN_ENV), real_state))
    (tmp_path / "conftest.py").write_text((HERE / "conftest.py").read_text().replace(
        "pathlib.Path(__file__).resolve().parent", repr(str(HERE))))
    r = subprocess.run([sys.executable, "-m", "pytest", "-q", "-p", "no:cacheprovider", str(probe)],
                       env={**os.environ, **RUN_ENV, "XDG_STATE_HOME": real_state}, cwd=tmp_path, capture_output=True, text=True, timeout=120)
    assert r.returncode == 0, r.stdout + r.stderr


if __name__ == "__main__":
    import pytest
    sys.exit(pytest.main([__file__, "-q"]))
