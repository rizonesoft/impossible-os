#!/usr/bin/env python3
"""scripts/session_state.py: what the run, the push lock and the watcher share."""
import os
import subprocess
import sys
import time
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
import session_state as ss  # noqa: E402


def test_a_record_is_a_small_regular_file_or_an_error_at_once(tmp_path):
    good = tmp_path / "good"
    good.write_bytes(b"x")
    assert ss.read_record(good) == b"x"
    with pytest.raises(FileNotFoundError):
        ss.read_record(tmp_path / "absent")
    os.mkfifo(tmp_path / "fifo")
    (tmp_path / "link").symlink_to(good)
    (tmp_path / "big").write_bytes(b"x" * 9)
    started = time.monotonic()
    for name in ("fifo", "link", "big"):
        with pytest.raises(OSError) as err:
            ss.read_record(tmp_path / name, max_bytes=8)
        assert not isinstance(err.value, FileNotFoundError), name
    assert time.monotonic() - started < 5


def test_a_run_identity_is_exactly_what_run_sh_writes():
    assert ss.parse_run_identity(b"/tmp/s\nrun\nbeat\n") == ("/tmp/s", "run", "beat")
    for bad in (b"", b"/tmp/s\nrun\nbeat", b"s\nrun\nbeat\n", b"/tmp/s\nrun\nrun\n", b"/tmp/s\nr.n\nbeat\n",
                b"/tmp/s\r\nrun\nbeat\n", b"/tmp/\0s\nrun\nbeat\n", b"/tmp/\xff\nrun\nbeat\n", b"/tmp/s\nrun\nbeat\nx\n"):
        with pytest.raises(ValueError):
            ss.parse_run_identity(bad)


def test_only_tmux_s_own_answer_says_a_session_is_absent():
    def said(rc, err):
        return ss.tmux_absent(subprocess.CompletedProcess([], rc, "", err))
    assert said(1, "can't find session: x\n") and said(1, "no server running on /tmp/s\n")
    assert said(1, "error connecting to /tmp/s (No such file or directory)\n")
    assert not said(0, "") and not said(125, "can't find session: x") and not said(1, "")
    assert not said(1, "error connecting to /tmp/no server running/s (Permission denied)")
